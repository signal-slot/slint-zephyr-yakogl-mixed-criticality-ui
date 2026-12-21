/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Hardware display path on the MCU R5F (method 2 of docs/display-sharing.md):
 * this core owns DSS1 -> DSI -> SN65DSI83 -> panel.  The safety layer is
 * drawn by Slint (display_slint.c) straight into the DSS ARGB8888 plane,
 * with alpha 0 where the layer is transparent.  The A53 hands finished
 * frames over by physical address; they are shown on the plane below the
 * safety layer only while the Supervisor reports the app alive.
 *
 * Both planes are presented through the hardware composition engine
 * (compositor.h, the engine's two-plane backend under twoplane_zephyr.h), on the SoC's display
 * hardware (display_port.h; display_port_am62p.c on the AM62P): every change of the panel
 * is one frame of both layers, and what is on the panel is what the engine
 * reports presented, i.e. latched by the DSS.  A safety buffer is drawn into
 * only while the engine says it is neither submitted nor on the panel.
 *
 * Which of the two pictures the panel shows is decided here, and the change
 * never passes through a picture that is neither:
 *   - no application picture: the layer is opaque (its own background and
 *     dial frames) and hides the application plane, whatever that holds;
 *   - application picture: the layer is transparent outside its elements.
 * The layer turns transparent only after the DSS has latched the plane with a
 * frame of a running application on it (not when the Supervisor says the
 * application runs: its first frame is a second away then, and the panel
 * showed the layer's elements on black for that second, power-on boot
 * 2026-11-11).  The plane is switched off only after the opaque layer has
 * been latched over it.
 *
 * The first picture after power-on is the composed one (first_picture.h).
 * The display path is brought up at once but the backlight stays off; the
 * layer is rendered in its transparent form and latched in the dark, and is
 * kept current there (a few small rectangles a frame, not the 60 to 110 ms
 * opaque meter frame).  The vsync that latches the application's first frame
 * switches the backlight on, on the vsync thread right after it.  With no
 * application picture by CONFIG_MCUI_FW_FIRST_PICTURE_DEADLINE_MS the layer
 * is rendered opaque, as it was from the start before, and the backlight
 * follows its latch.
 */

#include "fw.h"
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/cache.h>
#include <mcui/panel_sn65dsi83.h>
#include <cluster/ipc.h>
#include "compositor.h"
#include "display_port.h"
#include "first_picture.h"
#if DT_NODE_HAS_STATUS(DT_CHOSEN(zephyr_touch), okay)
#include <zephyr/input/input.h>
#endif

LOG_MODULE_REGISTER(fw_display, CONFIG_MCUI_FW_LOG_LEVEL);

/* the panel whose backlight this core switches, if the board has one */
static const struct device *panel = DEVICE_DT_GET_ANY(mcui_sn65dsi83_lvds_panel);
/* or lines of the display controller's node that light it (the i.MX 95's
 * LVDS panel: its enable and its PWM pin, mcui,imx95-dpu.yaml) */
#define BACKLIGHT_GPIOS DT_NODE_HAS_PROP(DT_CHOSEN(zephyr_display), backlight_gpios)
#if BACKLIGHT_GPIOS
#include <zephyr/drivers/gpio.h>
static const struct gpio_dt_spec backlight_lines[] = {
	DT_FOREACH_PROP_ELEM_SEP(DT_CHOSEN(zephyr_display), backlight_gpios, GPIO_DT_SPEC_GET_BY_IDX,
				 (,))
};
#endif
static K_SEM_DEFINE(vsync_sem, 0, 1); /* given by the backend at every vsync */

static uint32_t *layer;
static uint32_t layer_w, layer_h, layer_stride;
static uint32_t frames;
static uint32_t render_cycles_last, convert_cycles_last;
static struct cluster_frame last_frame;
static bool last_alive_rendered;
static uint32_t present_failures_logged;

/* Buffer ids: the driver's two safety buffers, then the A53's frames. */
#define SAFETY_ID_FIRST 1u
#define APP_ID_FIRST    16u

/* What is handed to the engine, and the frame built from it.  Written by the
 * link's RX thread (a frame arrived) and by the main thread (the layer was
 * drawn, the plane goes off), under frame_lock; the lock is held around
 * fw_comp_present, so the engine's event callback must not take it.
 */
static K_MUTEX_DEFINE(frame_lock);
static volatile bool app_frame_live; /* the newest FRAME carries a running application's picture */
static bool plane_on;                /* the application plane is in the frames presented */
static uint32_t cur_app_id;          /* its buffer */
static uint32_t cur_app_seq;
static uint32_t cur_safety_id;       /* the safety buffer last handed over, 0: none */
static bool cur_safety_opaque;       /* ... drawn opaque */
static uint32_t next_app_id = APP_ID_FIRST;

/* What the panel shows: the frame the engine last reported presented.
 * Written by the vsync thread (the engine's event callback), read by the
 * main and RX threads.
 */
static volatile bool os_valid;       /* something was presented */
static volatile bool os_has_app;     /* the application plane is on, with a frame */
static volatile uint32_t os_app_seq;
static volatile uint32_t os_safety_id;
static volatile bool os_safety_opaque;

/* The safety layer on the panel: does the latched buffer cover the plane? */
static bool front_opaque;
/* The first picture (first_picture.h).  `first` changes on the vsync thread
 * (the light goes on) and on the main thread with the scheduler locked (the
 * deadline).
 */
static struct first_picture first;
static bool layer_flipped;         /* a rendered buffer has been handed over */
static volatile bool rich_ui_seen; /* plat_rich_ui_alive() as the main thread last saw it */
static uint32_t t_backlight_ms;
static uint32_t t_init_ms, t_transparent_ms;
/* the first time the application's picture was found on the panel, and the
 * layer's first render for it (0 = not yet)
 */
static uint32_t t_picture_seen_ms, t_open_render_start_ms, t_open_render_end_ms;
static bool timeline_printed;
/* the touch controller's longest poll so far and the uptime it began at */
static uint32_t touch_longest_ms, touch_longest_at_ms;

/* A frame's tag (compositor.h): what it carries, for when it is on the panel. */
#define TAG_HAS_APP      BIT64(32)
#define TAG_OPAQUE       BIT64(33)
#define TAG_SAFETY_SHIFT 40

static uint64_t frame_tag(bool has_app)
{
	return (has_app ? TAG_HAS_APP | cur_app_seq : 0) | (cur_safety_opaque ? TAG_OPAQUE : 0) |
	       ((uint64_t)cur_safety_id << TAG_SAFETY_SHIFT);
}

static void backlight_on(void)
{
	if (panel != NULL) {
		(void)panel_sn65dsi83_backlight(panel, true);
	}
#if BACKLIGHT_GPIOS
	ARRAY_FOR_EACH(backlight_lines, i) {
		(void)gpio_pin_set_dt(&backlight_lines[i], 1);
	}
#endif
	t_backlight_ms = k_uptime_get_32();
}

/* The safety buffer at ptr (one of the driver's two), registered on first
 * sight.  0 if the engine refuses it.
 */
static uint32_t safety_id_of(uint32_t *ptr)
{
	const struct fw_comp_buffer *b = fw_comp_find_pa((uintptr_t)ptr);

	if (b != NULL) {
		return b->id;
	}
	static uint32_t next = SAFETY_ID_FIRST;
	const struct fw_comp_buffer nb = {
		.id = next,
		.pa = (uintptr_t)ptr,
		.width = layer_w,
		.height = layer_h,
		.stride_bytes = layer_stride,
		.format = CE_FORMAT_ARGB8888,
	};

	if (fw_comp_add(&nb, false) != CE_OK) {
		return 0;
	}
	next++;
	return nb.id;
}

static uint32_t ce_format_of(uint32_t cluster_fmt)
{
	switch (cluster_fmt) {
	case CLUSTER_FRAME_FMT_RGB565:
		return CE_FORMAT_RGB565;
	case CLUSTER_FRAME_FMT_ARGB8888:
		return CE_FORMAT_ARGB8888;
	case CLUSTER_FRAME_FMT_XRGB8888:
		return CE_FORMAT_XRGB8888;
	default:
		return 0;
	}
}

/* The application's frame f as an engine buffer: the one registered at its
 * address when that has the same shape, else a new one.  Buffers of the
 * application that are idle make room.  frame_lock held.  0 when refused.
 */
static uint32_t app_id_of(const struct cluster_frame *f)
{
	const struct fw_comp_buffer *b = fw_comp_find_pa((uintptr_t)f->pa);
	uint32_t format = ce_format_of(f->format);

	if (format == 0U) {
		return 0;
	}
	if (b != NULL && b->width == f->width && b->height == f->height &&
	    b->stride_bytes == f->stride_bytes && b->format == format) {
		fw_comp_set_seq(b->id, f->seq);
		return b->id;
	}
	if (b != NULL && fw_comp_remove(b->id) != CE_OK) {
		return 0; /* the old shape is still on the panel */
	}
	const struct fw_comp_buffer nb = {
		.id = next_app_id,
		.pa = (uintptr_t)f->pa,
		.width = f->width,
		.height = f->height,
		.stride_bytes = f->stride_bytes,
		.format = format,
		.seq = f->seq,
	};
	int rc = fw_comp_add(&nb, true);

	/* Full: forget the application's buffers the engine holds no more. */
	for (uint32_t id = APP_ID_FIRST; rc == CE_ERR_BUFFER_TABLE_FULL && id < next_app_id; id++) {
		if (id != cur_app_id && fw_comp_remove(id) == CE_OK) {
			rc = fw_comp_add(&nb, true);
		}
	}
	if (rc != CE_OK) {
		return 0;
	}
	next_app_id++;
	return nb.id;
}

/* Hands the panel's content to the engine: the application plane when it is
 * on, under the safety layer.  frame_lock held.
 */
static int present_frame(void)
{
	bool has_app = plane_on && cur_app_id != 0U;
	ce_layer layers[2];
	size_t n = 0;

	if (cur_safety_id == 0U) {
		return 0; /* nothing drawn yet: the panel keeps its first picture */
	}
	const struct fw_comp_buffer *app = has_app ? fw_comp_get(cur_app_id) : NULL;

	if (app != NULL) {
		layers[n++] = (ce_layer){
			.buffer = cur_app_id,
			.source = {0, 0, app->width, app->height},
			.destination = {0, 0, layer_w, layer_h},
			.z_order = 0,
			.alpha = CE_ALPHA_OPAQUE,
			.blend = CE_BLEND_OPAQUE,
		};
	}
	layers[n++] = (ce_layer){
		.buffer = cur_safety_id,
		.source = {0, 0, layer_w, layer_h},
		.destination = {0, 0, layer_w, layer_h},
		.z_order = 1,
		.alpha = CE_ALPHA_OPAQUE,
		.blend = CE_BLEND_PREMULTIPLIED,
	};
	int rc = fw_comp_present(layers, n, frame_tag(app != NULL));

	if (rc != CE_OK && present_failures_logged < 8U) {
		struct fw_comp_stats st;

		fw_comp_get_stats(&st);
		present_failures_logged++;
		LOG_ERR("present refused: %d (layer %u, reasons 0x%x)", rc, st.last_error.layer,
			st.last_error.reasons);
	}
	return rc;
}

/* The engine's events, on the vsync thread. */
static void comp_event(const ce_event *e, uint64_t tag, void *user)
{
	ARG_UNUSED(user);
	if (e->kind != CE_EVENT_PRESENTED) {
		return;
	}
	os_has_app = (tag & TAG_HAS_APP) != 0U;
	if (os_has_app) {
		os_app_seq = (uint32_t)tag;
	}
	os_safety_id = (uint32_t)(tag >> TAG_SAFETY_SHIFT) & 0xffu;
	os_safety_opaque = (tag & TAG_OPAQUE) != 0U;
	os_valid = true;
}

/* At every vsync, after the engine's events.  While the panel is dark this is
 * where it is lit: at the vsync that put a whole picture on the planes.
 */
static void vsync_light(void)
{
	if (first_picture_lit(&first) || !os_valid) {
		return;
	}
	k_sched_lock();
	const struct first_picture_latched l = {
		/* no flip in flight: the buffer last handed over is the one shown */
		.layer = layer_flipped && os_safety_id == cur_safety_id,
		.layer_opaque = os_safety_opaque,
		.app_picture = rich_ui_seen && app_frame_live && os_has_app,
	};

	if (first_picture_latch(&first, &l)) {
		backlight_on();
	}
	k_sched_unlock();
}

/* Takes the engine's events at every vsync, lights the panel when its first
 * picture is there, and forwards the vsync to the A53 so its compositor runs
 * at the panel rate.
 */
static void vsync_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		/* Without vsyncs (the output stalled) the engine is still polled
		 * every 100 ms: that is where an overdue latch is reported.
		 */
		bool vsync = k_sem_take(&vsync_sem, K_MSEC(100)) == 0;

		if (layer == NULL) {
			continue;
		}
		(void)fw_comp_poll(comp_event, NULL);
		vsync_light();
		if (vsync) {
			struct cluster_vsync v = {.count = fw_dpy_vsyncs(),
						  .app_seq_shown = os_app_seq};

			fw_link_send_vsync(&v);
		}
	}
}

/* The engine's events are polled here. Measured on the board (2026-11-22)
 * the peak is 740 bytes, but a DeviceLost or CapabilitiesChanged, which the
 * board does not produce, takes the engine through the capability refresh:
 * about 4.5 KiB by the frames of the firmware's code. 8 KiB covers that with
 * half of it again.
 */
K_THREAD_DEFINE(fw_vsync_tid, 8192, vsync_thread, NULL, NULL, NULL, -1, 0, 0);

int fw_display_init(void)
{
	const ce_backend_ops *ops;
	void *backend;
	int rc = fw_dpy_init(&vsync_sem, &ops, &backend);

#if BACKLIGHT_GPIOS
	/* dark until the first lit picture */
	ARRAY_FOR_EACH(backlight_lines, i) {
		if (!gpio_is_ready_dt(&backlight_lines[i]) ||
		    gpio_pin_configure_dt(&backlight_lines[i], GPIO_OUTPUT_INACTIVE) != 0) {
			LOG_ERR("backlight line %u is not usable", (unsigned int)i);
		}
	}
#endif

	if (rc != 0) {
		LOG_ERR("display not ready: safety layer will not be shown");
		return rc;
	}
	/* a bound on the latch: a vsync is 16 ms, a stuck commit shows here */
	rc = fw_comp_init(ops, backend, 100);
	if (rc != 0) {
		LOG_ERR("composition engine did not start: safety layer will not be shown");
		return rc;
	}
	layer = fw_dpy_safety_buffer(&layer_w, &layer_h, &layer_stride);
	LOG_INF("safety layer %ux%u ARGB8888 at %p", layer_w, layer_h, layer);
	/* The buffer the safety plane scans from the start (cleared by the
	 * driver) is the engine's first frame, so that it is never drawn into
	 * before a flip away from it has latched.  Both buffers are known from
	 * here on.
	 */
	uint32_t front_id = safety_id_of(fw_dpy_safety_front());

	if (front_id == 0U || fw_comp_finish_write(front_id) != CE_OK ||
	    safety_id_of(layer) == 0U) {
		LOG_ERR("safety buffers refused by the engine: safety layer will not be shown");
		layer = NULL;
		return -EIO;
	}
	k_mutex_lock(&frame_lock, K_FOREVER);
	cur_safety_id = front_id;
	cur_safety_opaque = false; /* cleared: transparent */
	rc = present_frame();
	k_mutex_unlock(&frame_lock);
	if (rc != CE_OK) {
		layer = NULL;
		return -EIO;
	}
	if (fw_display_slint_init(layer_w, layer_h) != 0) {
		LOG_ERR("Slint safety layer failed to start; the panel stays blank");
		layer = NULL;
		return -EIO;
	}
	first_picture_init(&first, IS_ENABLED(CONFIG_MCUI_FW_FIRST_PICTURE_COMPOSED)
					   ? CONFIG_MCUI_FW_FIRST_PICTURE_DEADLINE_MS : 0);
	t_init_ms = k_uptime_get_32();
	rc = fw_dpy_output_enable(true);

	if (first_picture_lit(&first)) {
		/* not held dark: lit from the start, whoever left the backlight off */
		backlight_on();
	}
	return rc;
}

/* The picture the layer is drawn for: the application's only when the
 * Supervisor reports it running, its newest frame is a live one and the
 * panel shows the plane.
 */
static bool app_picture_shown(const struct plat *p)
{
	bool rich = plat_rich_ui_alive(p);
	bool shown = rich && app_frame_live && os_has_app;

	rich_ui_seen = rich; /* for the vsync thread, which cannot take the model's lock */

	if (shown && t_picture_seen_ms == 0U) {
		t_picture_seen_ms = k_uptime_get_32();
	}
	return shown;
}

/* The form the layer has to be in now: transparent while the dark panel
 * waits for the application's first frame, then as that picture is shown or
 * not.  Also where the wait ends without one (the deadline).
 */
static bool layer_alive_now(const struct plat *p)
{
	bool shown = app_picture_shown(p);

	k_sched_lock(); /* against the vsync thread, which lights the panel */
	(void)first_picture_deadline(&first, k_uptime_get_32(), shown);
	bool alive = first_picture_layer_alive(&first, shown);

	k_sched_unlock();
	return alive;
}

bool fw_display_transition_due(const struct plat *p)
{
	return layer != NULL && layer_alive_now(p) != last_alive_rendered;
}

/* The start-up timeline of this core, once, when the panel is lit and (with
 * an application) the transparent layer is over its picture: milliseconds of
 * this core's uptime (its clock starts when the SBL releases it).  The A53
 * prints the system counter at which it heard of the same latch, which places
 * these on the power-on timeline (docs/display-sharing.md).
 *
 * "backlight on" is the first lit frame: `composite` when it is the layer
 * over the application's first frame (then it is the vsync that latched that
 * frame), `own picture` when the deadline passed without one.  The layer's
 * first transparent render is the one made ahead, in the dark.  The longest
 * pass of the main loop and the longest poll of the touch controller are
 * there because 0.8 s went missing between "latched" and "transparent" on
 * every cold boot of 2026-11-12 with none of these stamped.
 */
void fw_display_report(uint32_t longest_pass_ms, uint32_t longest_pass_locked_ms,
		       uint32_t longest_pass_at_ms)
{
	static const char *const kind[] = {
		[FIRST_PICTURE_NONE] = "not held dark",
		[FIRST_PICTURE_COMPOSITE] = "composite",
		[FIRST_PICTURE_OWN] = "own picture, no A53 frame by the deadline",
	};
	struct fw_dpy_stats st;

	if (timeline_printed || t_backlight_ms == 0U ||
	    (first.kind != FIRST_PICTURE_OWN && t_transparent_ms == 0U)) {
		return;
	}
	timeline_printed = true;
	fw_dpy_get_stats(&st);
	printk("[YKTL] r5f uptime ms: display up %u, safety layer latched %u, "
	       "first A53 frame latched %u, backlight on %u (%s), seen %u, "
	       "layer first rendered transparent %u to %u, "
	       "layer transparent over the A53 frame %u; longest main loop pass %u ms (%u locked) "
	       "from %u, longest touch poll %u ms from %u\n",
	       t_init_ms, st.first_safety_latch_ms, st.first_app_latch_ms, t_backlight_ms,
	       kind[first.kind], t_picture_seen_ms,
	       t_open_render_start_ms, t_open_render_end_ms, t_transparent_ms,
	       longest_pass_ms, longest_pass_locked_ms, longest_pass_at_ms,
	       touch_longest_ms, touch_longest_at_ms);
}

static uint32_t render_deferred;

uint32_t fw_display_render_deferred(void)
{
	return render_deferred;
}

int fw_display_render(struct plat *p)
{
	static uint32_t last_gen;
	static bool last_phase;
	static int full_frames_left = 2; /* both buffers start blank: paint both fully */

	if (layer == NULL) {
		return 0;
	}
	/* Ownership: the back buffer is ours only while the engine has it neither
	 * submitted nor on the panel; until then it is (or is about to be) the
	 * one being scanned out.  Try again next tick.
	 */
	uint32_t *back = fw_dpy_safety_buffer(&layer_w, &layer_h, &layer_stride);
	uint32_t back_id = safety_id_of(back);
	int st = back_id != 0U ? fw_comp_state(back_id) : CE_BUFFER_UNKNOWN;

	if (st != CE_BUFFER_WRITABLE && st != CE_BUFFER_READY) {
		render_deferred++;
		return -EBUSY;
	}
	/* the last flip is on the panel */
	front_opaque = os_safety_opaque;
	if (first_picture_lit(&first) && !front_opaque && last_alive_rendered &&
	    t_transparent_ms == 0U) {
		t_transparent_ms = k_uptime_get_32();
	}
	/* An A53 that stopped answering shows nothing again before it sends a
	 * new frame: what its plane points at is not a picture any more.
	 */
	if (!p->a53_alive) {
		app_frame_live = false;
	}
	/* The plane goes off once the opaque layer covers it: switched off with
	 * the frame that says so, the panel showed black behind a layer that was
	 * still transparent until its next repaint.
	 */
	if (plane_on && front_opaque && !app_frame_live) {
		k_mutex_lock(&frame_lock, K_FOREVER);
		/* only under the opaque layer that is on the panel */
		if (!app_frame_live && cur_safety_id == os_safety_id && cur_safety_opaque) {
			plane_on = false;
			if (present_frame() != CE_OK) {
				plane_on = true; /* refused: try again next render */
			}
		}
		k_mutex_unlock(&frame_lock);
	}
	/* Redraw only when the content can have changed: a new platform snapshot
	 * (10 Hz), the indicator blink phase, or whether the application's
	 * picture is shown (which also switches between band-only and full-screen
	 * layouts).  While it is not the card animates, so keep redrawing then.
	 */
	bool alive = layer_alive_now(p);
	/* Transparent ahead of the application (the dark wait): the model must
	 * not take that for an application that has run.
	 */
	bool ahead = alive && first.state == FIRST_PICTURE_WAIT;
	bool ever_alive = p->app_ever_alive || (alive && !ahead);
	bool changed = p->snap.gen != last_gen || p->indicator_phase != last_phase ||
		       alive != last_alive_rendered;

	p->app_ever_alive = ever_alive;

	if (alive != last_alive_rendered) {
		full_frames_left = 2; /* the transition must reach both buffers */
	}
	if (!changed && alive && full_frames_left == 0) {
		return 0;
	}
	last_gen = p->snap.gen;
	last_phase = p->indicator_phase;
	last_alive_rendered = alive;

	/* Steady state: the buffer is already transparent outside the safety
	 * elements, so only their boxes are cleared and redrawn.  On a state
	 * transition both buffers get one full clear/background paint.
	 */
	bool full = !alive || full_frames_left > 0;

	if (full_frames_left > 0) {
		full_frames_left--;
	}
	if (fw_comp_begin_write(back_id) != CE_OK) {
		render_deferred++; /* taken by the display since the check above */
		return -EBUSY;
	}
	uint32_t t0 = k_cycle_get_32();
	bool first_open = alive && t_open_render_start_ms == 0U;

	if (first_open) {
		t_open_render_start_ms = k_uptime_get_32();
	}
	int drawn = fw_display_slint_render(p, back, layer_stride / 4, full, alive);

	p->app_ever_alive = ever_alive; /* the renderer sets it for any transparent frame */
	if (first_open) {
		t_open_render_end_ms = k_uptime_get_32();
	}
	if (drawn <= 0) {
		/* nothing changed on screen (or the renderer is down): no flip; the
		 * buffer stays writable for the next render
		 */
		return 0;
	}
	uint32_t t1 = k_cycle_get_32();

	sys_cache_data_flush_range(back, layer_h * layer_stride);
	(void)fw_comp_finish_write(back_id);
	/* the flip and what it carries, as one frame */
	k_mutex_lock(&frame_lock, K_FOREVER);
	uint32_t prev_id = cur_safety_id;
	bool prev_opaque = cur_safety_opaque;

	cur_safety_id = back_id;
	cur_safety_opaque = !alive;
	bool presented = present_frame() == CE_OK;

	if (presented) {
		layer_flipped = true;
	} else {
		/* refused: nothing changed on the panel; the buffer is drawn again */
		cur_safety_id = prev_id;
		cur_safety_opaque = prev_opaque;
		last_alive_rendered = !alive;
	}
	k_mutex_unlock(&frame_lock);
	render_cycles_last = t1 - t0;
	convert_cycles_last = k_cycle_get_32() - t1;
	if (presented) {
		frames++;
		/* The model's frame counter follows the layer that is actually on
		 * the panel: the Supervisor and the safety layer itself read it as
		 * the sign that the R5F still draws.
		 */
		p->safety_frame++;
	}
	return 0;
}

void fw_display_on_frame(const struct cluster_frame *f)
{
	if (layer == NULL) {
		return;
	}
	last_frame = *f;
	if (!f->app_alive || f->pa == 0) {
		/* fw_display_render() paints the layer opaque, then turns the plane off */
		app_frame_live = false;
		return;
	}
	k_mutex_lock(&frame_lock, K_FOREVER);
	uint32_t id = app_id_of(f);

	if (id != 0U) {
		/* One frame per application frame: the first comes on under the
		 * opaque layer; fw_display_render() opens the layer when the engine
		 * reports the plane on the panel.
		 */
		uint32_t prev_id = cur_app_id;
		uint32_t prev_seq = cur_app_seq;
		bool prev_on = plane_on;

		cur_app_id = id;
		cur_app_seq = f->seq;
		plane_on = true;
		if (present_frame() == CE_OK) {
			app_frame_live = true;
		} else {
			cur_app_id = prev_id;
			cur_app_seq = prev_seq;
			plane_on = prev_on;
		}
	}
	k_mutex_unlock(&frame_lock);
}

void fw_display_first_picture(const char **state, uint32_t *backlight_ms)
{
	static const char *const names[] = {
		[FIRST_PICTURE_WAIT] = "dark, waiting for the A53's first frame",
		[FIRST_PICTURE_FALLBACK] = "dark, deadline passed, own picture on its way",
		[FIRST_PICTURE_LIT] = "lit",
	};

	*state = names[first.state];
	*backlight_ms = t_backlight_ms;
}

void fw_display_stats(uint32_t *safety_frames, struct fw_dpy_stats *dpy_stats,
		      struct cluster_frame *frame)
{
	*safety_frames = frames;
	LOG_INF("safety render %u us + convert/flush %u us (%u rows), deferred %u",
		render_cycles_last / 25, convert_cycles_last / 25,
		PLAT_DISPLAY_H, render_deferred);
	fw_dpy_get_stats(dpy_stats);
	*frame = last_frame;
}

#if DT_NODE_HAS_STATUS(DT_CHOSEN(zephyr_touch), okay)
/* Touch controller owned by this core.  The upstream ILI2132A driver is
 * interrupt-only and its gpio_add_callback() fails on the R5F (the MCU cannot
 * take a callback on this GPIO controller), so the device never reports.  We
 * bypass it and poll the controller over I2C ourselves, forwarding transitions
 * to the A53 over the link.  Register layout (from the driver): 8 bytes, byte 1
 * bit 6 = touched, bytes 2..3 = X LE, bytes 4..5 = Y LE.
 */
#include <zephyr/drivers/i2c.h>
#define ILI_IS_TOUCHED 0x40

static const struct i2c_dt_spec touch_i2c = I2C_DT_SPEC_GET(DT_CHOSEN(zephyr_touch));
static bool touch_down;
static uint8_t down_polls; /* consecutive polls that read "touched" */

static void fw_touch_poll(void)
{
	uint8_t buf[8];

	if (!device_is_ready(touch_i2c.bus)) {
		return;
	}
	if (i2c_read_dt(&touch_i2c, buf, sizeof(buf)) < 0) {
		return; /* controller busy/absent this tick; try again next time */
	}
	bool now_down = (buf[1] & ILI_IS_TOUCHED) != 0;
	uint16_t x = sys_get_le16(&buf[2]);
	uint16_t y = sys_get_le16(&buf[4]);

	/* A controller that is still starting (after its reset, or as Linux
	 * left it before a kexec) answers with junk: a "touch" outside the
	 * panel is not one. A press is also reported only when two polls in a
	 * row (60 ms) see it, so one bad frame cannot stop the focused app
	 * (a press with no release is what the Supervisor saw at boot). */
	if (now_down && (x >= PLAT_DISPLAY_W || y >= PLAT_DISPLAY_H)) {
		down_polls = 0;
		return;
	}
	if (now_down && !touch_down && ++down_polls < 2) {
		return;
	}
	if (!now_down) {
		down_polls = 0;
	}

	if (now_down != touch_down) {
		struct cluster_touch t = {
			.type = now_down ? CLUSTER_INPUT_TOUCH_DOWN : CLUSTER_INPUT_TOUCH_UP,
			.x = x, .y = y,
		};

		fw_link_send_touch(&t);
		touch_down = now_down;
	} else if (now_down) {
		struct cluster_touch t = {.type = CLUSTER_INPUT_TOUCH_MOVE, .x = x, .y = y};

		fw_link_send_touch(&t);
	}
}

/* The controller is polled every 30 ms on a thread of its own, below the main
 * thread.  It was polled from the main loop, and the bus driver does not
 * sleep: Zephyr's i2c_omap.c spins on the status register until the transfer
 * ends or 1 s has passed, and for up to 100 ms before and after it while the
 * bus is busy.  A controller that holds the bus held the model, the safety
 * layer and the watchdog feed with it.  Down here a slow transfer costs the
 * touch, and the shell below it, nothing else.
 */
static void touch_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		uint32_t t0 = k_uptime_get_32();

		fw_touch_poll();
		uint32_t ms = k_uptime_get_32() - t0;

		if (ms > touch_longest_ms) {
			touch_longest_ms = ms;
			touch_longest_at_ms = t0;
		}
		k_sleep(K_MSEC(30));
	}
}

K_THREAD_DEFINE(fw_touch_tid, 2048, touch_thread, NULL, NULL, NULL, K_PRIO_PREEMPT(2), 0, 0);
#endif

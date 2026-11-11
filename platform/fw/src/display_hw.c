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
 * switches the backlight on, in the interrupt.  With no application picture
 * by CONFIG_MCUI_FW_FIRST_PICTURE_DEADLINE_MS the layer is rendered opaque,
 * as it was from the start before, and the backlight follows its latch.
 */

#include "fw.h"
#include <zephyr/sys/byteorder.h>
#include <zephyr/logging/log.h>
#include <zephyr/cache.h>
#include <mcui/am62p_dss.h>
#include <mcui/panel_sn65dsi83.h>
#include <cluster/ipc.h>
#include "first_picture.h"
#if DT_NODE_HAS_STATUS(DT_CHOSEN(zephyr_touch), okay)
#include <zephyr/input/input.h>
#endif

LOG_MODULE_REGISTER(fw_display, CONFIG_MCUI_FW_LOG_LEVEL);

static const struct device *dss = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
/* the panel whose backlight this core switches, if the board has one */
static const struct device *panel = DEVICE_DT_GET_ANY(mcui_sn65dsi83_lvds_panel);
static uint32_t *layer;
static uint32_t layer_w, layer_h, layer_stride;
static uint32_t frames;
static uint32_t render_cycles_last, convert_cycles_last;
static struct cluster_frame last_frame;
static bool last_alive_rendered;
/* The application plane.  Written by the link's RX thread (a frame arrived)
 * and by the main thread (the plane goes off); the RX thread is cooperative
 * and above main, so main takes the scheduler lock for its part.
 */
static volatile bool app_frame_live; /* the newest FRAME carries a running application's picture */
static bool plane_on;                /* the plane is enabled, or its enable is on the way */
/* The safety layer on the panel: does the latched buffer cover the plane? */
static bool flipped_opaque, front_opaque;
/* The first picture (first_picture.h).  `first` changes in the vsync interrupt
 * (the light goes on) and on the main thread with interrupts locked (the
 * deadline); layer_flipped and flipped_opaque are written by the main thread
 * with interrupts locked, around the flip they describe.
 */
static struct first_picture first;
static bool layer_flipped;         /* a rendered buffer has been handed to the DSS */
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
static K_SEM_DEFINE(vsync_sem, 0, 1);
static uint32_t vsync_count;


static void backlight_on(void)
{
	if (panel != NULL) {
		(void)panel_sn65dsi83_backlight(panel, true);
	}
	t_backlight_ms = k_uptime_get_32();
}

/* In the DSS interrupt, after the driver has taken note of what this vsync
 * latched.  While the panel is dark this is where it is lit: at the vsync
 * that put a whole picture on the planes, not a main-loop tick later.
 */
static void dss_vsync_cb(const struct device *dev, void *user)
{
	ARG_UNUSED(user);
	if (!first_picture_lit(&first)) {
		const struct first_picture_latched l = {
			/* no flip in flight: the buffer last handed over is the one shown */
			.layer = layer_flipped && am62p_dss_safety_back_free(dev),
			.layer_opaque = flipped_opaque,
			.app_picture = rich_ui_seen && app_frame_live &&
				       am62p_dss_app_plane_on_screen(dev),
		};

		if (first_picture_latch(&first, &l)) {
			backlight_on();
		}
	}
	vsync_count++;
	k_sem_give(&vsync_sem);
}

/* Forward every vsync to the A53 so its compositor runs at the panel rate. */
static void vsync_thread(void *a, void *b, void *c)
{
	for (;;) {
		if (k_sem_take(&vsync_sem, K_MSEC(100)) == 0) {
			struct cluster_vsync v = { .count = vsync_count,
						  .app_seq_shown = am62p_dss_app_seq_shown(dss) };

			fw_link_send_vsync(&v);
		}
	}
}

K_THREAD_DEFINE(fw_vsync_tid, 1536, vsync_thread, NULL, NULL, NULL, -1, 0, 0);

int fw_display_init(void)
{
	if (!device_is_ready(dss)) {
		LOG_ERR("DSS not ready: safety layer will not be shown");
		return -ENODEV;
	}
	layer = am62p_dss_safety_buffer(dss, &layer_w, &layer_h, &layer_stride);
	LOG_INF("safety layer %ux%u ARGB8888 at %p", layer_w, layer_h, layer);
	if (fw_display_slint_init(layer_w, layer_h) != 0) {
		LOG_ERR("Slint safety layer failed to start; the panel stays blank");
		layer = NULL;
		return -EIO;
	}
	(void)am62p_dss_safety_premultiplied(dss, true);
	first_picture_init(&first, IS_ENABLED(CONFIG_MCUI_FW_FIRST_PICTURE_COMPOSED)
					   ? CONFIG_MCUI_FW_FIRST_PICTURE_DEADLINE_MS : 0);
	am62p_dss_set_vsync_callback(dss, dss_vsync_cb, NULL);
	t_init_ms = k_uptime_get_32();
	int rc = am62p_dss_output_enable(dss, true);

	if (first_picture_lit(&first)) {
		/* not held dark: lit from the start, whoever left the backlight off */
		backlight_on();
	}
	return rc;
}

/* The picture the layer is drawn for: the application's only when the
 * Supervisor reports it running, its newest frame is a live one and the DSS
 * shows the plane.
 */
static bool app_picture_shown(const struct plat *p)
{
	bool rich = plat_rich_ui_alive(p);
	bool shown = rich && app_frame_live && am62p_dss_app_plane_on_screen(dss);

	rich_ui_seen = rich; /* for the vsync interrupt, which cannot take the model's lock */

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
	unsigned int key = irq_lock();

	(void)first_picture_deadline(&first, k_uptime_get_32(), shown);
	bool alive = first_picture_layer_alive(&first, shown);

	irq_unlock(key);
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
	struct am62p_dss_stats st;

	if (timeline_printed || t_backlight_ms == 0U ||
	    (first.kind != FIRST_PICTURE_OWN && t_transparent_ms == 0U)) {
		return;
	}
	timeline_printed = true;
	am62p_dss_get_stats(dss, &st);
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
	/* Ownership: the back buffer is ours only once the previous flip has been
	 * latched; until then it is the one being scanned out.  Try again next tick.
	 */
	if (!am62p_dss_safety_back_free(dss)) {
		render_deferred++;
		return -EBUSY;
	}
	/* the last flip is on the panel */
	front_opaque = flipped_opaque;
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
		k_sched_lock();
		if (!app_frame_live) {
			(void)am62p_dss_enable_app_plane(dss, false);
			plane_on = false;
		}
		k_sched_unlock();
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
	uint32_t *back = am62p_dss_safety_buffer(dss, &layer_w, &layer_h, &layer_stride);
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
		/* nothing changed on screen (or the renderer is down): no flip */
		return 0;
	}
	uint32_t t1 = k_cycle_get_32();

	sys_cache_data_flush_range(back, layer_h * layer_stride);
	/* the flip and what it carries, as one step for the vsync interrupt */
	unsigned int key = irq_lock();

	(void)am62p_dss_safety_flip(dss);
	flipped_opaque = !alive;
	layer_flipped = true;
	irq_unlock(key);
	render_cycles_last = t1 - t0;
	convert_cycles_last = k_cycle_get_32() - t1;
	frames++;
	/* The model's frame counter follows the layer that is actually on the
	 * panel: the Supervisor and the safety layer itself read it as the sign
	 * that the R5F still draws.
	 */
	p->safety_frame++;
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
	struct am62p_dss_plane_cfg cfg = {
		.pa = (uintptr_t)f->pa, .width = f->width, .height = f->height,
		.stride_bytes = f->stride_bytes, .format = f->format, .seq = f->seq,
	};

	if (am62p_dss_set_app_buffer(dss, &cfg) != 0) {
		return;
	}
	/* One GO per frame: set_app_buffer commits the new address; enabling the
	 * plane again would issue a second GO and stall a whole vsync.  The first
	 * frame comes on under the opaque layer; fw_display_render() opens the
	 * layer when the DSS reports the plane latched.
	 */
	if (!plane_on) {
		(void)am62p_dss_enable_app_plane(dss, true);
		plane_on = true;
	}
	app_frame_live = true;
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

void fw_display_stats(uint32_t *safety_frames, struct am62p_dss_stats *dss_stats,
		      struct cluster_frame *frame)
{
	*safety_frames = frames;
	LOG_INF("safety render %u us + convert/flush %u us (%u rows), deferred %u",
		render_cycles_last / 25, convert_cycles_last / 25,
		PLAT_DISPLAY_H, render_deferred);
	if (device_is_ready(dss)) {
		am62p_dss_get_stats(dss, dss_stats);
	}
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

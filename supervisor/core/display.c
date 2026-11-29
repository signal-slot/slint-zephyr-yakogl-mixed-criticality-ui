/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Display compositor.
 *
 * Target: the R5F owns a DSS pipeline (the safety layer drawn by Slint) on
 * top of the A53 pipeline (app surface); the hardware composites.  The A53
 * only fills the application plane: the focused app's frame, or black while
 * no app is running.  The simulator has no safety layer of its own, so it
 * shows the same application plane on its display device.
 */

#include "supervisor.h"
#include <zephyr/logging/log.h>
#include <string.h>
#include <zephyr/cache.h>
#if defined(CONFIG_MCUI_SCANOUT_IMX95)
#include "scanout_imx95.h"
#endif
#if defined(CONFIG_MCUI_DISPLAY_DEVICE)
#include <zephyr/drivers/display.h>
#endif
#if defined(CONFIG_INPUT)
#include <zephyr/input/input.h>
#endif

LOG_MODULE_REGISTER(display, CONFIG_MCUI_LOG_LEVEL);

#define FB_PIXELS (PLAT_DISPLAY_W * PLAT_DISPLAY_H)

static uint16_t out_fb[FB_PIXELS] __aligned(64);
#if defined(CONFIG_MCUI_LINK_IPM)
/* physical == virtual is required for the hand-over (identity-mapped kernel VM) */
static uint16_t out_fb2[FB_PIXELS] __aligned(64);
static uint16_t out_fb3[FB_PIXELS] __aligned(64);
/* Three buffers with explicit ownership: one is being scanned out (the R5F
 * reports its seq at every vsync), one may be committed and waiting for the
 * next vsync, the third is drawn into.  No buffer is reused until the R5F has
 * confirmed it left the screen, whatever the flip latency.
 */
static uint16_t *hw_bufs[3] = {out_fb, out_fb2, out_fb3};
static uint32_t hw_buf_seq[3];
static uint32_t hw_seq_shown;
static bool hw_paced;         /* the last wait ended on a vsync report */
static uint32_t hw_stall_run; /* consecutive frames without a free buffer */
static int hw_buf_idx;
static uint32_t hw_seq;
BUILD_ASSERT(CONFIG_KERNEL_VM_BASE == CONFIG_SRAM_BASE_ADDRESS,
	     "frame hand-over assumes an identity-mapped kernel");
#endif
#if defined(CONFIG_MCUI_DISPLAY_DEVICE)
/* The QEMU ramfb (and most DSS configurations) take 32-bit pixels. */
static uint32_t out_argb[FB_PIXELS] __aligned(64);
#endif
#if defined(CONFIG_MCUI_LINK_RING)
/* The last wait ended on a vsync the frame-ring link reported: the M7 is
 * showing this image's frames, and the loop is paced by its flips. */
static bool ring_paced;
#endif
static struct app_slot *focus;
static struct display_stats stats;
static K_SEM_DEFINE(vsync_sem, 0, 1);
static struct k_thread comp_thread;
static K_THREAD_STACK_DEFINE(comp_stack, 4096);

void display_set_focus(struct app_slot *s)
{
	focus = s;
}

struct app_slot *display_get_focus(void)
{
	return focus;
}

/* one supervisor-owned front buffer per slot; the app never sees these */
static uint16_t front_bufs[MCUI_MAX_APPS][FB_PIXELS];
static struct k_mutex front_locks[MCUI_MAX_APPS];

void display_slot_reset(struct app_slot *s)
{
	/* The app's threads are gone at this point: a lock a dying present() left
	 * behind must not outlive it, so the mutex is simply re-initialised.
	 */
	k_mutex_init(&front_locks[s->index]);
	s->front = front_bufs[s->index];
	s->front_valid = false;
}

void display_on_present(struct app_slot *s, uint32_t seq)
{
	size_t n = MIN(s->surface_size, sizeof(front_bufs[0]));

	/* hand the finished frame over; blocks only while the compositor is
	 * reading the previous one (a few ms at most)
	 */
	k_mutex_lock(&front_locks[s->index], K_FOREVER);
	s->front = front_bufs[s->index];
	memcpy(s->front, s->surface, n);
	s->front_valid = true;
	k_mutex_unlock(&front_locks[s->index]);
	s->frames_presented++;
	s->last_present_seq = seq;
	s->last_present_ms = k_uptime_get();
}

void display_get_stats(struct display_stats *out)
{
	*out = stats;
}

const uint16_t *display_output_fb(void)
{
	return out_fb;
}

uint32_t display_output_checksum_region(int x, int y, int w, int h)
{
	uint32_t sum = 2166136261u;

	for (int yy = y; yy < y + h && yy < PLAT_DISPLAY_H; yy++) {
		for (int xx = x; xx < x + w && xx < PLAT_DISPLAY_W; xx++) {
			sum = (sum ^ out_fb[yy * PLAT_DISPLAY_W + xx]) * 16777619u;
		}
	}
	return sum;
}

uint32_t display_hw_seq_shown(void)
{
#if defined(CONFIG_MCUI_LINK_IPM)
	return hw_seq_shown;
#elif defined(CONFIG_MCUI_LINK_RING)
	/* What the M7 wrote back into the frame ring, in the sender's
	 * numbering (link_ring.c). */
	return platform_link_ring_seq_shown();
#elif defined(CONFIG_MCUI_SCANOUT_IMX95)
	/* This core scans the panel: the frame on it is the last one the DPU
	 * took (scanout_imx95.c); the buffers of earlier frames are free. */
	return scanout_imx95_seq_shown();
#elif defined(CONFIG_MCUI_LINK_NONE)
	/* The stub link drops every frame: none is ever on a screen, so every
	 * seq handed over counts as gone and its buffer is free again. */
	return UINT32_MAX;
#else
	return 0;
#endif
}

/* returns false when no frame was produced */
static bool composite(void)
{
	struct app_slot *s = focus;
	const uint16_t *app = (s && s->state == CLUSTER_APP_RUNNING && s->front_valid) ? s->front : NULL;
	bool used_app = false;
#if defined(CONFIG_MCUI_RICH_UI_SLINT)
	/* The rich UI renderer draws the frame and hands it over itself; the
	 * picture follows the focused slot's state, not its presents. */
	if (rich_ui_active()) {
		rich_ui_vsync(s != NULL && s->state == CLUSTER_APP_RUNNING);
		stats.composited_frames++;
		return true;
	}
	/* Not up yet (its first frame is about a second away): nothing of
	 * the A53 on the panel, only the safety layer, which stays opaque
	 * until the R5F has a rich-UI frame on its plane (platform/fw/src/
	 * display_hw.c). The application's own software-drawn picture is not
	 * the product's picture in this configuration: it showed until the
	 * rich UI came, a third cluster between the R5F's and the rich UI's
	 * (owner, 2026-11-08). */
	app = NULL;
#endif
#if defined(CONFIG_MCUI_LINK_IPM)
	/* Ownership: the R5F shows the newest frame it has and reports its seq at
	 * every vsync.  A buffer is ours again only once a newer frame is on screen
	 * (its seq is below the shown one); the shown buffer and anything newer
	 * still queued in the R5F belong to the display.  Never used buffers are
	 * ours, and while the application plane is off nothing is scanned out.
	 */
	int pick = -1;

	for (int i = 0; i < 3; i++) {
		int c = (hw_buf_idx + 1 + i) % 3;
		uint32_t seq = hw_buf_seq[c];

		if (seq == 0 || seq < hw_seq_shown || (app == NULL && seq != hw_seq_shown)) {
			pick = c;
			break;
		}
	}
	if (pick < 0) {
		/* Every buffer is on screen or queued: skip this vsync instead of
		 * drawing into one of them.  If the R5F stopped reporting vsyncs, or
		 * the stall persists, fall back to round robin so the display never
		 * freezes completely.
		 */
		if (hw_paced && ++hw_stall_run < 6) {
			stats.hw_stalls++;
			return false;
		}
		stats.hw_stall_fallbacks++;
		pick = hw_buf_idx;
		for (int i = 0; i < 3; i++) {
			int c = (hw_buf_idx + 1 + i) % 3;

			if (hw_buf_seq[c] != hw_seq_shown && hw_buf_seq[c] != hw_seq) {
				pick = c;
				break;
			}
		}
	}
	hw_stall_run = 0;
	hw_buf_idx = pick;
	uint16_t *out_fb = hw_bufs[hw_buf_idx];
#endif

	if (app && k_mutex_lock(&front_locks[s->index], K_MSEC(8)) != 0) {
		/* the app is mid-present for too long: skip this vsync, keep the last frame */
		stats.front_busy++;
		return false;
	}
	/* One plane, one copy: the app frame as it is, or black while no app is
	 * running (on the target the R5F turns its plane off at the same moment).
	 */
	if (app) {
		memcpy(out_fb, app, sizeof(uint16_t) * FB_PIXELS);
		used_app = true;
	} else {
		memset(out_fb, 0, sizeof(uint16_t) * FB_PIXELS);
	}
#if defined(CONFIG_MCUI_DISPLAY_DEVICE)
	for (int i = 0; i < FB_PIXELS; i++) {
		uint16_t p = out_fb[i];
		uint32_t r = (p >> 11) & 0x1F, g = (p >> 5) & 0x3F, b = p & 0x1F;

		out_argb[i] = 0xFF000000u | ((r << 3 | r >> 2) << 16) | ((g << 2 | g >> 4) << 8) |
			      (b << 3 | b >> 2);
	}
#endif
	if (app) {
		k_mutex_unlock(&front_locks[s->index]);
	}
	stats.composited_frames++;
	if (used_app) {
		stats.app_frames_used++;
	}
#if defined(CONFIG_MCUI_LINK_IPM)
	/* The R5F owns the DSS: hand the finished frame over by physical address. */
	sys_cache_data_flush_range(out_fb, sizeof(uint16_t) * FB_PIXELS);
	struct cluster_frame f = {
		.pa = (uintptr_t)out_fb, .width = PLAT_DISPLAY_W, .height = PLAT_DISPLAY_H,
		.stride_bytes = PLAT_DISPLAY_W * 2, .format = CLUSTER_FRAME_FMT_RGB565, .seq = ++hw_seq,
		.app_alive = app != NULL,
	};

	hw_buf_seq[hw_buf_idx] = f.seq;
	platform_link_send_frame(&f);
#endif
#if defined(CONFIG_MCUI_DISPLAY_DEVICE)
	const struct device *dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

	if (device_is_ready(dev)) {
		struct display_buffer_descriptor desc = {
			.buf_size = sizeof(out_argb),
			.width = PLAT_DISPLAY_W,
			.height = PLAT_DISPLAY_H,
			.pitch = PLAT_DISPLAY_W,
		};
		display_write(dev, 0, 0, &desc, out_argb);
	}
#endif
	return true;
}

static void comp_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		(void)composite();
		app_post_event_all(CLUSTER_EV_VSYNC);
		/* one frame per panel vsync when the R5F reports them; timer otherwise */
#if defined(CONFIG_MCUI_LINK_IPM)
		/* paced by the R5F vsync; the fallback sits well above one period so a
		 * late vsync never doubles a frame
		 */
		hw_paced = k_sem_take(&vsync_sem, K_MSEC(3000 / CONFIG_MCUI_DISPLAY_FPS)) == 0;
#elif defined(CONFIG_MCUI_LINK_RING)
		/* Paced by the M7 while it shows this image's frames: each
		 * frame it puts on the panel is a vsync report (link_ring.c),
		 * with the same long fallback as above. The M7 reports nothing
		 * while it has no frame to show (no M7, the application down,
		 * the first frame not out yet); a wait that ended without a
		 * report is followed by the plain timer, so the loop keeps the
		 * panel's rate until the reports come. */
		ring_paced = k_sem_take(&vsync_sem,
					K_MSEC((ring_paced ? 3000 : 1000) /
					       CONFIG_MCUI_DISPLAY_FPS)) == 0;
#else
		/* no vsync source (QEMU / simulator): plain timer */
		(void)k_sem_take(&vsync_sem, K_MSEC(1000 / CONFIG_MCUI_DISPLAY_FPS));
#endif
	}
}

void display_vsync_notify(uint32_t app_seq_shown)
{
#if defined(CONFIG_MCUI_LINK_IPM)
	sup_timeline_mark(SUP_TL_VSYNC);
	if (app_seq_shown != 0U) {
		sup_timeline_mark(SUP_TL_SHOWN);
	}
	hw_seq_shown = app_seq_shown;
#elif defined(CONFIG_MCUI_LINK_RING)
	/* The link keeps the seq itself (display_hw_seq_shown() asks it): a
	 * report here is always a frame of this image on the panel. */
	ARG_UNUSED(app_seq_shown);
	sup_timeline_mark(SUP_TL_VSYNC);
	sup_timeline_mark(SUP_TL_SHOWN);
#else
	ARG_UNUSED(app_seq_shown);
#endif
	k_sem_give(&vsync_sem);
}

void display_push_touch(int type, int x, int y)
{
	struct cluster_input_event ev = {
		.type = type, .x = x, .y = y, .timestamp_ms = (uint64_t)k_uptime_get(),
	};
	struct app_slot *s = focus;

	if (type == CLUSTER_INPUT_TOUCH_DOWN || type == CLUSTER_INPUT_TOUCH_UP) {
		app_touch_state(type == CLUSTER_INPUT_TOUCH_DOWN);
	}
	if (s && s->state == CLUSTER_APP_RUNNING && (s->caps & CLUSTER_CAP_INPUT)) {
		if (k_msgq_put(&s->input_q, &ev, K_NO_WAIT) == 0) {
			app_post_event(s, CLUSTER_EV_INPUT);
		}
	} else if (type == CLUSTER_INPUT_TOUCH_DOWN) {
		/* An app that does not consume touch: press stops it (the R5F safety
		 * layer keeps running alone), release starts it again.
		 */
		LOG_INF("touch down at %d,%d (no app consumes input)", x, y);
		app_touch_press();
	} else if (type == CLUSTER_INPUT_TOUCH_UP) {
		LOG_INF("touch up at %d,%d", x, y);
		app_touch_release();
	}
}

#if defined(CONFIG_INPUT)
static int tx, ty;

static void input_cb(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	LOG_DBG("input: dev %s type %u code %u value %d", evt->dev ? evt->dev->name : "?", evt->type,
		evt->code, evt->value);
	switch (evt->code) {
	case INPUT_ABS_X:
		tx = evt->value;
		break;
	case INPUT_ABS_Y:
		ty = evt->value;
		break;
	case INPUT_BTN_TOUCH:
	case INPUT_BTN_LEFT: /* QEMU's virtio tablet reports a mouse button */
		display_push_touch(evt->value ? CLUSTER_INPUT_TOUCH_DOWN : CLUSTER_INPUT_TOUCH_UP, tx, ty);
		break;
	default:
		break;
	}
}
INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);
#endif

int display_init(void)
{
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		k_mutex_init(&front_locks[i]);
	}
#if defined(CONFIG_INPUT) && DT_HAS_CHOSEN(zephyr_touch)
	const struct device *touch = DEVICE_DT_GET(DT_CHOSEN(zephyr_touch));

	LOG_INF("touch device %s: %s", touch->name, device_is_ready(touch) ? "ready" : "NOT READY");
#endif
#if defined(CONFIG_MCUI_DISPLAY_DEVICE)
	const struct device *dev = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));

	if (device_is_ready(dev)) {
		display_set_pixel_format(dev, PIXEL_FORMAT_ARGB_8888);
		display_blanking_off(dev);
		LOG_INF("display: %s %dx%d ARGB8888", dev->name, PLAT_DISPLAY_W, PLAT_DISPLAY_H);
	} else {
		LOG_WRN("display device not ready; compositing to memory only");
	}
#endif
	k_thread_create(&comp_thread, comp_stack, K_THREAD_STACK_SIZEOF(comp_stack), comp_thread_fn,
			NULL, NULL, NULL, CONFIG_MCUI_DISPLAY_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&comp_thread, "compositor");
#if defined(CONFIG_MCUI_RICH_UI_SLINT)
	rich_ui_init();
#endif
	return 0;
}

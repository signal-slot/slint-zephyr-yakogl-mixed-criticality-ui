/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Rich UI: the Slint meter cluster and medical monitor drawn by the GPU
 * inside the Supervisor (the program is supervisor/rich_ui, this
 * repository's crate; yakogl provides the GL: YakoGL and its driver for the
 * board's GPU, the PowerVR on the AM62P, the Vivante on the i.MX8MP. This file
 * is EGL and GL ES 2.0 and names neither).
 *
 * Slint's FemtoVG renderer needs the whole OpenGL ES 2.0 API in its own
 * address space, so it cannot live behind the app sandbox (which exposes a
 * fixed 2D command list, not GL). The renderer therefore runs here, trusted,
 * on its own thread, and draws into scan-out buffers that are
 * handed to the R5F exactly like a composited app frame. The application in
 * slot 0 stays the unit that is sandboxed, faulted and restarted: the rich
 * UI is shown only while that slot is RUNNING. While it is not, the frames
 * carry app_alive = 0, the R5F hides the application plane and paints its
 * own opaque background under the safety elements, and nothing of the rich
 * UI remains on screen -- the same picture an app fault gives with a
 * software-rendered app.
 *
 * The R5F-owned elements are not drawn here: in the cluster the telltales,
 * gear, READY, the speed digits, the fuel segments and litres; in the monitor
 * the vital values, their tiles and the alarm pills (include/cluster/
 * ui_layout.h). The UI's `standalone` property is off, so those pixels come
 * from the safety layer alone.
 *
 * Which design is drawn is the safety layer's choice (plat_scene() on the
 * R5F: the running application's, or `plat scene` on the R5F shell), which
 * the R5F publishes in its snapshot; so the two layers always show one
 * design.
 *
 * Buffers: XRGB8888 scan-out buffers the platform link provides
 * (platform_link_frame_buffers(): the link knows where the other side can
 * scan a frame from), with the same ownership rule as the compositor's
 * (display.c): a buffer is drawn into only when the R5F has reported a newer
 * frame on screen. The CPU records frame N+1 while the GPU
 * renders frame N (eglSwapBuffers returns once the previous kick completed),
 * so the buffer handed over each vsync is the one that finished, not the one
 * just submitted.
 *
 * "The R5F" above is whoever is behind the platform link (platform_link_*,
 * supervisor.h): the hand-over, the vsync pacing and the snapshot all go
 * through it. On the i.MX8MP it is the M7 behind the frame ring
 * (link_ring.c): the buffers are the ring's, in the M7's carve-out; a frame
 * handed over is published; the M7 blends its safety layer into that buffer
 * and flips the panel to it, and the sequence number it writes back is the
 * vsync report and the "on screen" the buffer rule waits for. The M7 has no
 * plane to hide: the frame with app_alive = 0 makes it fall back to its own
 * picture, as when the A53 is gone. Its page carries the vehicle only, so
 * the scene is always the meter cluster there. With the stub link
 * (link_none.c) there is no consumer: every frame is rendered, handed to the
 * link and dropped there, the loop is paced by the compositor's timer, and
 * the snapshot is empty (the cluster at rest with every value invalid).
 */
#include "supervisor.h"
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_heap.h>
#include <EGL/egl.h>
#include <GLES2/gl2.h>
#include <stdio.h>
#include <string.h>
#include <cluster/frame_ring.h>
#include <cluster/ui_layout.h>
#include <rich_ui_slint.h>

LOG_MODULE_REGISTER(rich_ui, CONFIG_MCUI_LOG_LEVEL);

/* UI_W and UI_H: the panel, from <cluster/ui_layout.h> (the layout both
 * layers are drawn to), selected by Kconfig's MCUI_PANEL. PLAT_DISPLAY_W and
 * PLAT_DISPLAY_H are the same two numbers, and the crate is built with the
 * same panel's Slint layout (rich_ui.cmake, CONFIG_MCUI_PANEL_NAME). */
/* Four: one on the panel, one handed to the R5F and not yet latched, one
 * whose GPU work completes during the next vsync, and the one being drawn.
 * With three, every other vsync found none free and was skipped (AM62P,
 * 2026-11-07: 120 frames in 3.1 s, 63 skipped, with 14 ms of work a frame).
 * The buffers themselves are the platform link's: their physical addresses
 * are given to EGL, which maps them for the GPU, and handed back over the
 * link frame by frame. This file never touches a pixel of them. */
#define UI_BUFS PLATFORM_LINK_FRAME_BUFS
#define UI_BUFS_MIN 2   /* one handed over, one being drawn */
#define UI_STRIDE (UI_W * 4)

/* The UI heap (Slint, femtovg, glyph textures): a sys_heap over a static
 * arena, handed to the Rust global allocator through slint_heap_alloc/free. */
static uint8_t s_ui_heap_mem[CONFIG_MCUI_RICH_UI_HEAP_KB * 1024u] __noinit __aligned(64);
static struct sys_heap s_ui_heap;

/* The rich UI's entry points: supervisor/rich_ui/include/rich_ui_slint.h. Every
 * one is called from the rich UI thread only (Slint's unsafe-single-threaded
 * contract). */

/* ------------------------------------------------------------------ medical
 * The waveform history of the medical monitor, built from the R5F's ECG stream
 * the way apps/medmon/main.c drew it (that C app was removed on 2026-09-21):
 * one sample per pixel at 250 Hz across
 * the channel (MD_WAVE_CMD_W, the layout's), a sweep cursor that erases a
 * short gap ahead of itself, the SpO2 pleth and respiration traces derived
 * from the ECG clock. Each channel is handed to Slint as SVG path commands in
 * its MD_WAVE_CMD_W x MD_WAVE_CMD_H viewbox. */
#define MD_W MD_WAVE_CMD_W
#define MD_CH 5
#define MD_GAP 10
#define MD_BASE_DY 64
static uint8_t s_wave_y[MD_CH][MD_W];    /* y per pixel column, 0 = no sample yet */
static uint32_t s_wave_head;             /* pixel column the next sample lands in */
static uint32_t s_resp_q4;               /* respiration cursor, 1/4 px */
static int32_t s_pleth_phase, s_pleth_last_r;
static int16_t s_prev_ii;
static uint32_t s_resp_phase;
static uint32_t s_ecg_cursor;
static char s_wave_cmds[MD_CH][MD_W * 10 + 16];

static void wave_reset(void)
{
	memset(s_wave_y, 0, sizeof(s_wave_y));
	s_wave_head = 0;
	s_resp_q4 = 0;
	s_pleth_phase = 0;
	s_pleth_last_r = 0;
	s_prev_ii = 0;
	s_resp_phase = 0;
}

/* trace_push() of the former apps/medmon/main.c: clamp into the band below the label */
static uint8_t wave_pixel(int base_dy, int scale_div, int16_t v)
{
	int y = base_dy - v / scale_div;

	if (y < 22) {
		y = 22;
	} else if (y > 97) {
		y = 97;
	}
	return (uint8_t)y;
}

static void wave_put(int ch, uint32_t col, uint8_t y)
{
	s_wave_y[ch][col % MD_W] = y;
}

/* the pulse shape of the former apps/medmon/main.c (quick rise, exponential fall, bump) */
static int16_t pleth_value(int32_t phase, int32_t period)
{
	static const uint16_t fall[26] = {
		2600, 2323, 2076, 1855, 1657, 1481, 1323, 1182, 1056, 944, 843, 753, 673,
		601, 537, 480, 429, 383, 342, 306, 273, 244, 218, 195, 174, 156,
	};

	if (period <= 0) {
		return 0;
	}
	int32_t u = phase * 1000 / period;

	if (u >= 1000) {
		return 0;
	}
	if (u < 120) {
		int32_t r = 1000 - (120 - u) * 1000 / 120;

		return (int16_t)(2600 * (2000 - r) * r / 1000000);
	}
	int32_t k = (u - 120) / 35, frac = (u - 120) % 35;
	int32_t f = fall[k] + ((int32_t)fall[k + 1 < 26 ? k + 1 : 25] - fall[k]) * frac / 35;

	if (u > 300 && u < 460) {
		f += (u < 380 ? u - 300 : 460 - u) * 5;
	}
	return (int16_t)f;
}

/* Pull every ECG block the R5F published since the last frame into the
 * channel histories (ECG I..III from the stream, pleth/resp derived). */
/*
 * The R5F sends the ECG in blocks of CLUSTER_ECG_BLOCK_SAMPLES (32 samples,
 * 128 ms at 250 Hz). Drawn as they came, the traces jumped 32 px eight times
 * a second while the screen was redrawn at 60 (owner, 2026-11-07: "it does
 * not look like 60 fps"). A monitor's sweep moves at a constant speed: the
 * samples go into a queue and every frame plays out as many as the time
 * since the last frame holds (250 a second, about 4 px a frame), one block
 * and a little behind the stream (PLAY_PREBUF) so the queue never runs dry
 * between two blocks. The R5F's clock and this core's drift apart slowly: a
 * queue twice the prebuffer deep plays one extra sample a frame until it is
 * not.
 */
struct ecg_sample {
	int16_t v[CLUSTER_ECG_LEADS];
	uint8_t lead_mask;
};
#define ECG_FIFO 256
#define PLAY_PREBUF 40   /* samples: one block (32) and 32 ms */
static struct ecg_sample s_ecg_fifo[ECG_FIFO];
static uint32_t s_ecg_head, s_ecg_count;
static bool s_playing;
static int64_t s_play_ms;
static uint32_t s_play_acc;   /* sample-milliseconds not yet played */

static void wave_sample(const struct ecg_sample *e, int32_t beat_samples, int32_t rr)
{
	for (int l = 0; l < CLUSTER_ECG_LEADS; l++) {
		if (e->lead_mask & (1U << l)) {
			wave_put(l, s_wave_head, wave_pixel(MD_BASE_DY, 70, e->v[l]));
		} else {
			wave_put(l, s_wave_head, 0);
		}
	}
	int16_t ii = (e->lead_mask & 2) ? e->v[1] : 0;

	s_pleth_last_r++;
	if (ii > 1800 && s_prev_ii <= 1800 && s_pleth_last_r > 60) {
		s_pleth_phase = -50;
		s_pleth_last_r = 0;
	}
	s_prev_ii = ii;
	s_pleth_phase++;
	wave_put(3, s_wave_head,
		 wave_pixel(MD_BASE_DY + 10, 50,
			    (e->lead_mask & 2) && beat_samples && s_pleth_phase >= 0
				    ? pleth_value(s_pleth_phase, beat_samples) : 0));
	/* respiration advances a quarter pixel per sample (6.25 mm/s) */
	s_resp_phase += (uint32_t)(65536 * rr / (60 * 250));
	uint32_t u = s_resp_phase & 0xffff;
	int32_t half = u < 32768 ? (int32_t)u : (int32_t)(65536 - u);
	int32_t sv = 4 * half * (32768 - half) / 32768;

	s_resp_q4++;
	wave_put(4, s_resp_q4 / 4,
		 wave_pixel(MD_BASE_DY - 14, 90, (int16_t)(u < 32768 ? sv / 12 : -sv / 12)));
	s_wave_head++;
	/* erase the gap ahead of the cursor, like the sweeping monitor */
	for (int g = 1; g <= MD_GAP; g++) {
		for (int ch = 0; ch < 4; ch++) {
			wave_put(ch, s_wave_head + g, 0);
		}
		wave_put(4, s_resp_q4 / 4 + g, 0);
	}
}

static void wave_feed(int32_t hr, int32_t rr)
{
	struct cluster_ecg_block blk;
	int32_t beat_samples = hr > 20 ? 250 * 60 / hr : 0;
	const int64_t now = k_uptime_get();
	uint32_t due;

	if (rr <= 2) {
		rr = 16;
	}
	while (platform_link_ecg_read(&s_ecg_cursor, &blk) == 1) {
		for (int i = 0; i < CLUSTER_ECG_BLOCK_SAMPLES; i++) {
			struct ecg_sample *e;

			if (s_ecg_count == ECG_FIFO) {   /* drop the oldest */
				s_ecg_head = (s_ecg_head + 1) % ECG_FIFO;
				s_ecg_count--;
			}
			e = &s_ecg_fifo[(s_ecg_head + s_ecg_count) % ECG_FIFO];
			for (int l = 0; l < CLUSTER_ECG_LEADS; l++) {
				e->v[l] = blk.samples[l][i];
			}
			e->lead_mask = blk.lead_mask;
			s_ecg_count++;
		}
	}
	if (!s_playing) {
		if (s_ecg_count < PLAY_PREBUF) {
			return;
		}
		s_playing = true;
		s_play_ms = now;
		s_play_acc = 0;
	}
	s_play_acc += (uint32_t)(now - s_play_ms) * 250u;
	s_play_ms = now;
	due = s_play_acc / 1000u;
	s_play_acc %= 1000u;
	if (s_ecg_count > 2u * PLAY_PREBUF) {
		due++;
	}
	for (; due > 0u && s_ecg_count > 0u; due--) {
		wave_sample(&s_ecg_fifo[s_ecg_head], beat_samples, rr);
		s_ecg_head = (s_ecg_head + 1) % ECG_FIFO;
		s_ecg_count--;
	}
	if (s_ecg_count == 0u) {
		s_playing = false;   /* the stream stopped: wait for a prebuffer again */
	}
}

/* One channel as "M x y L x y ..." over the columns that hold a sample. */
static const char *wave_commands(int ch)
{
	char *out = s_wave_cmds[ch], *w = out;
	const char *end = out + sizeof(s_wave_cmds[ch]) - 16;
	bool open = false;

	for (uint32_t x = 0; x < MD_W && w < end; x++) {
		uint8_t y = s_wave_y[ch][x];

		if (y == 0) {
			open = false;
			continue;
		}
		w += snprintf(w, (size_t)(end - w), "%c%u %u ", open ? 'L' : 'M', (unsigned)x,
			      (unsigned)y);
		open = true;
	}
	*w = '\0';
	return out;
}

void *slint_heap_alloc(size_t alignment, size_t size)
{
	return sys_heap_aligned_alloc(&s_ui_heap, alignment, size);
}

void slint_heap_free(void *ptr)
{
	sys_heap_free(&s_ui_heap, ptr);
}

static const void *get_proc(const char *name)
{
	return (const void *)eglGetProcAddress(name);
}

static struct {
	bool active;            /* renderer up: frames come from here, not the compositor */
	EGLDisplay dpy;
	EGLContext ctx;
	int nbufs;                  /* scan-out buffers the link gave, UI_BUFS_MIN..UI_BUFS */
	uint64_t fb_pa[UI_BUFS];    /* their physical addresses */
	EGLSurface surf[UI_BUFS];
	struct gles_native_window win[UI_BUFS];
	uint32_t seq_of[UI_BUFS];   /* hand-over seq of each buffer's last frame, 0 = never */
	int rendering;              /* buffer the GPU may still be writing, -1 = none */
	uint32_t seq;               /* last hand-over seq */
	uint32_t frame;
	int64_t t0_ms;              /* uptime at the first frame: Slint's clock starts there */
	int scene;                  /* RICH_UI_SCENE_*: follows the safety layer's */
	bool plane_on;              /* the R5F was told a frame is alive */
	uint32_t frames_drawn, frames_skipped, faults;
} R = { .rendering = -1 };

static K_SEM_DEFINE(vsync_sem, 0, 1);
static volatile bool s_app_alive;
static int64_t s_down_since;   /* when the slot last left RUNNING, 0 = never */
static struct k_thread ui_thread;
static K_THREAD_STACK_DEFINE(ui_stack, CONFIG_MCUI_RICH_UI_STACK_SIZE);

static int egl_setup(void)
{
	static const EGLint cfg_attribs[] = {
		EGL_RED_SIZE, 8, EGL_GREEN_SIZE, 8, EGL_BLUE_SIZE, 8, EGL_ALPHA_SIZE, 8,
		/* femtovg fills concave paths and strokes through the
		 * stencil; it uses no depth (yakogl examples/slint) */
		EGL_STENCIL_SIZE, 8, EGL_SURFACE_TYPE, EGL_WINDOW_BIT,
		EGL_RENDERABLE_TYPE, EGL_OPENGL_ES2_BIT, EGL_NONE,
	};
	static const EGLint ctx_attribs[] = { EGL_CONTEXT_CLIENT_VERSION, 2, EGL_NONE };
	static const EGLint single_buffer[] = { EGL_RENDER_BUFFER, EGL_SINGLE_BUFFER, EGL_NONE };
	EGLConfig cfg;
	EGLint n = 0;

	R.nbufs = platform_link_frame_buffers(UI_W, UI_H, R.fb_pa, UI_BUFS);
	if (R.nbufs < UI_BUFS_MIN) {
		LOG_ERR("the platform link has no scan-out buffers for %ux%u (%d)", UI_W, UI_H,
			R.nbufs);
		return -ENOMEM;
	}
	R.dpy = eglGetDisplay(EGL_DEFAULT_DISPLAY);
	if (!eglInitialize(R.dpy, NULL, NULL) || !eglChooseConfig(R.dpy, cfg_attribs, &cfg, 1, &n) ||
	    n != 1) {
		LOG_ERR("EGL init failed: 0x%x", eglGetError());
		return -ENODEV;
	}
	R.ctx = eglCreateContext(R.dpy, cfg, EGL_NO_CONTEXT, ctx_attribs);
	for (int i = 0; i < R.nbufs; i++) {
		R.win[i].phys = R.fb_pa[i];
		R.win[i].width = UI_W;
		R.win[i].height = UI_H;
		R.win[i].stride_bytes = UI_STRIDE;
		R.win[i].format = GLES_NATIVE_FORMAT_XRGB8888;
		/* EGL_SINGLE_BUFFER: rendered in place into the buffer, which
		 * is what the display scans out. The default, EGL_BACK_BUFFER,
		 * gives each window back buffers of EGL's own in the GPU pool
		 * (2026-11-07, AM62P: 14.4 MiB no GL object owned, with the
		 * pool full and stencil draws refused). */
		R.surf[i] = eglCreateWindowSurface(R.dpy, cfg, &R.win[i], single_buffer);
		if (R.surf[i] == EGL_NO_SURFACE) {
			LOG_ERR("EGL surface %d failed: 0x%x", i, eglGetError());
			return -ENODEV;
		}
	}
	if (R.ctx == EGL_NO_CONTEXT || !eglMakeCurrent(R.dpy, R.surf[0], R.surf[0], R.ctx)) {
		LOG_ERR("EGL context failed: 0x%x", eglGetError());
		return -ENODEV;
	}
	glViewport(0, 0, UI_W, UI_H);
	return 0;
}

/* The vehicle as the R5F publishes it, in the form the rich UI takes it
 * (struct cluster_vehicle_state). Only what the application owns is shown:
 * the values the R5F draws itself stay with the safety layer (`standalone`
 * is off), even though they are set here for the derived colours. */
static void vehicle_from_snapshot(const struct cluster_snapshot *snap,
				  struct cluster_vehicle_state *v)
{
	const struct cluster_sensor_value *s;

	memset(v, 0, sizeof(*v));
#define OK(id) ((snap->sensors[id].flags & CLUSTER_SENSOR_VALID) != 0)
#define VAL(id) (OK(id) ? snap->sensors[id].value : 0)
	v->gen = 2;   /* a whole record (the sequence lock is the M7 page's; here it is a copy) */
	v->time_ms = (uint32_t)k_uptime_get();
	v->speed_kmh_x10 = VAL(CLUSTER_SENSOR_SPEED_KMH_X10);
	v->engine_rpm = VAL(CLUSTER_SENSOR_ENGINE_RPM);
	v->gear = VAL(CLUSTER_SENSOR_GEAR);
	v->fuel_ml = VAL(CLUSTER_SENSOR_FUEL_ML);
	v->fuel_tank_ml = VAL(CLUSTER_SENSOR_FUEL_TANK_ML);
	if (v->fuel_tank_ml <= 0) {
		v->fuel_tank_ml = 45000;
	}
	v->odometer_m = VAL(CLUSTER_SENSOR_ODOMETER_M);
	s = &snap->sensors[CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M];
	v->trip_m = s->value;
	v->valid = (OK(CLUSTER_SENSOR_SPEED_KMH_X10) ? CLUSTER_VEHICLE_VALID_SPEED : 0) |
		   (OK(CLUSTER_SENSOR_ENGINE_RPM) ? CLUSTER_VEHICLE_VALID_RPM : 0) |
		   (OK(CLUSTER_SENSOR_GEAR) ? CLUSTER_VEHICLE_VALID_GEAR : 0) |
		   (OK(CLUSTER_SENSOR_FUEL_ML) ? CLUSTER_VEHICLE_VALID_FUEL : 0) |
		   (OK(CLUSTER_SENSOR_FUEL_TANK_ML) ? CLUSTER_VEHICLE_VALID_TANK : 0) |
		   (OK(CLUSTER_SENSOR_ODOMETER_M) ? CLUSTER_VEHICLE_VALID_ODOMETER : 0) |
		   ((s->flags & CLUSTER_SENSOR_VALID) ? CLUSTER_VEHICLE_VALID_TRIP : 0) |
		   (OK(CLUSTER_SENSOR_INDICATOR) ? CLUSTER_VEHICLE_VALID_INDICATOR : 0);
	/* The indicator as the R5F reports it is the lamp as it is lit now, so
	 * the flasher phase is always "lit" here: the UI shows a lamp when the
	 * switch and the phase are both set. */
	v->lamps = ((VAL(CLUSTER_SENSOR_INDICATOR) & 1) ? CLUSTER_VEHICLE_LAMP_TURN_LEFT : 0) |
		   ((VAL(CLUSTER_SENSOR_INDICATOR) & 2) ? CLUSTER_VEHICLE_LAMP_TURN_RIGHT : 0) |
		   CLUSTER_VEHICLE_LAMP_BLINK_ON |
		   (v->engine_rpm > 0 ? CLUSTER_VEHICLE_ENGINE_RUNNING : 0);
#undef VAL
#undef OK
	v->warnings = snap->warnings &
		      (CLUSTER_WARN_FUEL_LOW | CLUSTER_WARN_FUEL_EMPTY | CLUSTER_WARN_ENGINE);
	v->source = CLUSTER_VEHICLE_SOURCE_INPUTS;
}

/* The patient as the R5F publishes it: what the safety layer draws itself
 * (the vital values, their tiles and the alarm pills) is set for the derived
 * colours only. *hr_out / *rr_out feed the derived pleth and respiration
 * traces (0 = not valid). */
static void patient_from_snapshot(const struct cluster_snapshot *snap, struct rich_ui_patient *pt,
				  int32_t *hr_out, int32_t *rr_out)
{
#define OK(id) ((snap->sensors[id].flags & CLUSTER_SENSOR_VALID) != 0)
#define VAL(id) (OK(id) ? snap->sensors[id].value : 0)
	memset(pt, 0, sizeof(*pt));
	pt->hr = VAL(CLUSTER_SENSOR_HEART_RATE_BPM);
	pt->spo2 = VAL(CLUSTER_SENSOR_SPO2_PCT);
	pt->resp = VAL(CLUSTER_SENSOR_RESP_RATE);
	pt->lead_mask = VAL(CLUSTER_SENSOR_LEAD_STATUS) & 0x7;
	pt->flags = (OK(CLUSTER_SENSOR_HEART_RATE_BPM) ? RICH_UI_PATIENT_HR_VALID : 0) |
		    (OK(CLUSTER_SENSOR_SPO2_PCT) ? RICH_UI_PATIENT_SPO2_VALID : 0) |
		    (OK(CLUSTER_SENSOR_RESP_RATE) ? RICH_UI_PATIENT_RESP_VALID : 0) |
		    ((snap->warnings & CLUSTER_WARN_LEAD_OFF) ? RICH_UI_PATIENT_LEAD_OFF : 0) |
		    ((snap->warnings & CLUSTER_WARN_SIGNAL_INVALID) ? RICH_UI_PATIENT_SIGNAL_INVALID : 0) |
		    ((snap->warnings & CLUSTER_WARN_HR_LIMIT) ? RICH_UI_PATIENT_HR_LIMIT : 0) |
		    ((snap->warnings & CLUSTER_WARN_SPO2_LOW) ? RICH_UI_PATIENT_SPO2_LOW : 0) |
		    (((k_uptime_get() / 500) & 1) ? RICH_UI_PATIENT_BLINK : 0);
	*hr_out = OK(CLUSTER_SENSOR_HEART_RATE_BPM) ? pt->hr : 0;
	*rr_out = OK(CLUSTER_SENSOR_RESP_RATE) ? pt->resp : 0;
#undef VAL
#undef OK
	pt->time_ms = (uint32_t)k_uptime_get();
	pt->frame = R.frame;
}

static void send_frame(int buf, bool alive)
{
	struct cluster_frame f = {
		.pa = buf >= 0 ? R.fb_pa[buf] : 0,
		.width = UI_W, .height = UI_H, .stride_bytes = UI_STRIDE,
		.format = CLUSTER_FRAME_FMT_XRGB8888, .seq = ++R.seq, .app_alive = alive,
	};

	if (buf >= 0) {
		R.seq_of[buf] = f.seq;
	}
	platform_link_send_frame(&f);
	R.plane_on = alive;
	if (alive) {
		sup_timeline_mark(SUP_TL_SENT);
	}
}

/* A buffer the display no longer holds and the GPU is not writing. */
static int pick_buffer(void)
{
	uint32_t shown = display_hw_seq_shown();

	for (int i = 0; i < R.nbufs; i++) {
		if (i == R.rendering) {
			continue;
		}
		if (R.seq_of[i] == 0 || R.seq_of[i] < shown) {
			return i;
		}
	}
	return -1;
}

/* The scene the safety layer draws, as the R5F published it. */
static int scene_of(const struct cluster_snapshot *snap)
{
	return snap->scene == 1 ? RICH_UI_SCENE_MEDICAL : RICH_UI_SCENE_CLUSTER;
}

/* This frame's state into the UI: the scene the safety layer shows and the
 * values of that scene. */
static void set_state(void)
{
	struct cluster_snapshot snap;
	int scene;

	platform_link_get_snapshot(&snap);
	scene = scene_of(&snap);
	if (scene != R.scene) {
		R.scene = scene;
		rich_ui_slint_set_scene(scene);
		wave_reset();
		LOG_INF("scene -> %s", scene == RICH_UI_SCENE_MEDICAL ? "medical monitor" : "meter cluster");
	}
	if (scene == RICH_UI_SCENE_MEDICAL) {
		struct rich_ui_patient pt;
		int32_t hr, rr;

		patient_from_snapshot(&snap, &pt, &hr, &rr);
		wave_feed(hr, rr);
		pt.cursor_x = (int32_t)(s_wave_head % MD_W);
		rich_ui_slint_set_patient(&pt);
		for (int ch = 0; ch < MD_CH; ch++) {
			(void)rich_ui_slint_set_wave(ch, wave_commands(ch));
		}
	} else {
		struct cluster_vehicle_state v;

		vehicle_from_snapshot(&snap, &v);
		rich_ui_slint_set_vehicle(&v, R.frame);
	}
}

static void ui_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	int rc;

	sup_timeline_mark(SUP_TL_UI_THREAD);
	sys_heap_init(&s_ui_heap, s_ui_heap_mem, sizeof(s_ui_heap_mem));
	if (egl_setup() != 0) {
		return;
	}
	sup_timeline_mark(SUP_TL_EGL);
	/* First frame: builds the component (the car at rest, at Slint clock 0),
	 * sets the scene and the values the R5F has published so far, and draws
	 * once, every animation finished (and proves the whole stack). */
	rc = rich_ui_slint_init(get_proc, UI_W, UI_H);
	if (rc == 0) {
		sup_timeline_mark(SUP_TL_BUILT);
		set_state();
		rc = rich_ui_slint_render(get_proc, UI_W, UI_H, RICH_UI_FIRST_CLOCK_MS);
	}
	if (rc != 0) {
		LOG_ERR("first Slint frame failed: %d (GL error 0x%x)", rc, glGetError());
		return;
	}
	sup_timeline_mark(SUP_TL_RENDERED);
	eglSwapBuffers(R.dpy, R.surf[0]);
	glFinish();
	sup_timeline_mark(SUP_TL_GPU_DONE);
	R.t0_ms = k_uptime_get();
	R.active = true;
	/* Frame 1 is a whole picture with the R5F's values in it and the GPU has
	 * finished it: it goes to the R5F now. Left for the loop below to draw
	 * again, the panel waited three more vsyncs for the same picture (one
	 * for the loop's first wake-up, one for its render, one for the
	 * hand-over at the start of the next period).
	 */
	{
		const struct app_slot *s = display_get_focus();

		if (s != NULL && s->state == CLUSTER_APP_RUNNING) {
			s_app_alive = true;
			send_frame(0, true);
		}
	}
	LOG_INF("rich UI up: Slint %s %ux%u XRGB8888, %u KiB heap",
		R.scene == RICH_UI_SCENE_MEDICAL ? "medical monitor" : "meter cluster", UI_W, UI_H,
		(unsigned)CONFIG_MCUI_RICH_UI_HEAP_KB);

	for (;;) {
		/* one frame per panel vsync (the R5F reports them); the timeout keeps
		 * the loop alive should the reports stop */
		(void)k_sem_take(&vsync_sem, K_MSEC(3000 / CONFIG_MCUI_DISPLAY_FPS));
		if (!s_app_alive) {
			if (R.rendering >= 0) {
				glFinish();   /* nothing in flight while the plane is off */
				R.rendering = -1;
			}
			if (R.plane_on) {
				send_frame(-1, false);
				s_down_since = k_uptime_get();
			}
			continue;
		}
		/* The Supervisor restarts a faulted application within about 100 ms
		 * (a platform input change retries at once), too short to see. A
		 * demo may hold the safety-only picture a little longer; the
		 * application itself is not delayed. */
		if (CONFIG_MCUI_RICH_UI_DOWN_HOLD_MS > 0 && s_down_since != 0 &&
		    k_uptime_get() - s_down_since < CONFIG_MCUI_RICH_UI_DOWN_HOLD_MS) {
			continue;
		}
		s_down_since = 0;
		/* The previous frame, handed over now, at the start of the
		 * vsync period: its GPU work finished during the last one
		 * (glFinish returns at once), and the R5F has the whole period
		 * to take it for the next vsync. Handed over after this frame's
		 * render instead, it reached the R5F about 3 ms before the
		 * vsync and now and then missed it, which held a buffer one
		 * more period: 7-8 of 120 vsyncs found none free (2026-11-07). */
		if (R.rendering >= 0) {
			glFinish();
			send_frame(R.rendering, true);
			R.rendering = -1;
		}
		int buf = pick_buffer();

		if (buf < 0) {
			R.frames_skipped++;
			continue;
		}
		if (!eglMakeCurrent(R.dpy, R.surf[buf], R.surf[buf], R.ctx)) {
			LOG_ERR("eglMakeCurrent failed: 0x%x", eglGetError());
			R.faults++;
			continue;
		}
		const uint32_t c0 = k_cycle_get_32();

		set_state();
		const uint32_t c1 = k_cycle_get_32();

		rc = rich_ui_slint_render(get_proc, UI_W, UI_H,
					  RICH_UI_FIRST_CLOCK_MS + (uint32_t)(k_uptime_get() - R.t0_ms));
#if defined(CONFIG_YAKOGL_PVR_POOL_OWNERS)
		/* Measurement, PowerVR builds only (the option is yakogl's and
		 * exists for that GPU alone): the render pool's live memory by
		 * owner, at frame 30 and every 600 frames after. */
		if (R.frame % 600u == 30u) {
			extern void osal_zephyr_diag_print(void);

			osal_zephyr_diag_print();
		}
#endif
		if (rc != 0) {
			LOG_ERR("frame %u: rich_ui_slint_render failed: %d (GL error 0x%x)", R.frame, rc,
				glGetError());
			R.faults++;
			continue;
		}
		const uint32_t c2 = k_cycle_get_32();

		eglSwapBuffers(R.dpy, R.surf[buf]);   /* submits this frame */
		R.rendering = buf;   /* handed over at the next vsync */
		R.frame++;
		R.frames_drawn++;
		/* Every 120 frames: the time they took and where it went --
		 * set_state (snapshot, waveforms), the Slint render (CPU,
		 * recording the GL), eglSwapBuffers (the wait for the previous
		 * frame's GPU work), and the rest (the wait for the vsync). */
		{
			static uint32_t n, t_start, sum[3], max[3], skipped0;
			const uint32_t c3 = k_cycle_get_32();
			const uint32_t d[3] = { c1 - c0, c2 - c1, c3 - c2 };

			if (n == 0u) {
				t_start = c0;
				skipped0 = R.frames_skipped;
			}
			for (int k = 0; k < 3; k++) {
				sum[k] += d[k];
				max[k] = MAX(max[k], d[k]);
			}
			if (++n == 120u) {
				LOG_INF("rich %s: 120 frames in %u ms, skipped %u | state %u/%u us, "
					"render %u/%u us, swap %u/%u us (avg/max)",
					R.scene == RICH_UI_SCENE_MEDICAL ? "medical" : "cluster",
					k_cyc_to_ms_floor32(c3 - t_start), R.frames_skipped - skipped0,
					k_cyc_to_us_floor32(sum[0] / 120u), k_cyc_to_us_floor32(max[0]),
					k_cyc_to_us_floor32(sum[1] / 120u), k_cyc_to_us_floor32(max[1]),
					k_cyc_to_us_floor32(sum[2] / 120u), k_cyc_to_us_floor32(max[2]));
				n = 0u;
				memset(sum, 0, sizeof(sum));
				memset(max, 0, sizeof(max));
			}
		}
	}
}

bool rich_ui_active(void)
{
	return R.active;
}

void rich_ui_vsync(bool app_alive)
{
	s_app_alive = app_alive;
	k_sem_give(&vsync_sem);
}

void rich_ui_get_stats(uint32_t *drawn, uint32_t *skipped, uint32_t *faults)
{
	*drawn = R.frames_drawn;
	*skipped = R.frames_skipped;
	*faults = R.faults;
}

int rich_ui_init(void)
{
	k_thread_create(&ui_thread, ui_stack, K_THREAD_STACK_SIZEOF(ui_stack), ui_thread_fn, NULL,
			NULL, NULL, CONFIG_MCUI_RICH_UI_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&ui_thread, "rich_ui");
	return 0;
}

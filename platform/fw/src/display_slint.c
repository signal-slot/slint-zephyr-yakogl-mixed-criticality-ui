/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The safety layer drawn by Slint's software renderer (rust/src/lib.rs,
 * ui/safety.slint) instead of platform_core's hand-written renderer. This
 * file is the runtime the Rust staticlib needs on the R5F (a heap, a log, a
 * clock) and the bridge from the platform model to the UI's inputs.
 */

#include "fw.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/sys_heap.h>
#include <string.h>

LOG_MODULE_DECLARE(fw_display, CONFIG_MCUI_FW_LOG_LEVEL);

/* The UI heap: the item tree, the text layout scratch and the renderer's
 * dirty-region state. Bounded and owned here, never libc malloc. */
#define UI_HEAP_BYTES (CONFIG_MCUI_FW_SLINT_HEAP_KB * 1024u)
static uint8_t s_ui_heap_mem[UI_HEAP_BYTES] __noinit __aligned(64);
static struct sys_heap s_ui_heap;
static bool s_up;
static uint32_t s_alloc_failures;

/* Where a firmware wants to hear about the UI's distress without a console:
 * the i.MX8MP M7 points these at its status block. Weak, so the R5F build
 * needs nothing. */
__weak void fw_display_slint_distress(bool alloc_failed, size_t size)
{
	ARG_UNUSED(alloc_failed);
	ARG_UNUSED(size);
}

void *safety_ui_alloc(size_t alignment, size_t size)
{
	void *p = sys_heap_aligned_alloc(&s_ui_heap, alignment, size);

	if (!p) {
		fw_display_slint_distress(true, size);
	}
	if (!p && s_alloc_failures++ < 4) {
		LOG_ERR("UI heap: %zu bytes (align %zu) refused", size, alignment);
	}
	return p;
}

void safety_ui_free(void *ptr)
{
	sys_heap_free(&s_ui_heap, ptr);
}

void safety_ui_log(const char *msg, size_t len)
{
	fw_display_slint_distress(false, len);
	LOG_ERR("%.*s", (int)MIN(len, 160u), msg);
}

uint64_t safety_ui_now_ms(void)
{
	return (uint64_t)k_uptime_get();
}

/* Shared with rust/src/lib.rs (SafetyUiState): keep the two in step. */
struct safety_ui_state {
	int32_t speed_x10;
	int32_t gear;
	int32_t fuel_ml;
	int32_t tank_ml;
	int32_t safety_frame;
	uint8_t speed_valid;
	uint8_t gear_valid;
	uint8_t fuel_valid;
	uint8_t turn_left;
	uint8_t turn_right;
	uint8_t lights;
	uint8_t ready;
	uint8_t engine_warn;
	uint8_t fuel_low;
	uint8_t fuel_empty;
	uint8_t blink_fast;
	uint8_t blink_slow;
	uint8_t alive;
	uint8_t app_ever_alive;
	/* medical monitor */
	uint8_t scene;
	uint8_t hr_valid;
	uint8_t spo2_valid;
	uint8_t resp_valid;
	uint8_t lead_off;
	uint8_t signal_invalid;
	uint8_t hr_limit;
	uint8_t spo2_low;
	int32_t hr;
	int32_t spo2;
	int32_t resp;
};

int safety_ui_init(uint32_t width, uint32_t height);
int safety_ui_set(const struct safety_ui_state *s);
int safety_ui_render(uint32_t *buf, uint32_t stride_px, int full);
int safety_ui_last_dirty(uint32_t *out, uint32_t max);
void safety_ui_set_reused_buffer(int on);
void safety_ui_set_flat_background(int on);
void safety_ui_set_app_draws_fuel(int on);
int safety_ui_render_background(uint32_t *buf, uint32_t stride_px);

int fw_display_slint_init(uint32_t w, uint32_t h)
{
	int rc;
	uint32_t t0 = k_cycle_get_32();

	sys_heap_init(&s_ui_heap, s_ui_heap_mem, sizeof(s_ui_heap_mem));
	rc = safety_ui_init(w, h);
	if (rc != 0) {
		LOG_ERR("Slint safety layer: init failed (%d)", rc);
		return -EIO;
	}
	s_up = true;
	LOG_INF("Slint safety layer %ux%u up in %u us, heap %u KiB", w, h,
		k_cyc_to_us_floor32(k_cycle_get_32() - t0), UI_HEAP_BYTES / 1024u);
	return 0;
}

int fw_display_slint_render(struct plat *p, uint32_t *buf, uint32_t stride_px, bool full,
			    bool alive)
{
	const struct cluster_snapshot *s = &p->snap;
	const struct cluster_sensor_value *sp = &s->sensors[CLUSTER_SENSOR_SPEED_KMH_X10];
	const struct cluster_sensor_value *g = &s->sensors[CLUSTER_SENSOR_GEAR];
	const struct cluster_sensor_value *f = &s->sensors[CLUSTER_SENSOR_FUEL_ML];
	const struct cluster_sensor_value *tank = &s->sensors[CLUSTER_SENSOR_FUEL_TANK_ML];
	const struct cluster_sensor_value *ind = &s->sensors[CLUSTER_SENSOR_INDICATOR];
	bool ind_ok = (ind->flags & CLUSTER_SENSOR_VALID) != 0;

	/*
	 * "A full UI has run this boot": what tells the layer, once the
	 * application is gone, to say FULL UI RESTARTING over the dial tracks
	 * rather than draw the power-on meter frame. The C renderer set it
	 * (plat_render_safety_argb) and went with it in 1f57fee; since then
	 * nothing did, and an M7 left alone always drew the power-on frame.
	 */
	if (alive) {
		p->app_ever_alive = true;
	}
	struct safety_ui_state st = {
		.speed_x10 = sp->value,
		.gear = g->value,
		.fuel_ml = f->value,
		.tank_ml = (tank->flags & CLUSTER_SENSOR_VALID) && tank->value > 0 ? tank->value
										   : PLAT_TANK_ML,
		.safety_frame = (int32_t)p->safety_frame,
		.speed_valid = (sp->flags & CLUSTER_SENSOR_VALID) != 0,
		.gear_valid = (g->flags & CLUSTER_SENSOR_VALID) != 0,
		.fuel_valid = (f->flags & CLUSTER_SENSOR_VALID) != 0,
		.turn_left = ind_ok && (ind->value & 1),
		.turn_right = ind_ok && (ind->value & 2),
		.lights = p->engine_running,
		.ready = p->engine_running,
		.engine_warn = (s->warnings & CLUSTER_WARN_ENGINE) != 0,
		.fuel_low = (s->warnings & CLUSTER_WARN_FUEL_LOW) != 0,
		.fuel_empty = (s->warnings & CLUSTER_WARN_FUEL_EMPTY) != 0,
		.blink_fast = p->indicator_phase,
		.blink_slow = ((p->now_ms / 500) & 1) != 0,
		.alive = alive,
		.app_ever_alive = p->app_ever_alive,
		.scene = plat_scene(p) == PLAT_SCENE_MEDICAL ? 1 : 0,
		.hr = s->sensors[CLUSTER_SENSOR_HEART_RATE_BPM].value,
		.hr_valid = (s->sensors[CLUSTER_SENSOR_HEART_RATE_BPM].flags & CLUSTER_SENSOR_VALID) != 0,
		.spo2 = s->sensors[CLUSTER_SENSOR_SPO2_PCT].value,
		.spo2_valid = (s->sensors[CLUSTER_SENSOR_SPO2_PCT].flags & CLUSTER_SENSOR_VALID) != 0,
		.resp = s->sensors[CLUSTER_SENSOR_RESP_RATE].value,
		.resp_valid = (s->sensors[CLUSTER_SENSOR_RESP_RATE].flags & CLUSTER_SENSOR_VALID) != 0,
		.lead_off = (s->warnings & CLUSTER_WARN_LEAD_OFF) != 0,
		.signal_invalid = (s->warnings & CLUSTER_WARN_SIGNAL_INVALID) != 0,
		.hr_limit = (s->warnings & CLUSTER_WARN_HR_LIMIT) != 0,
		.spo2_low = (s->warnings & CLUSTER_WARN_SPO2_LOW) != 0,
	};

	if (!s_up) {
		return -ENODEV;
	}
	(void)safety_ui_set(&st);
	return safety_ui_render(buf, stride_px, full ? 1 : 0);
}

/*
 * The rectangles the last render drew into, as x, y, w, h in window
 * coordinates. A caller that composites the layer over something else needs
 * them to know what has changed; one that does not can ignore them, which is
 * what the R5F firmware does -- there the DSS blends the plane in hardware.
 *
 * Returns the number written, 0 when nothing was drawn, or -ENODEV before
 * init. More rectangles than `max` come back as one that covers them all, so
 * the answer is always a superset of what changed, never less.
 */
int fw_display_slint_dirty(uint32_t *rects, uint32_t max)
{
	if (!s_up) {
		return -ENODEV;
	}
	return safety_ui_last_dirty(rects, max);
}

/*
 * Tell the renderer whether the caller keeps one buffer between frames or
 * swaps two. It decides how far back Slint's dirty-region history has to
 * reach: a caller with one buffer that claims two repaints more than it needs,
 * and one with two buffers that claims one leaves stale pixels behind.
 */
void fw_display_slint_flat_background(bool on)
{
	safety_ui_set_flat_background(on ? 1 : 0);
}

void fw_display_slint_app_draws_fuel(bool on)
{
	safety_ui_set_app_draws_fuel(on ? 1 : 0);
}

void fw_display_slint_reused_buffer(bool on)
{
	safety_ui_set_reused_buffer(on ? 1 : 0);
}

/*
 * The background picture alone (ui/safety.slint's `background-only`), opaque,
 * into the whole of `buf`. Leaves the layer's own state as it was; the next
 * fw_display_slint_render() has to be a full one.
 */
int fw_display_slint_render_background(uint32_t *buf, uint32_t stride_px)
{
	if (!s_up) {
		return -ENODEV;
	}
	return safety_ui_render_background(buf, stride_px);
}

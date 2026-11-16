/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform Firmware -- Cortex-M7, Toradex Verdin iMX8M Plus.
 *
 * The MCU half of the platform, ported from the AM62P R5F firmware
 * (platform/fw). It runs the same portable safety model (lib/platform_core)
 * and draws the same Slint safety layer (platform/fw/ui/safety.slint) with
 * Slint's software renderer, then composites that layer over the rich UI's
 * frame itself, because this SoC has no second display plane and no PXP
 * (src/compose.c explains).
 *
 * The M7 is started from Linux by remoteproc. It has no serial console on
 * this carrier, so everything it reports goes into DDR, in the non-cacheable
 * window described by src/m7_mem.h: a status block Linux polls with mmio_rd
 * and a console ring that also appears as the remoteproc trace file.
 *
 * Until the A53 side is ready the rich UI is stood in for: the built-in drive
 * cycle moves the model and src/compose.c paints a gradient where the A53's
 * frame will go. The composite lands in one of two scan-out buffers, and --
 * once Linux has let go of the panel and set M7_CONTROL->takeover --
 * src/lcdif_m7.c points the LCDIF at that buffer at a frame boundary. From
 * there on nothing reaches the panel that the M7 did not write, which is the
 * whole point of the split. docs/integration.md describes what replaces the
 * stand-in, and docs/step4-panel-takeover.md how the panel changed hands.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <mcui/platform_core.h>
#include "fw.h"
#include "m7_mem.h"
#include "m7_mpu.h"
#include "compose.h"
#include "display_m7.h"
#include "frame_stats.h"
#include "lcdif_m7.h"
#include "app_frame.h"
#include "frame_policy.h"
#include "mcui_build_id.h"
#include <cluster/boot_timeline.h>
#if defined(CONFIG_MCUI_M7_TOUCH)
#include "touch_m7.h"
#endif
#if defined(CONFIG_MCUI_M7_A53_RESTART)
#include "a53_power_m7.h"
#endif

#include <zephyr/fatal.h>
#include <cmsis_core.h>

/*
 * The page the A53 publishes frames into. The M7 never initialises it: that
 * is the producer's job, and zeroing it here would break an A53 that is
 * already running when the M7 is reloaded through remoteproc. Whatever is
 * there at boot is judged on its magic, its version and its heartbeat.
 */
static volatile struct cluster_frame_ring *const app_ring =
	(volatile struct cluster_frame_ring *)(uintptr_t)M7_RING_ADDR;

static struct app_frame_state ring_state;

/*
 * The page that goes the other way: the vehicle state and the background
 * picture, which this firmware publishes and the A53 only reads
 * (include/cluster/frame_ring.h, "the M7's page"). Unlike the ring, the M7 owns
 * it and initialises it at boot.
 */
static volatile struct cluster_m7_page *const m7_page =
	(volatile struct cluster_m7_page *)(uintptr_t)M7_PAGE_ADDR;

BUILD_ASSERT(M7_PAGE_ADDR == M7_RING_ADDR + CLUSTER_M7_PAGE_OFFSET,
	     "m7_mem.h and frame_ring.h disagree about where the M7's page is");
BUILD_ASSERT(M7_PAGE_ADDR + sizeof(struct cluster_m7_page) <= M7_UNCACHED_BASE + M7_UNCACHED_SIZE,
	     "the M7's page must be inside the non-cacheable window");

LOG_MODULE_REGISTER(mcui_m7, CONFIG_MCUI_FW_LOG_LEVEL);

#define TICK_MS CONFIG_MCUI_M7_TICK_MS
#define RENDER_PERIOD_MS (1000 / CONFIG_MCUI_M7_RENDER_HZ)
/* While a handed-over start waits for frame 1: how stale the layer may get. */
#define LAYER_REFRESH_MS 5u

static struct plat plat;

/*
 * The cold-start timeline (include/cluster/boot_timeline.h): this core's
 * stages, on the SoC's system counter so they line up with the A53's.
 * SYSCNT_RD's CNTCV is read high, low, high until the high word holds still.
 */
#define SYSCNT_RD_BASE 0x306a0000u
#define SYSCNT_CNTCV_LO 0x08u
#define SYSCNT_CNTCV_HI 0x0cu

static volatile struct cluster_boot_timeline *const boot_tl =
	(volatile struct cluster_boot_timeline *)(uintptr_t)CLUSTER_BOOT_TIMELINE_ADDR;
BUILD_ASSERT(CLUSTER_BOOT_TIMELINE_ADDR >= M7_A53_FAULT_ADDR + M7_A53_FAULT_SIZE &&
		     CLUSTER_BOOT_TIMELINE_ADDR + sizeof(struct cluster_boot_timeline) <=
			     M7_UNCACHED_BASE + M7_UNCACHED_SIZE,
	     "the timeline page must be in the non-cacheable window, after the fault page");

static uint64_t sysctr_now(void)
{
	volatile const uint32_t *const r = (volatile const uint32_t *)(uintptr_t)SYSCNT_RD_BASE;
	uint32_t hi, lo;

	do {
		hi = r[SYSCNT_CNTCV_HI / 4u];
		lo = r[SYSCNT_CNTCV_LO / 4u];
	} while (r[SYSCNT_CNTCV_HI / 4u] != hi);
	return ((uint64_t)hi << 32) | lo;
}

#if defined(CONFIG_MCUI_M7_A53_RESTART)
uint64_t m7_sysctr_now(void)
{
	return sysctr_now();
}
#endif

/* The first time only: a later pass through the same stage changes nothing. */
static void boot_tl_mark(enum cluster_tl_m7 stage)
{
	if (boot_tl->m7[stage] == 0u) {
		boot_tl->m7[stage] = sysctr_now();
	}
}

/* fw.h expects the firmware to own the model; the M7 build has one thread. */
struct plat *fw_plat(void)
{
	return &plat;
}

struct plat *fw_plat_get(void)
{
	return &plat;
}

void plat_on_a53_lost(struct plat *p)
{
	ARG_UNUSED(p);
	LOG_ERR("A53 heartbeat lost: the safety layer takes the whole screen");
}

/*
 * The demo drive cycle, the same idea as platform/fw/src/inputs.c but with no
 * GPIO behind it: accelerate, cruise, brake, stop, refuel, and blink an
 * indicator, so a single dump of the framebuffer shows a plausible cluster and
 * consecutive dumps show it moving.
 */
static void demo_inputs(struct plat_inputs *in, uint64_t now_ms)
{
	const uint32_t t = (uint32_t)(now_ms / 1000u) % 40u;

	memset(in, 0, sizeof(*in));
	in->ignition = true;
	in->pedal_auto = true;
	if (t < 12u) {
		in->accel_pct = 60;
	} else if (t < 24u) {
		in->accel_pct = 8;
	} else if (t < 32u) {
		in->accel_pct = -70;
	} else {
		in->accel_pct = 0;
		in->nozzle_inserted = true;
	}
	in->indicator_left = (t % 20u) < 5u;
	in->indicator_right = (t % 20u) >= 10u && (t % 20u) < 15u;
	/* the medical scene needs a connected simulator to show vitals */
	in->simulator_connected = true;
	in->lead_attached = 0x07;
	in->sim_heart_rate = 72;
	in->sim_spo2 = 98;
}

static void status_init(void)
{
	volatile struct m7_status *s = M7_STATUS;
	/* Written before the kernel had a console; the memset below would
	 * throw away the only account of how the image got this far.
	 */
	const uint32_t marks = s->boot_mark;

	memset((void *)s, 0, sizeof(*s));
	s->boot_mark = marks | M7_BOOT_MAIN;
	s->version = M7_STATUS_VERSION;
	s->fb_safety = M7_FB_SAFETY_ADDR;
	s->fb_app = M7_FB_APP_ADDR;
	s->fb_scanout0 = M7_FB_SCANOUT0_ADDR;
	s->fb_scanout1 = M7_FB_SCANOUT1_ADDR;
	s->fb_w = M7_FB_W;
	s->fb_h = M7_FB_H;
	s->build_id = MCUI_M7_BUILD_ID;
	/* last, so a reader that sees the magic sees a complete block */
	s->magic = M7_STATUS_MAGIC;

	M7_CONTROL->app_alive = 0u;
	M7_CONTROL->scene = 0u;
	M7_CONTROL->demo = 1u;
	M7_CONTROL->compose_mode = 0u;
	M7_CONTROL->freeze = 0u;
	/*
	 * The renderer is now told the truth about the overlay buffer
	 * (display_m7.c), so a dirty-region redraw is correct as well as
	 * cheaper: 0 is the default and 1 is the measurement.
	 */
	M7_CONTROL->full_redraw = 0u;
	M7_CONTROL->inplace = 1u;
	M7_CONTROL->diag_flush = 1u;
	M7_CONTROL->backlight = 1u;
	/* Off by default: while Linux's DRM still owns the LCDIF the M7 must
	 * not write one of its registers, and must not even read them -- the
	 * MEDIAMIX domain can be powered down, and a read of a block that is
	 * off is a bus fault, not a zero. Linux sets this knob once it has let
	 * go. CONFIG_MCUI_M7_TAKEOVER_AT_BOOT is route 3 of
	 * docs/integration.md: the M7 owns the panel from its first frame,
	 * with no Linux step at all.
	 */
	M7_CONTROL->takeover = IS_ENABLED(CONFIG_MCUI_M7_TAKEOVER_AT_BOOT) ? 1u : 0u;
	M7_CONTROL->standin = 1u;
	M7_CONTROL->magic = M7_CTRL_MAGIC;

	s->ring_addr = M7_RING_ADDR;
	s->page_addr = M7_PAGE_ADDR;
	/*
	 * Empty until the model has run once and the background has been
	 * rendered: an A53 that attaches before then sees a page with no
	 * vehicle state (gen 0) and a background that is not READY, and
	 * waits, rather than reading whatever the last boot left here.
	 */
	cluster_m7_page_init(m7_page);
}

/*
 * The vehicle state, for the A53 to draw its own gauges from (frame_ring.h).
 *
 * Exactly the values the safety layer draws, taken from the same snapshot
 * display_slint.c reads, so the needle the A53 draws and the digits the M7
 * draws over it are one measurement. Called once per new snapshot
 * (PLAT_SNAPSHOT_PERIOD_MS, 20 Hz): publishing between snapshots would only
 * bump the sequence number over identical values.
 *
 * Where real data enters later: plat_set_inputs() (or a model fed from a
 * vehicle bus in place of demo_inputs()) is the one hook. This function only
 * forwards what the model concluded, so nothing here changes when the source
 * does -- except `source`, which says which one it was.
 */
static void vehicle_publish(uint64_t now)
{
	const struct cluster_snapshot *s = &plat.snap;
	const struct cluster_sensor_value *sv = s->sensors;
	const struct cluster_sensor_value *ind = &sv[CLUSTER_SENSOR_INDICATOR];
	struct cluster_vehicle_state v;
	static const struct {
		enum cluster_sensor_id id;
		uint32_t bit;
	} valid_map[] = {
		{ CLUSTER_SENSOR_SPEED_KMH_X10, CLUSTER_VEHICLE_VALID_SPEED },
		{ CLUSTER_SENSOR_ENGINE_RPM, CLUSTER_VEHICLE_VALID_RPM },
		{ CLUSTER_SENSOR_GEAR, CLUSTER_VEHICLE_VALID_GEAR },
		{ CLUSTER_SENSOR_FUEL_ML, CLUSTER_VEHICLE_VALID_FUEL },
		{ CLUSTER_SENSOR_FUEL_TANK_ML, CLUSTER_VEHICLE_VALID_TANK },
		{ CLUSTER_SENSOR_ODOMETER_M, CLUSTER_VEHICLE_VALID_ODOMETER },
		{ CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M, CLUSTER_VEHICLE_VALID_TRIP },
		{ CLUSTER_SENSOR_INDICATOR, CLUSTER_VEHICLE_VALID_INDICATOR },
	};

	memset(&v, 0, sizeof(v));
	v.time_ms = (uint32_t)now;
	v.speed_kmh_x10 = sv[CLUSTER_SENSOR_SPEED_KMH_X10].value;
	v.engine_rpm = sv[CLUSTER_SENSOR_ENGINE_RPM].value;
	v.gear = sv[CLUSTER_SENSOR_GEAR].value;
	v.fuel_ml = sv[CLUSTER_SENSOR_FUEL_ML].value;
	v.fuel_tank_ml = sv[CLUSTER_SENSOR_FUEL_TANK_ML].value;
	v.odometer_m = sv[CLUSTER_SENSOR_ODOMETER_M].value;
	v.trip_m = sv[CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M].value;
	for (unsigned int i = 0; i < ARRAY_SIZE(valid_map); i++) {
		if ((sv[valid_map[i].id].flags & CLUSTER_SENSOR_VALID) != 0u) {
			v.valid |= valid_map[i].bit;
		}
	}
	if ((ind->flags & CLUSTER_SENSOR_VALID) != 0u) {
		v.lamps |= (ind->value & 1) ? CLUSTER_VEHICLE_LAMP_TURN_LEFT : 0u;
		v.lamps |= (ind->value & 2) ? CLUSTER_VEHICLE_LAMP_TURN_RIGHT : 0u;
	}
	/* The same three facts display_slint.c gives the safety layer: the
	 * flasher's phase, and the low beam and READY both meaning "the
	 * engine runs" in this model. */
	v.lamps |= plat.indicator_phase ? CLUSTER_VEHICLE_LAMP_BLINK_ON : 0u;
	v.lamps |= plat.engine_running ? (CLUSTER_VEHICLE_LAMP_LOW_BEAM |
					  CLUSTER_VEHICLE_ENGINE_RUNNING)
				       : 0u;
	v.lamps |= plat.in.ignition ? CLUSTER_VEHICLE_IGNITION : 0u;
	v.warnings = s->warnings;
	v.source = M7_CONTROL->demo != 0u ? CLUSTER_VEHICLE_SOURCE_DEMO
					  : CLUSTER_VEHICLE_SOURCE_INPUTS;

	cluster_vehicle_publish(m7_page, &v);
	M7_STATUS->vehicle_gen = m7_page->vehicle.gen;
}

/*
 * Where is main? A kernel timer samples the interrupted thread's PC from its
 * exception frame (PSP; the basic frame's sixth word) every 100 ms. When the
 * heartbeat stops and the timer still ticks, the PC says where main is stuck;
 * when the timer stops too, the whole core is.
 */
static void pc_sample(struct k_timer *t)
{
	const uint32_t *psp = (const uint32_t *)__get_PSP();

	ARG_UNUSED(t);
	M7_STATUS->sample_ticks++;
	M7_STATUS->sample_pc = psp != NULL ? psp[6] : 0u;
}
K_TIMER_DEFINE(pc_sample_timer, pc_sample, NULL);

/* The Slint layer's distress, into the status block: a panic leaves the core
 * looping in the handler with nothing else to say (display_slint.c). */
void fw_display_slint_distress(bool alloc_failed, size_t size)
{
	if (alloc_failed) {
		M7_STATUS->ui_alloc_fail++;
		M7_STATUS->ui_alloc_size = (uint32_t)size;
	} else {
		M7_STATUS->ui_errors++;
	}
}

/*
 * The background picture, rendered once, for the A53 to draw under its UI.
 *
 * The A53 copies it into a texture at its start and draws it as the first
 * thing in every frame; the M7 blends its safety layer over the result, as it
 * always has. Rendering it here and never again is the point: per frame, a
 * full-screen background costs the A53's GPU ~22 ms and this core's compositor
 * 38 ms, while a once-at-boot render costs this core tens of milliseconds
 * once.
 *
 * The buffer is cacheable on this side, so the picture is cleaned to DDR
 * before it is described: the A53 reads it through a non-cacheable mapping,
 * and the rule (frame_ring.h) is that the writer flushes what it wrote before
 * it publishes.
 */
static void background_publish(bool ui_up)
{
	struct cluster_background b;
	uint32_t t0, sum = 0u;
	int drawn;

	memset(&b, 0, sizeof(b));
	if (!ui_up) {
		b.state = CLUSTER_BG_FAILED;
		cluster_background_publish(m7_page, &b);
		M7_STATUS->bg_state = b.state;
		return;
	}
	t0 = k_cycle_get_32();
	drawn = fw_display_slint_render_background(M7_FB_BG, M7_FB_W);
	if (drawn <= 0) {
		LOG_ERR("background: render returned %d", drawn);
		b.state = CLUSTER_BG_FAILED;
		cluster_background_publish(m7_page, &b);
		M7_STATUS->bg_state = b.state;
		return;
	}
	compose_flush(M7_FB_BG, M7_FB_BYTES);
	b.render_us = k_cyc_to_us_floor32(k_cycle_get_32() - t0);
	for (uint32_t i = 0; i < M7_FB_PIXELS; i++) {
		sum += M7_FB_BG[i];
	}
	b.gen = 1u;
	b.pa_lo = M7_FB_BG_ADDR;
	b.pa_hi = 0u;
	b.width = M7_FB_W;
	b.height = M7_FB_H;
	b.stride_bytes = (uint32_t)M7_FB_W * 4u;
	b.format = 0x7u; /* XRGB8888, struct cluster_frame's code */
	b.bytes = M7_FB_BYTES;
	b.checksum = sum;
	b.state = CLUSTER_BG_READY;
	cluster_background_publish(m7_page, &b);
	M7_STATUS->bg_addr = M7_FB_BG_ADDR;
	M7_STATUS->bg_render_us = b.render_us;
	M7_STATUS->bg_checksum = sum;
	M7_STATUS->bg_state = b.state;
	LOG_INF("background: %ux%u at %#x rendered in %u us, checksum %#010x", M7_FB_W,
		M7_FB_H, M7_FB_BG_ADDR, b.render_us, sum);
}

/*
 * Hand one composited frame to the panel.
 *
 * Everything here is conditional on M7_CONTROL->takeover, because until Linux
 * has released the chain the LCDIF's registers belong to its DRM driver -- and
 * reading a block whose power domain is off is a bus fault on the M7, not a
 * zero, so even the read is gated.
 *
 * The M7 adopts what it finds and programs nothing else: if the geometry the
 * LCDIF is scanning is not the one this firmware composites for, the frame is
 * reported and dropped rather than shown stretched or torn. `prev_fb` is
 * latched the first time through, so the address Linux was scanning is on
 * record and a restore can put it back.
 *
 * Returns true when the hardware latched the new address, which is the only
 * case in which the caller may start writing the other buffer.
 */
/*
 * Publish what the ring looks like from here, every render tick.
 *
 * This is the field a reader in Linux actually needs, because the three ways
 * this can go wrong produce the same picture on the panel -- a safety layer
 * over a stand-in -- and only the verdict tells them apart: no A53 has ever
 * attached, an A53 attached and then stopped beating, or an A53 is beating
 * and publishing frames the M7 refuses to read.
 */
static void ring_report(const struct app_frame_pick *pick, bool have_frame, bool in_place)
{
	uint32_t flags = 0u;

	if (pick->attached) {
		flags |= M7_RING_ATTACHED;
	}
	if (pick->a53_alive) {
		flags |= M7_RING_ALIVE;
	}
	if (have_frame) {
		flags |= M7_RING_FRAME;
	}
	if (in_place) {
		flags |= M7_RING_INPLACE;
	}
	M7_STATUS->ring_flags = flags;
	M7_STATUS->ring_verdict = (uint32_t)pick->verdict;
	M7_STATUS->ring_beats = pick->attached ? app_ring->a53_alive : 0u;
	M7_STATUS->ring_produced = pick->attached ? app_ring->produced : 0u;
	M7_STATUS->ring_taken = ring_state.taken;
	M7_STATUS->ring_rejected = ring_state.rejected;
	if (have_frame) {
		M7_STATUS->ring_seq = pick->seq;
		M7_STATUS->ring_pa = pick->pa;
	}
}

/*
 * Feed the ring's heartbeat into lib/platform_core's A53 monitor, which is
 * the same monitor the AM62P R5F drives from the mailbox. Doing it this way
 * rather than acting on the ring's own timeout means both ports lose the A53
 * through one piece of code, on one timeout, and call the same
 * plat_on_a53_lost() -- the ring's timeout then only decides what to put on
 * the panel, which is a display question, not a safety one.
 */
static void ring_feed_monitor(const struct app_frame_pick *pick, uint64_t now_ms)
{
	static uint32_t fed_beat;
	struct cluster_heartbeat hb;

	if (!pick->a53_alive) {
		return;
	}
	if (app_ring->a53_alive == fed_beat) {
		return; /* no new beat since last tick */
	}
	fed_beat = app_ring->a53_alive;

	hb.counter = fed_beat;
	hb.supervisor_state = 0u;
	hb.uptime_ms = now_ms;
	plat_heartbeat(&plat, &hb, now_ms);
}

/* One line whenever the answer changes, so the console ring carries the
 * transitions rather than 10 repetitions a second of the steady state.
 */
static void ring_log_changes(const struct app_frame_pick *pick)
{
	static enum app_frame_verdict was = APP_FRAME_OK;
	static bool first = true;

	if (!first && pick->verdict == was) {
		return;
	}
	first = false;
	was = pick->verdict;
	if (pick->verdict == APP_FRAME_OK) {
		LOG_INF("frame ring: taking frames from the A53 (seq %u at %#x, app_alive %u)",
			pick->seq, pick->pa, (unsigned int)pick->app_alive);
	} else {
		LOG_WRN("frame ring: %s -- the safety layer owns the screen",
			app_frame_verdict_str(pick->verdict));
	}
}

/*
 * Give the panel back to whoever had it. The address is the one latched when
 * the M7 first adopted the chain, which is why it is recorded at all.
 *
 * This runs on the falling edge of the takeover knob, so "stop driving the
 * panel" also means "put it back", rather than leaving the LCDIF pointed at a
 * buffer nobody updates any more. It is not the only restore: while a Linux
 * DRM client is page-flipping it reclaims the register within a frame by
 * itself.
 */
static void panel_release(void)
{
	const uint32_t prev = M7_STATUS->lcdif_prev_fb;
	uint32_t wait_us = 0u;

	if ((M7_STATUS->lcdif_flags & M7_LCDIF_OWNED) == 0u || prev == 0u) {
		return;
	}
	M7_STATUS->lcdif_err = lcdif_m7_set_fb(prev, &wait_us);
	M7_STATUS->lcdif_wait_us = wait_us;
	M7_STATUS->lcdif_flags &= ~M7_LCDIF_OWNED;
	LOG_INF("panel: handed back, scanning %#x again", prev);
}

static bool panel_show(uint32_t phys)
{
	static uint32_t was_driving;
	static bool stalled;
	struct lcdif_m7_state s;
	uint32_t flags, wait_us = 0u;
	int rc;

	if (M7_CONTROL->takeover == 0u) {
		if (was_driving != 0u) {
			panel_release();
			was_driving = 0u;
		}
		return false;
	}
	was_driving = 1u;

	lcdif_m7_read(&s);
	flags = (M7_STATUS->lcdif_flags & M7_LCDIF_OWNED) |
		(s.running ? M7_LCDIF_RUNNING : 0u);
	if (s.width == M7_FB_W && s.height == M7_FB_H && s.bytes_pp == 4u &&
	    s.pitch == (uint32_t)M7_FB_W * 4u) {
		flags |= M7_LCDIF_GEOM_OK;
	}
	M7_STATUS->lcdif_w = s.width;
	M7_STATUS->lcdif_h = s.height;
	M7_STATUS->lcdif_pitch = s.pitch;
	M7_STATUS->lcdif_fb = s.fb;

	if (!s.running || (flags & M7_LCDIF_GEOM_OK) == 0u) {
		M7_STATUS->lcdif_flags = flags;
		M7_STATUS->lcdif_err = -ENODEV;
		LOG_WRN_ONCE("LCDIF not usable: running=%u %ux%u pitch %u bpp %u",
			     (unsigned int)s.running, s.width, s.height, s.pitch,
			     s.bytes_pp);
		return false;
	}

	if ((flags & M7_LCDIF_OWNED) == 0u) {
		M7_STATUS->lcdif_prev_fb = s.fb;
		LOG_INF("panel: adopting a live LCDIF, %ux%u pitch %u, scanning %#x",
			s.width, s.height, s.pitch, s.fb);
	}

	rc = lcdif_m7_set_fb(phys, &wait_us);
	M7_STATUS->lcdif_err = rc;
	M7_STATUS->lcdif_wait_us = wait_us;
	if (wait_us > M7_STATUS->latch_max_us) {
		M7_STATUS->latch_max_us = wait_us;
	}
	if (rc != 0) {
		M7_STATUS->latch_timeouts++;
		/* The address pair is written but nothing latched it: the
		 * LCDIF is not vblanking. Say so and keep the buffer we have.
		 *
		 * Logged on the way into the failure only. Zephyr has no
		 * LOG_ERR_ONCE, and at this severity a message every frame
		 * would push the reason for the failure out of the 16 KiB
		 * console ring before anyone read it. The live value is in
		 * the status block either way.
		 */
		M7_STATUS->lcdif_flags = flags;
		if (!stalled) {
			stalled = true;
			LOG_ERR("panel: no vblank in %u us; the LCDIF is not scanning",
				wait_us);
		}
		return false;
	}
	if (stalled) {
		stalled = false;
		LOG_WRN("panel: vblank is back after %u us", wait_us);
	}

	if (M7_CONTROL->backlight != 0u) {
		/* A previous owner's shutdown turns PWM3 off and leaves the
		 * rest of the chain running: a live picture behind a dark
		 * backlight. This is a no-op while Linux still drives it.
		 *
		 * After the latch, so that what the panel shows when it
		 * lights is the frame this call put there: on a cold start
		 * that is the first composite, and nothing before it is ever
		 * seen.
		 */
		lcdif_m7_backlight_ensure_on();
		boot_tl_mark(CLUSTER_TL_M7_BACKLIGHT);
#if defined(CONFIG_MCUI_M7_TOUCH)
		/* The A53 image is done with I2C2 by now (boards/touch.overlay). */
		(void)touch_m7_start();
#endif
	}
	M7_STATUS->pwm_cr = lcdif_m7_backlight_cr();

	/* Read the address back out of the hardware rather than trusting the
	 * write: this word is the evidence that the panel is ours.
	 */
	lcdif_m7_read(&s);
	M7_STATUS->lcdif_fb = s.fb;
	M7_STATUS->lcdif_flips++;
	M7_STATUS->lcdif_flags = flags | M7_LCDIF_OWNED;
	return true;
}

#if defined(CONFIG_MCUI_M7_TOUCH)
/*
 * The touch for the Supervisor (supervisor/core/link_ring.c), which on the
 * AM62P gets it from the R5F as CLUSTER_IPC_TOUCH: each press and release
 * goes into the status block, position and state first and the sequence
 * number last, so a reader that sees the number move reads that edge.
 */
static void touch_publish(void)
{
	static bool last;
	volatile struct m7_status *s = M7_STATUS;
	const bool down = touch_m7_pressed();
	int32_t x, y;

	if (down == last) {
		return;
	}
	last = down;
	touch_m7_pos(&x, &y);
	s->touch_x = x;
	s->touch_y = y;
	s->touch_down = down ? 1u : 0u;
	barrier_dmem_fence_full();
	s->touch_seq++;
}
#endif

/*
 * The older path through the M7's own scan-out buffers, kept for two jobs:
 * there is no usable A53 frame to blend into, or M7_CONTROL->inplace is off
 * so that the two can be measured against each other on one image. It pays
 * for the whole screen -- a copy, or a search of the layer's whole window --
 * which is exactly what the in-place path exists to avoid.
 */
static const uint32_t *fallback_base(const struct app_frame_pick *pick, bool have_frame,
				     uint32_t frames)
{
	if (have_frame) {
		const uint32_t *base = (const uint32_t *)(uintptr_t)pick->pa;

		/* The A53 wrote it through its own caches; neither side may
		 * rely on the other's cache state (frame_ring.h).
		 */
		compose_invalidate(base, M7_FB_BYTES);
		return base;
	}
	/*
	 * Nothing usable from the A53. What goes under the safety layer is
	 * then the M7's own choice, and `standin` picks it: the moving
	 * gradient for the stand-alone demo, or black for a real system, where
	 * a frozen picture around a live safety window would look like a
	 * running application.
	 */
	if (M7_CONTROL->standin != 0u) {
		compose_fill_gradient(M7_FB_APP, M7_FB_W, M7_FB_H, M7_FB_W, frames);
	} else {
		compose_fill_solid(M7_FB_APP, M7_FB_W, M7_FB_H, M7_FB_W, 0xFF000000u);
	}
	if (M7_CONTROL->diag_flush != 0u) {
		compose_flush(M7_FB_APP, M7_FB_BYTES);
	}
	return M7_FB_APP;
}

static uint32_t compose_fallback(uint32_t *out, const uint32_t *base, bool have_frame)
{
	uint32_t mode = M7_CONTROL->compose_mode;
	uint32_t px;

	/*
	 * compose_mode 2 blends into a scan-out buffer that already holds the
	 * frame. That was true when the M7 painted the stand-in straight into
	 * it; it is not true of a frame the A53 published, which lives in the
	 * A53's own buffer. So with a real frame, mode 2 falls back to a full
	 * composite rather than blending over a two-frames-stale picture.
	 */
	if (have_frame && mode == 2u) {
		mode = 0u;
	}
	if (mode == 1u) {
		memcpy(out, base, M7_FB_BYTES);
	}
	if (mode == 0u) {
		px = compose_frame(out, base, display_m7_layer(), M7_FB_W, M7_FB_H, M7_FB_W);
	} else {
		/* Only the safety layer's own rectangle: the rest of the
		 * overlay is transparent by construction.
		 */
		const size_t at = display_m7_offset();
		uint32_t x, y, w, h;

		display_m7_extent(&x, &y, &w, &h);
		px = compose_in_place(out + at, display_m7_layer() + at, w, h, M7_FB_W);
	}
	/* This one is not optional: the display reads it. */
	compose_flush(out, M7_FB_BYTES);
	return px;
}


/* --------------------------------------------------- when it goes wrong */

/*
 * Write the fault into DDR before trying to say anything about it.
 *
 * On 2026-09-22 a 1280x800 image rendered one frame, flipped once and stopped:
 * no fault in the console ring, no per-tick log, and a status block whose
 * counters simply stopped moving. From outside, a fault whose message never
 * reached the ring and a loop that blocked are the same picture, and the whole
 * evening had already been lost once to a plausible story standing where a
 * measurement belonged.
 *
 * So this touches nothing that can fail: six stores into the non-cacheable
 * status page, no lock, no logging, no stack to speak of, then halt exactly as
 * the default handler would.
 *
 * Note the order Zephyr uses. z_fatal_error() has already logged the reason
 * and dumped the registers by the time it calls this, so the console attempt
 * happened before these stores. That is what makes the pair readable: if the
 * ring has no message but fatal_count is 1, the fault was real and the console
 * was what failed; if fatal_count is still 0, the firmware never took a fault
 * and the loop is where to look. (Calling z_fatal_error() from here would
 * recurse, since that is the function which called this one.)
 *
 * It cannot catch everything. A fault taken with a stack pointer that is
 * itself invalid escalates to lockup, where the core runs no handler at all --
 * and CONFIG_HW_STACK_PROTECTION, which would turn a stack overflow into an
 * ordinary reported fault, cannot be enabled while src/m7_mpu.c owns the two
 * MPU regions Zephyr puts its guard in. That is why `stack_free` is reported
 * every tick as well: the warning has to come before the overflow, because
 * after it there may be nobody left to report.
 */
void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	volatile struct m7_status *s = M7_STATUS;

	s->fatal_reason = reason;
	s->fatal_cfsr = SCB->CFSR;
	s->fatal_hfsr = SCB->HFSR;
	s->fatal_mmfar = SCB->MMFAR;
	s->fatal_bfar = SCB->BFAR;
	if (esf != NULL) {
		s->fatal_pc = esf->basic.pc;
		s->fatal_lr = esf->basic.lr;
		s->fatal_sp = (uint32_t)(uintptr_t)esf;
	}
	/* Last, so a reader that sees a count sees the rest of it too. */
	s->fatal_count++;

	k_fatal_halt(reason);
	CODE_UNREACHABLE;
}

/*
 * How much of main's stack has never been touched.
 *
 * Cheap enough for every tick -- it scans the unused end of the stack for the
 * fill pattern, which stops at the high-water mark -- and it is the only
 * warning this build can give before an overflow, for the reason above.
 * CONFIG_INIT_STACKS puts the pattern there; without it the call fails and
 * this reports 0, which the field documents as "could not be read".
 */
static void report_stack(void)
{
#ifdef CONFIG_INIT_STACKS
	size_t unused = 0;

	if (k_thread_stack_space_get(k_current_get(), &unused) == 0) {
		M7_STATUS->stack_free = (uint32_t)unused;
	}
#else
	/* k_thread_stack_space_get() finds the high-water mark by looking for
	 * the fill pattern, so without CONFIG_INIT_STACKS there is no pattern
	 * and the function is not even linked in. stack_free stays 0, which
	 * the field documents as "could not be read" -- the honest answer,
	 * rather than a number that would look like a measurement.
	 */
#endif
}

/* ------------------------------------------------------------ the frame */

/*
 * The one buffer the M7 is allowed to write, and who it belongs to.
 *
 * With a frame from the A53 this is that frame's own buffer: the safety layer
 * is blended straight into it and the LCDIF is pointed at it. Nothing is
 * copied, which is the whole of the 60 fps story -- a 1280x800 copy is 4 MiB
 * of DDR traffic, and this core does not have 4 MiB of DDR traffic to spare
 * in a 16.5 ms frame.
 *
 * Without one, it is the M7's own back scan-out buffer and the older path
 * applies: the M7 paints what goes underneath as well as the layer over it.
 */
struct frame_target {
	uint32_t *px;      /* the buffer, at its first pixel */
	uint32_t pa;       /* and its physical address, for the LCDIF */
	bool in_place;     /* it is the A53's buffer, not one of ours */
};

/* What each tick is for, and the two sequence numbers it turns on. The rules
 * and the reasons are in frame_policy.h; tests/frame_policy walks them.
 */
static struct frame_policy policy;

/*
 * Count the panel frames this one took.
 *
 * `frame_us` is measured flip to flip, which is the only honest clock here:
 * the flip blocks until the LCDIF latches the address at a vblank, so the
 * interval between two of them is a whole number of panel frames. One frame
 * is what the design asks for; anything more is a frame the work did not fit
 * into, and that is what `missed` counts.
 */
static void frame_accounting(uint32_t at_cycles, uint64_t now_ms)
{
	static uint32_t last_flip;
	static bool have_last;
	static uint32_t flips_in_window;
	static uint64_t window_start;

	if (have_last) {
		const uint32_t dt = k_cyc_to_us_floor32(at_cycles - last_flip);
		const uint32_t frames =
			(dt + M7_PANEL_PERIOD_US / 2u) / M7_PANEL_PERIOD_US;

		M7_STATUS->frame_us = dt;
		/*
		 * Anything beyond a second is not a missed frame, it is a gap:
		 * the panel was not ours, the model was frozen, or the A53
		 * stopped publishing. Counting those as missed frames would
		 * bury the number this counter exists for -- and the cycle
		 * counter is 32 bits at 800 MHz, so it wraps after 5.4 s and
		 * a long enough gap does not even give an honest `dt`.
		 */
		if (frames > 1u && dt < 1000000u) {
			M7_STATUS->missed += frames - 1u;
		}
	}
	last_flip = at_cycles;
	have_last = true;

	flips_in_window++;
	if (window_start == 0u) {
		window_start = now_ms;
	} else if (now_ms - window_start >= 1000u) {
		/* flips per millisecond, scaled to frames per second times 100 */
		M7_STATUS->fps_x100 =
			(uint32_t)(flips_in_window * 100000ull / (now_ms - window_start));
		flips_in_window = 0u;
		window_start = now_ms;
	}
}

int main(void)
{
	struct plat_inputs in;
	uint64_t now = (uint64_t)k_uptime_get();
	int64_t next_render = 0;
	uint32_t frames = 0;
	unsigned int back = 0; /* the scan-out buffer being composited into */
	bool ui_up;

	boot_tl_mark(CLUSTER_TL_M7_MAIN);
	status_init();
	printk("M7 firmware on %s: build %#010x, status %#x, log %#x, fb %#x/%#x, "
	       "scanout %#x/%#x\n",
	       CONFIG_BOARD_TARGET, (unsigned int)MCUI_M7_BUILD_ID, M7_STATUS_ADDR,
	       M7_RAMLOG_ADDR, M7_FB_SAFETY_ADDR, M7_FB_APP_ADDR, M7_FB_SCANOUT0_ADDR,
	       M7_FB_SCANOUT1_ADDR);

	m7_mpu_report();
	plat_init(&plat, now);
	app_frame_state_init(&ring_state);
	/*
	 * An A53 that started this core itself handed over its ring's session
	 * first (m7_mem.h, a53_session). Read once and cleared, so a later
	 * start with no such A53 cannot find it. With it, this is a cold start
	 * whose producer is known to be alive and about to publish: the first
	 * picture on the panel is its frame with this layer on it, so nothing
	 * else is put up while it is on its way, and what would go under the
	 * layer if it never came is black, not the demo's gradient.
	 */
	ring_state.session = M7_CONTROL->a53_session;
	M7_CONTROL->a53_session = 0u;
	const bool handed_over = ring_state.session != 0u;

	if (handed_over) {
		M7_CONTROL->standin = 0u;
	}
	frame_policy_init(&policy);
	/*
	 * Direct mode for a real system (no stand-in picture): the layer is
	 * drawn into the scan-out buffers and flipped as it is when there is
	 * no A53 frame, at the panel's rate (display_m7.c). The stand-in's
	 * moving gradient goes under the layer, so it keeps the composite.
	 * Chosen once: the scan-out buffers belong to one use or the other.
	 */
	const bool direct = M7_CONTROL->standin == 0u;

	ui_up = display_m7_init(direct) == 0;
	boot_tl_mark(CLUSTER_TL_M7_LAYER_READY);
	M7_STATUS->ui_up = ui_up ? 1u : 0u;
	M7_STATUS->boot_mark |= M7_BOOT_UI;
	/* Before the loop: the first frame of the safety layer is rendered
	 * full, which is what the background render asks of the next one.
	 *
	 * Never on a handed-over cold start: the A53 that hands over never
	 * reads the background (it clears flat; nothing in yakogl calls
	 * cluster_background_read), and the background stays CLUSTER_BG_NONE,
	 * "this M7 renders no background". Its 24 ms render first sat between
	 * this core's start and its loop, then (published after the panel's
	 * first picture, with the full render it asks of the next one) in the
	 * 102 ms between the first frame and the second (fb6; fb7 51 ms,
	 * 2026-11-06). */
	bool full_next = false;
	uint64_t layer_ms = 0u; /* when the layer was last rendered while waiting */
	bool layer_ahead = false;     /* direct: the layer drawn for the next A53 frame */
	uint32_t alone_renders = 0u;  /* renders since the M7 was left alone */
	uint32_t last_latch_cyc = 0u; /* the last latched flip, for arrival times */
	uint32_t ahead_done_us = 0u;  /* when the layer drawn ahead was done, after it */
	bool have_last_latch = false;
	uint32_t layer_ahead_us = 0u; /* what that render cost */

	if (!handed_over) {
		background_publish(ui_up);
	}

	/*
	 * Both scan-out buffers get a defined picture before the LCDIF can be
	 * pointed at either. Without this the first flip -- and, in
	 * compose_mode 2, every flip, because that mode writes only the pixels
	 * the safety layer draws -- would scan out whatever the last owner of
	 * this DDR left behind.
	 *
	 * Not on a handed-over cold start: there the first flip is the A53's
	 * frame, composited in place, and the fallback (compose_mode 0)
	 * writes every pixel of the buffer it flips. Three 4 MiB fills were
	 * 105 ms between this core's start and its loop (2026-10-29 timeline).
	 */
	if (!handed_over) {
		compose_fill_gradient(M7_FB_APP, M7_FB_W, M7_FB_H, M7_FB_W, 0);
		compose_flush(M7_FB_APP, M7_FB_BYTES);
		for (unsigned int n = 0; n < 2u; n++) {
			compose_fill_gradient(m7_fb_scanout(n), M7_FB_W, M7_FB_H, M7_FB_W, 0);
			compose_flush(m7_fb_scanout(n), M7_FB_BYTES);
		}
	}
	/* In the integrated system this buffer is the A53's, written through
	 * its caches, and the M7 invalidates instead of flushing. Standing in
	 * for it here, the M7 writes it and the M7 reads it, so the flush is
	 * only for the dump -- see M7_CONTROL->diag_flush.
	 */

#if defined(CONFIG_MCUI_M7_A53_RESTART)
	a53_power_m7_init();
#endif
	M7_STATUS->boot_mark |= M7_BOOT_LOOP;
	boot_tl_mark(CLUSTER_TL_M7_LOOP);
	k_timer_start(&pc_sample_timer, K_MSEC(100), K_MSEC(100));

	for (;;) {
		const bool freeze = M7_CONTROL->freeze != 0u;
		/* The knob is only the stand-alone default; a frame from the
		 * A53 carries its own answer and overrides it below.
		 */
		bool app_alive = M7_CONTROL->app_alive != 0u;
		bool paced_by_panel = false;
		struct app_frame_pick pick;
		struct frame_policy_in pin;
		enum frame_action action;
		uint32_t work0;
		bool have_frame, in_place;

		M7_STATUS->phase = M7_PHASE_MODEL;
		now = (uint64_t)k_uptime_get();
		if (!freeze) {
			if (M7_CONTROL->demo != 0u) {
				demo_inputs(&in, now);
				plat_set_inputs(&plat, &in);
			}
			if (plat_tick(&plat, now) || M7_STATUS->vehicle_gen == 0u) {
				vehicle_publish(now);
			}
		}

		M7_STATUS->phase = M7_PHASE_TICK;
		M7_STATUS->heartbeat++;
		M7_STATUS->uptime_ms = (uint32_t)now;
		M7_STATUS->speed_x10 = (uint32_t)plat.snap.sensors[CLUSTER_SENSOR_SPEED_KMH_X10].value;
		M7_STATUS->gear = (uint32_t)plat.snap.sensors[CLUSTER_SENSOR_GEAR].value;
		M7_STATUS->fuel_ml = (uint32_t)plat.fuel_ml;
#if defined(CONFIG_MCUI_M7_TOUCH)
		touch_publish();
#endif

		/*
		 * What is underneath, decided before anything else -- because
		 * whether a rich UI is painting decides whether the layer
		 * draws transparent or paints its own background, and because
		 * it decides what paces this loop. The A53's own word on it
		 * (in the frame it published) beats the control knob, which
		 * only exists for the stand-alone demo.
		 *
		 * Cheap enough to do every time round: a handful of reads from
		 * a page that is not cached on either side.
		 */
		work0 = k_cycle_get_32();
		app_frame_select(app_ring, (uint32_t)now, &ring_state, &pick);
#if defined(CONFIG_MCUI_M7_A53_RESTART)
		/* Down on purpose (a53_power_m7.c): its frames are not used
		 * from the request on, as after any A53 loss. */
		a53_power_m7_poll(now);
		if (a53_power_m7_a53_down()) {
			pick.verdict = APP_FRAME_GONE;
			pick.a53_alive = false;
			pick.app_alive = false;
		}
#endif
		M7_STATUS->phase = M7_PHASE_SELECT;
		have_frame = pick.verdict == APP_FRAME_OK;
		if (have_frame) {
			alone_renders = 0u;
		}
		if (have_frame) {
			boot_tl_mark(CLUSTER_TL_M7_FIRST_FRAME);
		}
		pin.ui_up = ui_up;
		pin.freeze = freeze;
		pin.have_frame = have_frame;
		pin.seq = pick.seq;
		pin.inplace_knob = M7_CONTROL->inplace != 0u;
		pin.takeover = M7_CONTROL->takeover != 0u;
		/* Direct mode needs no clock of its own: its flip waits for
		 * the panel, as the integrated path's does. */
		pin.render_due = direct || (int64_t)now >= next_render;
		action = frame_policy_next(&pin, &policy);
		/* when an A53 frame to composite was first seen, after the last latch */
		uint32_t arrival_us = 0u;

		if (action == FRAME_INPLACE && have_last_latch) {
			arrival_us = k_cyc_to_us_floor32(k_cycle_get_32() - last_latch_cyc);
		}
		/*
		 * A handed-over cold start shows the producer's frame first:
		 * until the panel has shown anything, a tick without one flips
		 * nothing. Unless the producer died first (its heartbeat
		 * stopped: GONE) or never got a frame out within
		 * MCUI_M7_FIRST_FRAME_WAIT_MS of uptime -- then the safety
		 * layer goes up over black, as it would after any A53 loss.
		 */
		if (handed_over && !have_frame && M7_STATUS->lcdif_flips == 0u &&
		    pick.verdict != APP_FRAME_GONE &&
		    now < (uint64_t)CONFIG_MCUI_M7_FIRST_FRAME_WAIT_MS) {
			action = FRAME_NOTHING;
			/*
			 * The wait is the A53's. Use it: keep the layer drawn,
			 * over a running rich UI, a few milliseconds behind the
			 * model, so that when frame 1 arrives it is blended
			 * without a render first. One render before the wait
			 * was not enough (2026-10-29): by the time the frame
			 * came the model had moved and the render after it was
			 * 30 ms; kept current, each one is small.
			 */
			/*
			 * Not once the A53's Slint has begun frame 1 (its
			 * APP_FRAME1 stamp; the frame then comes within ~45 ms):
			 * the vehicle is at rest, the layer stays as it is, and a
			 * render under way when the frame comes is what the frame
			 * then waits for. (FRAME1_DRAWN, the first board_show(),
			 * was too late once the panel came up sooner: fb5 started
			 * a render 7 ms before it and saw the frame 23 ms late.)
			 * Direct mode's every render costs more than the one-
			 * buffer path's did, and it put the first latch 17 ms
			 * later, a vblank past the first one (2026-11-06: frame
			 * seen 14.9 ms after the panel came on, not 5.1).
			 * One whole render is enough to blend from (frames >= 1):
			 * a second, into the other buffer, is a full render too
			 * (33 ms, fb5) and was what the frame waited for. With
			 * the A53 alive the layer stays in that one buffer
			 * (display_m7_render), which owes nothing.
			 */
			const bool frame1_waits = boot_tl->a53[CLUSTER_TL_A53_APP_FRAME1] != 0u &&
						  frames >= 1u;

			if (!frame1_waits && (layer_ms == 0u || now - layer_ms >= LAYER_REFRESH_MS)) {
				(void)display_m7_render(&plat, true, frames == 0u);
				frames++;
				layer_ms = (uint64_t)k_uptime_get();
				boot_tl_mark(CLUSTER_TL_M7_PRERENDERED);
			}
		}
		in_place = action == FRAME_INPLACE || action == FRAME_REFLIP;
		ring_report(&pick, have_frame, in_place);
		ring_feed_monitor(&pick, now);
		ring_log_changes(&pick);
		cluster_frame_ring_declare_writes(app_ring, in_place);

		/*
		 * Two clocks, because there are two jobs.
		 *
		 * Blending into the A53's frames is paced by the panel: the
		 * flip at the end of this block waits for the LCDIF to latch
		 * at a vblank, so the loop cannot outrun the panel and needs
		 * no timer to stop it. One composite per published frame and
		 * no more -- the safety layer is blended *into* that buffer,
		 * so blending a second time would compound every
		 * half-transparent pixel, and there would be nothing new to
		 * show in any case.
		 *
		 * Everything else -- no A53, or the in-place path switched off
		 * -- draws the whole screen itself and is paced by
		 * CONFIG_MCUI_M7_RENDER_HZ, so that a core whose other job
		 * is a control loop does not spend all of itself repainting a
		 * picture nobody is waiting for.
		 */
		if (action != FRAME_NOTHING) {
			/* A tick that only owes a flip does not draw again. */
			const bool fresh = action != FRAME_REFLIP;
			struct frame_target tgt;
			const uint32_t *base;
			uint32_t t0;
			int drawn;

			tgt.in_place = in_place;
			if (have_frame) {
				app_alive = pick.app_alive;
			}

			if (tgt.in_place) {
				tgt.pa = pick.pa;
				tgt.px = (uint32_t *)(uintptr_t)pick.pa;
				/*
				 * Nothing more is needed to keep the A53 out
				 * of this buffer: it waits until `shown` has
				 * moved past the sequence a slot holds, and
				 * that does not happen until the flip below
				 * puts the next frame on the panel
				 * (frame_ring.h; tests/frame_ring).
				 */
			} else if (direct) {
				/* Set after the render: the buffer it drew. */
				tgt.pa = 0u;
				tgt.px = NULL;
			} else {
				/* Never the buffer the LCDIF is scanning:
				 * `back` is the other one, and only a latched
				 * flip moves it.
				 */
				tgt.pa = m7_fb_scanout_addr(back);
				tgt.px = m7_fb_scanout(back);
			}

			/* The first composite of a handed-over start blends the
			 * layer drawn during the wait when it is current: the
			 * frame has waited for nothing else. */
			/* (or held since the A53 began frame 1: see the wait) */
			const bool layer_current =
				handed_over && have_frame && M7_STATUS->lcdif_flips == 0u &&
				layer_ms != 0u &&
				((uint64_t)k_uptime_get() - layer_ms <= 2u * LAYER_REFRESH_MS ||
				 (boot_tl->a53[CLUSTER_TL_A53_APP_FRAME1] != 0u && frames >= 1u));

			/* Direct mode draws the layer ahead, while it waits for
			 * the A53's next frame (below): the frame then costs only
			 * its composite on its way to the vblank. */
			const bool ahead = direct && tgt.in_place && layer_ahead &&
					   M7_CONTROL->full_redraw == 0u && !full_next;

			if (fresh && layer_current) {
				boot_tl_mark(CLUSTER_TL_M7_FRAME1_RENDERED);
			} else if (fresh && ahead) {
				M7_STATUS->render_us = layer_ahead_us;
			} else if (fresh) {
				M7_STATUS->phase = M7_PHASE_RENDER;
				/* the first two renders of the M7 alone: profiled */
				const bool prof = direct && !have_frame && alone_renders < 2u;

				if (prof) {
					prof_begin();
				}
				t0 = k_cycle_get_32();
				drawn = display_m7_render(
					&plat, app_alive,
					M7_CONTROL->full_redraw != 0u || frames == 0u || full_next);
				full_next = false;
				layer_ahead = false; /* this render is the newest */
				if (prof) {
					prof_end();
				}
				alone_renders = have_frame ? 0u : alone_renders + 1u;

				M7_STATUS->render_us =
					k_cyc_to_us_floor32(k_cycle_get_32() - t0);
				if (have_frame) {
					boot_tl_mark(CLUSTER_TL_M7_FRAME1_RENDERED);
				}
				next_render = (int64_t)now + RENDER_PERIOD_MS;

				if (drawn < 0 && frames == 0u) {
					LOG_ERR("safety layer render failed (%d)", drawn);
				}
				frames++;
				M7_STATUS->safety_frame = plat.safety_frame;
				M7_STATUS->phase = M7_PHASE_COVER;
				M7_STATUS->dirty_rects = display_m7_dirty_rects();
				M7_STATUS->scan_px = compose_cover_px(display_m7_cover());
			}

			M7_STATUS->phase = M7_PHASE_BASE;
			if (direct && !tgt.in_place) {
				/* The newest complete layer, drawn this tick
				 * or (nothing changed, or both buffers were
				 * the panel's) before: flipped as it is. */
				tgt.pa = display_m7_layer_pa();
				tgt.px = (uint32_t *)(uintptr_t)tgt.pa;
			}
			base = (tgt.in_place || !fresh || direct) ? NULL
							: fallback_base(&pick, have_frame, frames);
			M7_STATUS->phase = M7_PHASE_COMPOSE;

			t0 = k_cycle_get_32();
			if (!fresh) {
				/*
				 * Nothing to blend: this tick exists only to
				 * retry a flip that did not latch. compose_us
				 * and compose_px are left alone rather than
				 * zeroed, so a reader still sees what the last
				 * real composite cost.
				 */
			} else if (tgt.in_place) {
				/*
				 * The A53 wrote this buffer through its own
				 * caches and flushed it; the M7 must throw
				 * away whatever its own D-cache holds for
				 * those lines before reading them. Neither
				 * side may rely on the other's cache state --
				 * frame_ring.h states the rule.
				 * compose_covered() does both halves of the
				 * maintenance, run by run, so the 98.9% of
				 * the buffer the layer does not cover is never
				 * touched at all.
				 */
				M7_STATUS->compose_px = compose_covered(
					tgt.px + display_m7_offset(),
					display_m7_layer() + display_m7_offset(),
					display_m7_cover());
				M7_STATUS->inplace++;
				frame_policy_composited(&policy, pick.seq);
				layer_ahead = false;
			} else if (direct) {
				M7_STATUS->compose_px = 0u; /* the layer is the picture */
			} else {
				M7_STATUS->compose_px =
					compose_fallback(tgt.px, base, have_frame);
			}
			if (fresh) {
				M7_STATUS->compose_us =
					k_cyc_to_us_floor32(k_cycle_get_32() - t0);
				boot_tl_mark(CLUSTER_TL_M7_FIRST_COMPOSE);
			}

			/* Composited: the A53 may reuse every slot but this
			 * frame's -- and the one the panel is still scanning
			 * -- from here on.
			 */
			if (have_frame && fresh) {
				cluster_frame_ring_consumed(app_ring, pick.seq);
			}

			M7_STATUS->work_us = k_cyc_to_us_floor32(k_cycle_get_32() - work0);
			report_stack();

			M7_STATUS->phase = M7_PHASE_FLIP;
			const bool latched = panel_show(tgt.pa);

			mode_stats_flip(have_frame, latched, now, M7_STATUS->render_us,
					fresh ? M7_STATUS->compose_us : 0u, arrival_us,
					tgt.in_place && fresh && !ahead && !layer_current,
					tgt.in_place ? ahead_done_us : 0u);
			ahead_done_us = 0u;
			if (latched) {
				last_latch_cyc = k_cycle_get_32();
				have_last_latch = true;
			}
			/* Not drawn into while the panel has, or may latch, it. */
			display_m7_panel(latched ? tgt.pa : M7_STATUS->lcdif_fb,
					 latched ? 0u : tgt.pa);
			if (latched) {
				const uint32_t at = k_cycle_get_32();

				boot_tl_mark(CLUSTER_TL_M7_FIRST_LATCH);
				/* Measurement (fb14): where this core's time goes
				 * from the first latch to the fifth -- the second to
				 * fourth A53 frames were taken 12-23 ms after they
				 * were published (fb12/fb13). */
				if (M7_STATUS->lcdif_flips == 1u) {
					prof_begin();
				} else if (M7_STATUS->lcdif_flips == 5u) {
					prof_end();
				}
				M7_STATUS->phase = M7_PHASE_ACCOUNT;

				paced_by_panel = true;
				frame_accounting(at, now);
				if (tgt.in_place) {
					frame_policy_flipped(&policy);
				} else if (!direct) {
					back ^= 1u;
				}
				/*
				 * Only now is it on the panel, and only now
				 * may the A53 read it back as shown -- that is
				 * what paces its own triple buffering, so
				 * saying it a frame early would let it draw
				 * over what the LCDIF is scanning.
				 */
				if (have_frame) {
					cluster_frame_ring_set_shown(app_ring, pick.seq);
					M7_STATUS->ring_shown = pick.seq;
				}
			}
		}

		/*
		 * Nothing to show this tick, an A53 frame on its way: draw the
		 * layer for it now, into the layer buffer the panel does not
		 * have (layer_pick), so that when it comes only the composite is
		 * between it and the vblank. 2026-11-04 (x22): the A53 publishes
		 * about 12 ms after a vblank, and render (5 ms) plus composite
		 * (2.2 ms) after that missed the next one every frame, 29 fps.
		 * The layer is then up to a frame older than the composite.
		 */
		if (action == FRAME_NOTHING && direct && have_frame && ui_up && !freeze &&
		    !layer_ahead && M7_CONTROL->takeover != 0u) {
			const uint32_t r0 = k_cycle_get_32();
			const uint32_t start_us =
				have_last_latch ? k_cyc_to_us_floor32(r0 - last_latch_cyc) : 0u;
			const int d = display_m7_render(&plat, pick.app_alive, false);

			if (d >= 0) {
				layer_ahead = true;
				layer_ahead_us = k_cyc_to_us_floor32(k_cycle_get_32() - r0);
				ahead_trace(start_us, layer_ahead_us, display_m7_dirty_rects());
				if (have_last_latch) {
					ahead_done_us = k_cyc_to_us_floor32(k_cycle_get_32() -
									    last_latch_cyc);
				}
			}
		}

		/*
		 * The first frame, then one a minute.
		 *
		 * It used to be every 600th frame and nothing else, which at
		 * the fallback's 10 fps is one line a minute and NONE before
		 * that -- so a healthy firmware and one that stopped after its
		 * first frame produce exactly the same empty console for the
		 * first sixty seconds. That cost real time on 2026-09-22: the
		 * absence of per-tick logs was read as a symptom when it was
		 * the design. A line for the first frame costs nothing and
		 * makes the two distinguishable from the console alone.
		 */
		if (frames == 1u || (frames > 0u && (frames % 600u) == 0u)) {
			LOG_INF("t=%u ms frame=%u render=%u us compose=%u us px=%u scan=%u "
				"rects=%u work=%u us frame_us=%u fps=%u.%02u missed=%u "
				"panel=%#x flips=%u",
				(uint32_t)now, frames, M7_STATUS->render_us,
				M7_STATUS->compose_us, M7_STATUS->compose_px,
				M7_STATUS->scan_px, M7_STATUS->dirty_rects,
				M7_STATUS->work_us, M7_STATUS->frame_us,
				M7_STATUS->fps_x100 / 100u, M7_STATUS->fps_x100 % 100u,
				M7_STATUS->missed, M7_STATUS->lcdif_fb,
				M7_STATUS->lcdif_flips);
		}
		/*
		 * A flip has already waited for the panel; sleeping after it
		 * would only push the next frame past a vblank. Everything
		 * else -- frozen, no frame to show, or not driving the panel
		 * -- waits the model's tick.
		 */
		M7_STATUS->phase = M7_PHASE_IDLE;
		if (!paced_by_panel) {
			/* While the M7 drives the panel, a tick with nothing
			 * to show is a tick waiting for the A53's next frame,
			 * and the wait is what would be added to that frame's
			 * latency. Before the takeover there is nothing to
			 * wait for and the model's own tick is the right rest.
			 */
			/* Also 1 ms while a handed-over start waits for the
			 * A53's first frame: that wait is on the way to the
			 * panel's first picture, and a 10 ms tick added up to
			 * 10 ms to it (8 ms on 2026-10-29). */
			k_sleep((M7_STATUS->lcdif_flags & M7_LCDIF_OWNED) != 0u ||
					(handed_over && M7_STATUS->lcdif_flips == 0u)
				? K_USEC(100)
				: K_MSEC(TICK_MS));
		}
	}
	return 0;
}

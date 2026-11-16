/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The frame ring's producer: the protocol half of the platform link to the
 * M7 (link_ring_core.h says why it is a file with no Zephyr in it).
 *
 * What the working producer did before this one (yakogl's board layer for
 * route 3) and what is kept from it: the ring is set up by this side with a
 * session of this boot; a frame is published with the ring's own format code
 * and the M7's geometry; the M7's status block is checked against this
 * side's map before anything is published to it; a buffer is reused only
 * once the M7's `shown` has moved past the frame it holds; the vehicle state
 * is read from the M7's page. Loading and releasing the M7 is
 * m7_boot_core.c, which tells this file when it has (LINK_RING_STARTING).
 * Not here: the A53's restart; link_ring.c names where it hooks in.
 */
#include <string.h>

#include "link_ring_core.h"
#include "m7_mem.h"
#include <zephyr/sys/barrier.h>

_Static_assert(LINK_RING_BUFS == M7_FB_A53_COUNT, "the ring's buffers are the M7 map's");
_Static_assert(M7_PAGE_ADDR == M7_RING_ADDR + CLUSTER_M7_PAGE_OFFSET,
	       "m7_mem.h and frame_ring.h disagree about where the M7's page is");
_Static_assert(M7_STATUS_ADDR >= M7_UNCACHED_BASE &&
		       M7_STATUS_ADDR + sizeof(struct m7_status) <= M7_CTRL_ADDR,
	       "the M7's status block is in the window, below its control block");
_Static_assert(M7_RING_ADDR >= M7_UNCACHED_BASE &&
		       M7_RING_ADDR + 0x1000u <= M7_UNCACHED_BASE + M7_UNCACHED_SIZE,
	       "the ring's page is in the M7's non-cacheable window");
_Static_assert(M7_FB_A53_ADDR == M7_FB_SCANOUT1_ADDR + M7_FB_STRIDE &&
		       M7_FB_A53_ADDR + M7_FB_A53_COUNT * M7_FB_STRIDE == M7_FB_BG_ADDR,
	       "the A53's buffers lie between the M7's scan-out pair and its background");
_Static_assert(M7_FB_BYTES <= M7_FB_STRIDE, "a frame fits in a buffer");

/* The first status block that names the M7's page (struct m7_status,
 * "version 10"): an older M7 publishes no vehicle state and takes another
 * ring version. */
#define M7_STATUS_WITH_PAGE 10u
_Static_assert(M7_STATUS_VERSION >= M7_STATUS_WITH_PAGE, "the status block names the page");

static const volatile struct m7_status *status_of(const struct link_ring *lr)
{
	return (const volatile struct m7_status *)lr->status;
}

/* Is the ring still the one this boot set up? It lives in memory the M7 and
 * a debugger can write; a ring with another magic, version or session is not
 * published into. */
static bool ring_is_ours(const struct link_ring *lr)
{
	return cluster_frame_ring_attached(lr->ring) && lr->ring->session == lr->session;
}

void link_ring_core_init(struct link_ring *lr, void *window, uint32_t seed)
{
	uint32_t stale, session;

	memset(lr, 0, sizeof(*lr));
	lr->window = (volatile uint8_t *)window;
	lr->ring = (volatile struct cluster_frame_ring *)(lr->window +
							  (M7_RING_ADDR - M7_UNCACHED_BASE));
	lr->page = cluster_m7_page_of(lr->ring);
	lr->status = lr->window + (M7_STATUS_ADDR - M7_UNCACHED_BASE);

	/* Whatever ring is in the page is an earlier boot's: its session must
	 * not be this boot's, and it stops reading as a ring before its
	 * counters are cleared. */
	stale = lr->ring->session;
	lr->ring->magic = 0u;
	CLUSTER_FRAME_RING_BARRIER();
	cluster_frame_ring_init(lr->ring);
	session = seed;
	if (session == 0u || session == stale) {
		session = stale + 1u;
	}
	if (session == 0u) {
		session = 1u;
	}
	lr->ring->session = session;
	lr->session = session;
	lr->state = LINK_RING_NO_M7;
}

void link_ring_core_m7_released(struct link_ring *lr)
{
	if (lr->state == LINK_RING_NO_M7) {
		lr->state = LINK_RING_STARTING;
	}
}

void link_ring_core_m7_absent(struct link_ring *lr)
{
	if (lr->state == LINK_RING_STARTING) {
		lr->state = LINK_RING_NO_M7;
	}
}

void link_ring_core_heartbeat(struct link_ring *lr)
{
	cluster_frame_ring_heartbeat(lr->ring);
	lr->stats.beats++;
}

/* Is an M7 beating NOW: the rule of app_frame.c's producer_is_beating(), the
 * other way round. The first value seen is somebody else's; nothing is
 * believed until it moves. */
static bool m7_is_beating(struct link_ring *lr, uint32_t now_ms)
{
	const volatile struct m7_status *st = status_of(lr);
	const bool present = st->magic == M7_STATUS_MAGIC;
	const uint32_t beat = present ? st->heartbeat : 0u;

	if (!lr->m7_seeded) {
		lr->m7_seeded = true;
		lr->m7_beat = beat;
		lr->m7_beat_ms = now_ms;
		return false;
	}
	if (beat != lr->m7_beat) {
		lr->m7_beat = beat;
		lr->m7_beat_ms = now_ms;
		lr->m7_moved = true;
	}
	/* Zero is the block just cleared by an M7 that is starting: its loop,
	 * which counts, has not run yet and its page may not be set up. */
	return present && beat != 0u && lr->m7_moved &&
	       (now_ms - lr->m7_beat_ms) < CLUSTER_FRAME_RING_TIMEOUT_MS;
}

/* The running M7's map against this side's (yakogl board_route3.c, m7_check):
 * the addresses and the panel it publishes in its status block, and the ring
 * version its page says it accepts. */
static bool m7_map_ok(const struct link_ring *lr)
{
	const volatile struct m7_status *st = status_of(lr);

	return st->version >= M7_STATUS_WITH_PAGE && st->ring_addr == M7_RING_ADDR &&
	       st->page_addr == M7_PAGE_ADDR && st->fb_w == M7_FB_W && st->fb_h == M7_FB_H &&
	       cluster_m7_page_ok(lr->page);
}

/* The ring's seq of a published frame, back in the sender's numbering. */
static bool sender_seq_of(const struct link_ring *lr, uint32_t ring_seq, uint32_t *sender_seq)
{
	for (unsigned int i = 0; i < lr->sent_count; i++) {
		if (lr->sent[i].ring_seq == ring_seq) {
			*sender_seq = lr->sent[i].sender_seq;
			return true;
		}
	}
	return false;
}

static uint32_t poll_vehicle(struct link_ring *lr)
{
	struct cluster_vehicle_state v;
	const bool was = lr->vehicle_valid;

	if (lr->state != LINK_RING_UP) {
		lr->vehicle_valid = false;
		return was ? LINK_RING_EV_SNAPSHOT : 0u;
	}
	if (!cluster_vehicle_read(lr->page, &v)) {
		/* Never published (gen 0): no values. Otherwise every attempt
		 * raced a write: keep the last whole record (frame_ring.h). */
		if (lr->page->vehicle.gen == 0u) {
			lr->vehicle_valid = false;
		}
		return was != lr->vehicle_valid ? LINK_RING_EV_SNAPSHOT : 0u;
	}
	if (was && v.gen == lr->vehicle.gen) {
		return 0u;
	}
	lr->vehicle = v;
	lr->vehicle_valid = true;
	return LINK_RING_EV_SNAPSHOT;
}

uint32_t link_ring_core_poll(struct link_ring *lr, uint32_t now_ms)
{
	const enum link_ring_state old = lr->state;
	uint32_t ev = 0u;

	/*
	 * The map is judged only once the M7 beats: its status magic is
	 * written at the start of its main() and its page a little later, so
	 * a block that is there but does not move yet is an M7 still starting
	 * (or a dead one's remains), not one that runs another map.
	 */
	if (!m7_is_beating(lr, now_ms)) {
		if (old == LINK_RING_UP || old == LINK_RING_LOST) {
			lr->state = LINK_RING_LOST;
		} else if (old != LINK_RING_STARTING) {
			/* STARTING is left only by a beat or by the start
			 * giving up (link_ring_core_m7_absent()). */
			lr->state = LINK_RING_NO_M7;
		}
	} else {
		lr->state = m7_map_ok(lr) ? LINK_RING_UP : LINK_RING_MISMATCH;
	}
	if (lr->state != old) {
		ev |= LINK_RING_EV_STATE;
		if (old == LINK_RING_UP && lr->state == LINK_RING_LOST) {
			lr->stats.m7_lost++;
		}
	}

	/*
	 * `shown`: the M7 writes it when a flip to a frame of ours has
	 * latched, and at no other time, so a change is the panel's vsync
	 * with a newer frame on it. A value this side has no record of (not
	 * among the last LINK_RING_SENT publishes) changes nothing.
	 */
	if (lr->stats.published != 0u) {
		const uint32_t shown = cluster_frame_ring_shown(lr->ring);
		uint32_t sender_seq;

		if (shown != lr->ring_shown) {
			lr->ring_shown = shown;
			if (sender_seq_of(lr, shown, &sender_seq)) {
				lr->shown = sender_seq;
				lr->stats.vsyncs++;
				ev |= LINK_RING_EV_VSYNC;
			} else {
				lr->stats.shown_unknown++;
			}
		}
	}

	return ev | poll_vehicle(lr);
}

static int buffer_index(uint64_t pa)
{
	for (unsigned int i = 0; i < M7_FB_A53_COUNT; i++) {
		if (pa == (uint64_t)M7_FB_A53_ADDR + (uint64_t)i * M7_FB_STRIDE) {
			return (int)i;
		}
	}
	return -1;
}

/*
 * Would the M7 take this frame (app_frame.c: its geometry, then its address
 * rule)? A frame it refuses never becomes `shown`, so its buffer would never
 * come back; it is refused here instead, and counted.
 *
 * The one frame published although the M7 refuses it is the sender's "hide":
 * app_alive 0 and no buffer (pa 0), which on the AM62P turns the application
 * plane off. The M7 has no plane to turn off. It refuses the address, and a
 * tick without a usable frame is its fallback: the safety layer over its own
 * background in its own scan-out buffers, the picture it shows when the A53
 * is gone -- which is the picture a stopped application must give. Its status
 * block then reads "bad address" (verdict 5) for as long as the application
 * is down, and `shown` does not move, which is right: none of the sender's
 * buffers is on the panel, and the first frame after the hide moves it past
 * them all.
 */
static bool frame_ok(const struct cluster_frame *f)
{
	if (f->width != M7_FB_W || f->height != M7_FB_H ||
	    f->stride_bytes != (uint32_t)M7_FB_W * 4u || f->format != CLUSTER_FRAME_FMT_XRGB8888) {
		return false;
	}
	if (f->app_alive == 0u && f->pa == 0u) {
		return true; /* the hide */
	}
	return buffer_index(f->pa) >= 0;
}

bool link_ring_core_send_frame(struct link_ring *lr, const struct cluster_frame *f)
{
	struct cluster_frame out = *f;
	uint32_t ring_seq;

	/*
	 * Published while the M7 is UP -- and while it is LOST: the ring is
	 * this side's memory, and an M7 that comes back takes the newest
	 * frame in it, shows it, and so moves `shown` past every buffer the
	 * sender filled in the meantime. Dropped then, those frames would
	 * hold their buffers (their seq is above `shown`) with nothing in the
	 * ring for the M7 to show in their place; after a hide, which leaves
	 * the ring's newest frame without a buffer, the sender would have
	 * none left to draw the frame that frees them.
	 *
	 * And while it is STARTING, released by this image a moment ago: its
	 * first look at the ring finds the frame (link_ring_core.h).
	 */
	if (lr->state != LINK_RING_UP && lr->state != LINK_RING_LOST &&
	    lr->state != LINK_RING_STARTING) {
		lr->stats.dropped++;
		return false;
	}
	if (!ring_is_ours(lr)) {
		lr->stats.dropped++;
		lr->stats.foreign++;
		return false;
	}
	if (!frame_ok(f)) {
		lr->stats.dropped++;
		lr->stats.refused++;
		return false;
	}
	/* The sender's format code is the AM62P DSS's; the ring has its own. */
	out.format = CLUSTER_FRAME_RING_FMT_XRGB8888;
	ring_seq = cluster_frame_ring_publish(lr->ring, &out);

	lr->sent[lr->sent_next].ring_seq = ring_seq;
	lr->sent[lr->sent_next].sender_seq = f->seq;
	lr->sent_next = (lr->sent_next + 1u) % LINK_RING_SENT;
	if (lr->sent_count < LINK_RING_SENT) {
		lr->sent_count++;
	}
	if (lr->stats.published++ == 0u) {
		/* Every frame handed over before this one was dropped (its
		 * seq is below this one's): from here on the rule is the
		 * ring's, and this frame is the first that can be on a
		 * panel. */
		lr->shown = f->seq;
	}
	if (f->app_alive == 0u) {
		lr->stats.hidden++;
	}
	return true;
}

uint32_t link_ring_core_seq_shown(const struct link_ring *lr)
{
	/* Nothing published yet, an M7 of another map showing its own
	 * buffers, or no M7 (one that was started and given up on had frames
	 * published to it and showed none): none of the sender's is on a
	 * panel. */
	if (lr->stats.published == 0u || lr->state == LINK_RING_MISMATCH ||
	    lr->state == LINK_RING_NO_M7) {
		return UINT32_MAX;
	}
	return lr->shown;
}

/*
 * The M7's vehicle page as the snapshot the AM62P's R5F sends.
 *
 *   page field (struct cluster_vehicle_state)   snapshot field
 *   gen (+2 per publish)                        gen = gen / 2
 *   time_ms (the M7's uptime)                   sensors[].timestamp_ms of the
 *                                               eight sensors below
 *   speed_kmh_x10 / VALID_SPEED                 sensors[SPEED_KMH_X10]
 *   engine_rpm / VALID_RPM                      sensors[ENGINE_RPM]
 *   gear / VALID_GEAR                           sensors[GEAR]
 *   fuel_ml / VALID_FUEL                        sensors[FUEL_ML]
 *   fuel_tank_ml / VALID_TANK                   sensors[FUEL_TANK_ML]
 *   odometer_m / VALID_ODOMETER                 sensors[ODOMETER_M]
 *   trip_m / VALID_TRIP                         sensors[TRIP_SINCE_REFUEL_M]
 *   lamps TURN_LEFT, TURN_RIGHT /               sensors[INDICATOR] bit 0, bit 1
 *     VALID_INDICATOR                           (the switch, as the R5F sends it)
 *   warnings                                    warnings
 *
 * A value whose valid bit is clear has flags 0 and value 0.
 *
 * In the page and not in the snapshot (it has no field for them): the
 * flasher phase (LAMP_BLINK_ON), LAMP_LOW_BEAM, ENGINE_RUNNING, IGNITION and
 * `source`.
 *
 * In the snapshot and not in the page, so reported as zero, which reads
 * "absent" for each of them:
 *   input_gen         0, never changes: a change of a physical input does not
 *                     retry a faulted application at once (it restarts on its
 *                     back-off timer)
 *   safety_frame      0
 *   safety_bg_opaque  0
 *   a53_alive         0
 *   scene             0, the meter cluster: the page carries no scene, so the
 *                     rich UI never follows the M7 to the medical monitor
 *   the patient's sensors (HEART_RATE_BPM, SPO2_PCT, RESP_RATE, LEAD_STATUS)
 *                     invalid
 * The ECG stream has no counterpart at all (link_ring.c returns no block).
 */
void link_ring_core_snapshot(const struct link_ring *lr, struct cluster_snapshot *out)
{
	static const struct {
		uint8_t id;
		uint32_t bit;
	} map[] = {
		{ CLUSTER_SENSOR_SPEED_KMH_X10, CLUSTER_VEHICLE_VALID_SPEED },
		{ CLUSTER_SENSOR_ENGINE_RPM, CLUSTER_VEHICLE_VALID_RPM },
		{ CLUSTER_SENSOR_GEAR, CLUSTER_VEHICLE_VALID_GEAR },
		{ CLUSTER_SENSOR_FUEL_ML, CLUSTER_VEHICLE_VALID_FUEL },
		{ CLUSTER_SENSOR_FUEL_TANK_ML, CLUSTER_VEHICLE_VALID_TANK },
		{ CLUSTER_SENSOR_ODOMETER_M, CLUSTER_VEHICLE_VALID_ODOMETER },
		{ CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M, CLUSTER_VEHICLE_VALID_TRIP },
		{ CLUSTER_SENSOR_INDICATOR, CLUSTER_VEHICLE_VALID_INDICATOR },
	};
	const struct cluster_vehicle_state *v = &lr->vehicle;
	int32_t value[CLUSTER_SENSOR_COUNT] = { 0 };

	memset(out, 0, sizeof(*out));
	if (lr->state != LINK_RING_UP || !lr->vehicle_valid) {
		return;
	}
	value[CLUSTER_SENSOR_SPEED_KMH_X10] = v->speed_kmh_x10;
	value[CLUSTER_SENSOR_ENGINE_RPM] = v->engine_rpm;
	value[CLUSTER_SENSOR_GEAR] = v->gear;
	value[CLUSTER_SENSOR_FUEL_ML] = v->fuel_ml;
	value[CLUSTER_SENSOR_FUEL_TANK_ML] = v->fuel_tank_ml;
	value[CLUSTER_SENSOR_ODOMETER_M] = v->odometer_m;
	value[CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M] = v->trip_m;
	value[CLUSTER_SENSOR_INDICATOR] =
		((v->lamps & CLUSTER_VEHICLE_LAMP_TURN_LEFT) != 0u ? 1 : 0) |
		((v->lamps & CLUSTER_VEHICLE_LAMP_TURN_RIGHT) != 0u ? 2 : 0);

	out->gen = v->gen / 2u;
	out->warnings = v->warnings;
	for (unsigned int i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
		if ((v->valid & map[i].bit) == 0u) {
			continue;
		}
		out->sensors[map[i].id].value = value[map[i].id];
		out->sensors[map[i].id].flags = CLUSTER_SENSOR_VALID;
		out->sensors[map[i].id].timestamp_ms = v->time_ms;
	}
}

int link_ring_core_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max)
{
	unsigned int n = max < M7_FB_A53_COUNT ? max : M7_FB_A53_COUNT;

	if (width != M7_FB_W || height != M7_FB_H) {
		return -1;
	}
	for (unsigned int i = 0; i < n; i++) {
		pa[i] = (uint64_t)M7_FB_A53_ADDR + (uint64_t)i * M7_FB_STRIDE;
	}
	return (int)n;
}

/* ---- the gate ------------------------------------------------------------- */

void link_ring_gate_init(struct link_ring_gate *g)
{
	memset(g, 0, sizeof(*g));
}

bool link_ring_gate_hold(struct link_ring_gate *g, const struct cluster_frame *f)
{
	if (g->open) {
		return false;
	}
	if (g->held) {
		g->replaced++;
	}
	g->frame = *f;
	g->held = true;
	return true;
}

bool link_ring_gate_open(struct link_ring_gate *g, struct cluster_frame *f)
{
	const bool had = !g->open && g->held;

	g->open = true;
	g->held = false;
	if (had && f != NULL) {
		*f = g->frame;
	}
	return had;
}

uint32_t link_ring_gate_seq_shown(const struct link_ring_gate *g)
{
	return g->held ? g->frame.seq : UINT32_MAX;
}

const char *link_ring_state_str(enum link_ring_state s)
{
	switch (s) {
	case LINK_RING_NO_M7:
		return "no M7";
	case LINK_RING_MISMATCH:
		return "an M7 of another map";
	case LINK_RING_UP:
		return "M7 up";
	case LINK_RING_LOST:
		return "M7 lost";
	case LINK_RING_STARTING:
		return "M7 starting";
	default:
		return "?";
	}
}

uint32_t link_ring_core_m7_verdict(const struct link_ring *lr)
{
	const volatile struct m7_status *st = status_of(lr);

	return st->magic == M7_STATUS_MAGIC ? st->ring_verdict : 0u;
}

bool link_ring_core_touch(struct link_ring *lr, struct link_ring_touch *out)
{
	const volatile struct m7_status *st = (const volatile struct m7_status *)lr->status;
	uint32_t seq;
	struct link_ring_touch t;

	if (st == NULL || st->magic != M7_STATUS_MAGIC || st->version < M7_STATUS_WITH_TOUCH) {
		return false;
	}
	seq = st->touch_seq;
	if (seq == lr->touch_seq) {
		return false;
	}
	/* The M7 writes the state first and the number last: read in the
	 * other order, and a number that moved meanwhile means try again. */
	barrier_dmem_fence_full();
	t.down = st->touch_down != 0u;
	t.x = st->touch_x;
	t.y = st->touch_y;
	barrier_dmem_fence_full();
	if (st->touch_seq != seq) {
		return false;
	}
	lr->touch_seq = seq;
	if (t.down == lr->touch_down) {
		return false;
	}
	lr->touch_down = t.down;
	*out = t;
	return true;
}

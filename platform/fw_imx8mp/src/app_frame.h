/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The M7's side of the frame ring: deciding what, if anything, the A53 has
 * given us to put on the panel this tick.
 *
 * This header and app_frame.c are deliberately free of Zephyr, of MMIO and of
 * cache maintenance. They are the *policy* -- is there a producer, is it
 * alive, is the frame it published one we are willing to read -- and nothing
 * else, so the whole of it can be exercised on native_sim (tests/app_frame)
 * with an ordinary struct standing in for the shared page. The hardware half
 * (invalidate the buffer, composite, flip, publish the status block) stays in
 * main.c, where it can see the display.
 *
 * The split matters more here than it usually would. This is a safety core
 * reading a structure written by a core that may have crashed halfway through
 * writing it, so the rules about what to accept are the interesting part of
 * the code, and they are worth being able to test exhaustively without a
 * board.
 */
#ifndef MCUI_M7_APP_FRAME_H_
#define MCUI_M7_APP_FRAME_H_

#include <stdbool.h>
#include <stdint.h>
#include <cluster/frame_ring.h>

/*
 * Why this tick has, or has not, got a frame. Reported in the status block, so
 * a reader in Linux can tell "the A53 never attached" from "the A53 attached
 * and then died" from "the A53 is publishing frames we refuse to read" --
 * three very different faults that all look the same on the panel.
 */
enum app_frame_verdict {
	APP_FRAME_NO_RING = 0,  /* no producer has ever attached here */
	APP_FRAME_NO_FRAME,     /* attached, nothing published yet */
	APP_FRAME_GONE,         /* attached, but the heartbeat has stopped */
	APP_FRAME_TORN,         /* the slot changed under us; skip this tick */
	APP_FRAME_BAD_GEOMETRY, /* not the size or format we composite for */
	APP_FRAME_BAD_ADDRESS,  /* outside the memory the A53 is allowed to name */
	APP_FRAME_STALE,        /* a ring left in DDR by a producer that ran
				 * before this boot: magic, version and slots
				 * all valid, frames in the slots, and a
				 * heartbeat that has not moved since we first
				 * looked. Distinct from GONE, which is a
				 * producer we watched stop. */
	APP_FRAME_OK,           /* use it */
	/*
	 * After OK, not before it, on purpose: producers in another
	 * repository compare against OK's number (7), and inserting STALE
	 * ahead of OK once already made every accepted frame read as a
	 * failure there until somebody noticed.
	 */
	APP_FRAME_OLD_PRODUCER, /* a ring with our magic but another protocol
				 * version: a producer built against an older
				 * frame_ring.h, which renders its own vehicle
				 * state and expects no background. Refused, and
				 * named, rather than reported as "no ring". */
};

/* The consumer's own state. The M7 keeps one of these; nothing else may. */
struct app_frame_state {
	uint32_t last_beat;      /* a53_alive as we last saw it */
	uint32_t last_change_ms; /* when it last moved */
	uint32_t taken;          /* frames accepted */
	uint32_t rejected;       /* frames refused: torn, geometry or address */
	uint32_t last_seq;       /* seq of the last frame accepted */
	/*
	 * Whether the heartbeat has been seen to MOVE since this consumer
	 * started, as against merely being non-zero.
	 *
	 * The M7's carveout is no-map DDR: a SoC reset restarts this core but
	 * leaves the page exactly as the last A53 run wrote it, magic and
	 * counters and frame descriptors intact. A consumer that asks only
	 * "is the beat non-zero" then believes a producer that no longer
	 * exists and composites its last frame under a live safety layer --
	 * a frozen rich UI that looks like a running one, which is the single
	 * picture this split exists to prevent.
	 *
	 * So the first value observed is treated as somebody else's, and
	 * nothing is believed until it changes. It costs one tick against a
	 * producer that really is running.
	 */
	bool beat_seeded;        /* we have looked once and recorded what was there */
	bool beat_moved;         /* ...and it has changed since */
	/*
	 * The session this boot's producer handed over before it started this
	 * core (frame_ring.h, `session`), or 0 for none. A ring carrying it is
	 * this boot's, so the first look believes it instead of waiting for
	 * the beat to move.
	 */
	uint32_t session;
};

struct app_frame_pick {
	enum app_frame_verdict verdict;
	uint32_t pa;    /* valid only when verdict is APP_FRAME_OK */
	uint32_t seq;
	bool app_alive; /* the A53 says a rich UI painted this frame */
	/*
	 * The two questions the verdict alone cannot answer, because several
	 * verdicts are reachable from more than one state. Reported separately
	 * so the status block can say "attached but silent" rather than
	 * leaving a reader to infer it.
	 */
	bool attached;   /* a ring with a magic, version and slot count we know */
	bool a53_alive;  /* and its heartbeat moved inside the timeout */
};

void app_frame_state_init(struct app_frame_state *st);

/*
 * Look at the ring and decide. Reads the ring; writes only `st` and `out`.
 * `now_ms` is any monotonic millisecond clock -- the same one across calls.
 */
void app_frame_select(const volatile struct cluster_frame_ring *ring, uint32_t now_ms,
		      struct app_frame_state *st, struct app_frame_pick *out);

/*
 * May the A53 point us at this buffer? The M7 must never be talked into
 * reading its own stack, its own code, a display register or the scan-out
 * buffer it is compositing into by a frame descriptor a crashed A53 left
 * behind. Exposed so the test can walk the boundaries.
 */
bool app_frame_addr_ok(uint64_t pa, uint32_t height, uint32_t stride_bytes);

/* For logs and for whoever reads the status block: one stable name each. */
const char *app_frame_verdict_str(enum app_frame_verdict v);

#endif /* MCUI_M7_APP_FRAME_H_ */

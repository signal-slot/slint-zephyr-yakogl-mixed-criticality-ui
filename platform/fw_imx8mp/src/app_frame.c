/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * What the M7 will and will not accept from the A53. See app_frame.h for why
 * this is a file of its own with no hardware in it.
 *
 * The frame ring's own rules -- a slot is complete when the counter naming it
 * has been incremented, the newest frame wins, a torn slot is refused -- live
 * in include/cluster/frame_ring.h and are shared with the producer. What is
 * here is the half that cannot be shared, because it is the consumer's
 * judgement about a producer it does not trust: the A53 may have crashed
 * mid-frame, may be publishing a descriptor left over from before it crashed,
 * or may simply have got its geometry wrong. None of those may be allowed to
 * make the safety core read memory that is not a framebuffer.
 */

#include <string.h>

#include "app_frame.h"
#include "m7_mem.h"

/*
 * The window an application frame may live in: from fb_app to the end of the
 * carveout, minus the two scan-out buffers.
 *
 * The lower bound keeps the A53 out of everything below it -- the M7's own
 * text, data, stacks and heap, the status and control blocks, the console
 * ring, the frame ring itself and the safety overlay. The upper bound keeps
 * it inside the carveout, which is the only DDR the M7's MPU covers and the
 * only DDR Linux has agreed not to use. The hole in the middle is the
 * important one: if the A53 could name a scan-out buffer, the M7 would blend
 * a frame on top of itself and feed the result back to the panel.
 *
 * Today the window is exactly fb_app's 4 MiB, because that is all that is
 * left. When the carveout grows to 64 MiB the A53's three buffers land above
 * the scan-out pair and this rule already admits them -- docs/integration.md
 * has the map.
 */
#define APP_REGION_BASE ((uint64_t)M7_FB_APP_ADDR)
#define APP_REGION_END ((uint64_t)M7_CACHEABLE_BASE + M7_CACHEABLE_SIZE)
#define SCANOUT_HOLE_BASE ((uint64_t)M7_FB_SCANOUT0_ADDR)
#define SCANOUT_HOLE_END ((uint64_t)M7_FB_SCANOUT1_ADDR + M7_FB_BYTES)
#define BG_HOLE_BASE ((uint64_t)M7_FB_BG_ADDR)
#define BG_HOLE_END ((uint64_t)M7_FB_BG_ADDR + M7_FB_BYTES)

/*
 * The geometry this firmware composites for. A frame that is not exactly this
 * is refused rather than scaled, cropped or letterboxed: the safety layer is
 * placed at absolute pixel coordinates, so a frame of another size would move
 * it relative to what is underneath it.
 */
#define APP_FRAME_FORMAT_XRGB8888 CLUSTER_FRAME_RING_FMT_XRGB8888

bool app_frame_addr_ok(uint64_t pa, uint32_t height, uint32_t stride_bytes)
{
	uint64_t end;

	if (pa == 0u || (pa & 3u) != 0u) {
		return false; /* the CPU reads it as 32-bit words */
	}
	if (height == 0u || stride_bytes == 0u) {
		return false;
	}
	/*
	 * 64-bit throughout, so a height * stride that would overflow 32 bits
	 * is caught by the range check instead of wrapping into it.
	 */
	end = pa + (uint64_t)height * stride_bytes;
	if (end <= pa) {
		return false;
	}
	if (pa < APP_REGION_BASE || end > APP_REGION_END) {
		return false;
	}
	/* Any overlap with either scan-out buffer, not merely containment. */
	if (pa < SCANOUT_HOLE_END && end > SCANOUT_HOLE_BASE) {
		return false;
	}
	/*
	 * Nor the background picture. The M7 blends its safety layer INTO a
	 * published frame, so a producer that named the background as a frame
	 * would have the safety layer burnt into the picture every other frame
	 * is drawn on -- once per frame, compounding.
	 */
	if (pa < BG_HOLE_END && end > BG_HOLE_BASE) {
		return false;
	}
	return true;
}

void app_frame_state_init(struct app_frame_state *st)
{
	memset(st, 0, sizeof(*st));
}

/*
 * Is a producer beating NOW -- not "was something beating when this page was
 * last written". See the comment on beat_seeded in app_frame.h for why those
 * are different questions on a core whose DDR survives its own reset.
 */
static bool producer_is_beating(const volatile struct cluster_frame_ring *r, uint32_t now_ms,
				struct app_frame_state *st)
{
	const uint32_t beat = cluster_frame_ring_attached(r) ? r->a53_alive : 0u;

	if (!st->beat_seeded) {
		/* Whatever is in the page at the first look belongs to
		 * whoever ran before this boot -- unless it carries the
		 * session the producer handed this core before starting it,
		 * which no earlier boot can have written. Record it; believe
		 * nothing else.
		 */
		st->beat_seeded = true;
		st->last_beat = beat;
		st->last_change_ms = now_ms;
		if (st->session != 0u && beat != 0u && cluster_frame_ring_attached(r) &&
		    r->session == st->session) {
			st->beat_moved = true;
			return true;
		}
		return false;
	}
	if (beat != st->last_beat) {
		st->last_beat = beat;
		st->last_change_ms = now_ms;
		st->beat_moved = true;
	}
	return st->beat_moved && beat != 0u &&
	       (now_ms - st->last_change_ms) < CLUSTER_FRAME_RING_TIMEOUT_MS;
}

void app_frame_select(const volatile struct cluster_frame_ring *ring, uint32_t now_ms,
		      struct app_frame_state *st, struct app_frame_pick *out)
{
	struct cluster_frame f;

	memset(out, 0, sizeof(*out));

	if (!cluster_frame_ring_attached(ring)) {
		out->verdict = (ring->magic == CLUSTER_FRAME_RING_MAGIC &&
				ring->version != CLUSTER_FRAME_RING_VERSION)
				       ? APP_FRAME_OLD_PRODUCER
				       : APP_FRAME_NO_RING;
		/*
		 * Keep the heartbeat state fresh anyway, so an A53 that
		 * attaches later is not judged against a stale timestamp.
		 */
		(void)producer_is_beating(ring, now_ms, st);
		return;
	}
	out->attached = true;

	/*
	 * The heartbeat is checked before the frame, and it is checked even
	 * when there is a frame to be had. A crashed A53 leaves its last
	 * frame in the ring looking perfectly valid; without the heartbeat the
	 * M7 would go on showing it, and a frozen rich UI under a live safety
	 * layer is the one picture this design exists to prevent.
	 */
	if (!producer_is_beating(ring, now_ms, st)) {
		/*
		 * Three different things, and they are worth telling apart in
		 * the status block because they need different answers:
		 *
		 *   nothing published            -- an A53 that has not started
		 *   published, beat never moved  -- a ring left here by a run
		 *                                   that ended before we did
		 *   published, beat stopped      -- a producer we watched die
		 *
		 * All three fall back, so the picture is right either way.
		 */
		if (ring->produced == 0u) {
			out->verdict = APP_FRAME_NO_FRAME;
		} else {
			out->verdict = st->beat_moved ? APP_FRAME_GONE : APP_FRAME_STALE;
		}
		return;
	}
	out->a53_alive = true;

	if (ring->produced == 0u) {
		out->verdict = APP_FRAME_NO_FRAME;
		return;
	}

	if (!cluster_frame_ring_take(ring, &f)) {
		/*
		 * The producer came all the way round while we were copying.
		 * That is one tick's worth of picture, not an error -- but it
		 * is counted, because a ring that tears every tick means the
		 * producer is running far faster than this consumer and the
		 * slot count is wrong.
		 */
		st->rejected++;
		out->verdict = APP_FRAME_TORN;
		return;
	}

	if (f.width != M7_FB_W || f.height != M7_FB_H ||
	    f.stride_bytes != (uint32_t)M7_FB_W * 4u ||
	    f.format != APP_FRAME_FORMAT_XRGB8888) {
		st->rejected++;
		out->verdict = APP_FRAME_BAD_GEOMETRY;
		return;
	}

	if (!app_frame_addr_ok(f.pa, f.height, f.stride_bytes)) {
		st->rejected++;
		out->verdict = APP_FRAME_BAD_ADDRESS;
		return;
	}

	st->taken++;
	st->last_seq = f.seq;
	out->verdict = APP_FRAME_OK;
	out->pa = (uint32_t)f.pa;
	out->seq = f.seq;
	out->app_alive = f.app_alive != 0u;
}

const char *app_frame_verdict_str(enum app_frame_verdict v)
{
	switch (v) {
	case APP_FRAME_NO_RING:
		return "no ring";
	case APP_FRAME_NO_FRAME:
		return "no frame";
	case APP_FRAME_GONE:
		return "A53 gone";
	case APP_FRAME_TORN:
		return "torn";
	case APP_FRAME_BAD_GEOMETRY:
		return "bad geometry";
	case APP_FRAME_BAD_ADDRESS:
		return "bad address";
	case APP_FRAME_STALE:
		return "stale ring from before this boot";
	case APP_FRAME_OK:
		return "ok";
	case APP_FRAME_OLD_PRODUCER:
		return "producer speaks an older ring version";
	default:
		return "?";
	}
}

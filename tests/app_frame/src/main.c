/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The M7's frame-ring consumer policy (platform/fw_imx8mp/src/app_frame.c).
 *
 * tests/frame_ring covers the protocol both cores share: a slot is complete
 * when the counter naming it moves, the newest frame wins, a torn slot is
 * refused. This covers the half that is the consumer's alone -- what a safety
 * core is willing to accept from a core that may have crashed while writing
 * it. That half is mostly rejection rules, and rejection rules are exactly
 * what never gets exercised on a board, because a healthy A53 never trips one.
 *
 * It runs natively because app_frame.c was written with no Zephyr, no MMIO and
 * no cache maintenance in it for this purpose: the ring here is an ordinary
 * struct, and the addresses it judges are just numbers.
 */

#include <zephyr/ztest.h>
#include <stddef.h>
#include <string.h>

#include "app_frame.h"
#include "m7_mem.h"

/* The map app_frame.c judges against, restated so a change to either side
 * shows up here as a failure rather than as two files quietly disagreeing.
 */
#define FRAME_BYTES ((uint64_t)M7_FB_H * M7_FB_W * 4u)
#define CARVEOUT_END ((uint64_t)M7_CACHEABLE_BASE + M7_CACHEABLE_SIZE)

static struct cluster_frame_ring ring;
static struct app_frame_state st;

static void setup(void *unused)
{
	ARG_UNUSED(unused);
	memset(&ring, 0, sizeof(ring));
	app_frame_state_init(&st);
}

/* A descriptor the consumer should accept, unless a field is spoiled. */
static struct cluster_frame good_frame(uint64_t pa, uint8_t app_alive)
{
	const struct cluster_frame f = {
		.pa = pa,
		.width = M7_FB_W,
		.height = M7_FB_H,
		.stride_bytes = M7_FB_W * 4u,
		.format = 0x7, /* XRGB8888, as struct cluster_frame numbers it */
		.app_alive = app_alive,
	};

	return f;
}

/* Attach and beat once. */
/*
 * A producer the consumer has reason to trust: attached, and seen to beat
 * WHILE THE CONSUMER WAS WATCHING.
 *
 * The look in the middle is not ceremony. The first value a consumer sees
 * belongs to whoever ran before it -- this core's DDR survives its own reset,
 * so a non-zero counter is not evidence that anything is running
 * (app_frame.h, beat_seeded). Nothing is believed until the beat moves, which
 * costs exactly one look. A test that wants a live producer therefore has to
 * model one that beat while the consumer was there, and these three lines are
 * that model.
 */
static void attach_and_beat(void)
{
	struct app_frame_pick first_look;

	cluster_frame_ring_init(&ring);
	cluster_frame_ring_heartbeat(&ring);
	app_frame_select(&ring, 0, &st, &first_look);
	cluster_frame_ring_heartbeat(&ring);
}

static enum app_frame_verdict select_at(uint32_t now, struct app_frame_pick *pick)
{
	app_frame_select(&ring, now, &st, pick);
	return pick->verdict;
}

ZTEST(app_frame, test_bare_memory_is_not_a_ring)
{
	struct app_frame_pick pick;

	/* Whatever DDR held at boot is not a producer. This is the state the
	 * M7 is in every time it starts without an A53, so it has to be the
	 * quiet, correct answer and not an error.
	 */
	zassert_equal(select_at(0, &pick), APP_FRAME_NO_RING);
	zassert_false(pick.attached);
	zassert_false(pick.a53_alive);
	zassert_equal(st.rejected, 0, "a missing producer is not a rejected frame");
}

ZTEST(app_frame, test_a_wrong_version_is_refused_not_misread)
{
	struct app_frame_pick pick;

	cluster_frame_ring_init(&ring);
	ring.version = CLUSTER_FRAME_RING_VERSION + 1u;
	zassert_equal(select_at(0, &pick), APP_FRAME_OLD_PRODUCER,
		      "our magic, another version: named, not mistaken for no producer");
	zassert_false(pick.attached);

	/* A version-2 producer: its own vehicle model, no background. */
	cluster_frame_ring_init(&ring);
	ring.version = 2u;
	zassert_equal(select_at(0, &pick), APP_FRAME_OLD_PRODUCER);

	cluster_frame_ring_init(&ring);
	ring.slots = CLUSTER_FRAME_RING_SLOTS + 1u;
	zassert_equal(select_at(0, &pick), APP_FRAME_NO_RING);
}

ZTEST(app_frame, test_attached_but_silent_is_not_a_dead_a53)
{
	struct app_frame_pick pick;

	/* Initialised, never beaten, nothing published: the A53 is starting,
	 * not gone. Calling it GONE here would make every boot look like a
	 * crash.
	 */
	cluster_frame_ring_init(&ring);
	zassert_equal(select_at(0, &pick), APP_FRAME_NO_FRAME);
	zassert_true(pick.attached);
	zassert_false(pick.a53_alive);
}

ZTEST(app_frame, test_a_good_frame_is_taken)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;
	uint32_t seq;

	attach_and_beat();
	seq = cluster_frame_ring_publish(&ring, &f);

	zassert_equal(select_at(10, &pick), APP_FRAME_OK);
	zassert_true(pick.attached);
	zassert_true(pick.a53_alive);
	zassert_equal(pick.pa, M7_FB_APP_ADDR);
	zassert_equal(pick.seq, seq);
	zassert_true(pick.app_alive);
	zassert_equal(st.taken, 1);
	zassert_equal(st.rejected, 0);
}

ZTEST(app_frame, test_app_alive_comes_from_the_frame)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 0);
	struct app_frame_pick pick;

	/* The A53 is running but has no rich UI to show. The frame is still
	 * good -- the safety layer just paints opaque over its own window
	 * instead of transparent.
	 */
	attach_and_beat();
	(void)cluster_frame_ring_publish(&ring, &f);
	zassert_equal(select_at(10, &pick), APP_FRAME_OK);
	zassert_false(pick.app_alive);
}

ZTEST(app_frame, test_the_newest_frame_wins)
{
	struct app_frame_pick pick;
	uint32_t last = 0;

	attach_and_beat();
	for (int i = 0; i < 7; i++) {
		const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);

		last = cluster_frame_ring_publish(&ring, &f);
	}
	/* Seven frames published, one consumer tick: it must show the seventh
	 * and not work through a backlog. A safety display is never late on
	 * purpose.
	 */
	zassert_equal(select_at(10, &pick), APP_FRAME_OK);
	zassert_equal(pick.seq, last);
	zassert_equal(st.taken, 1);
}

ZTEST(app_frame, test_the_heartbeat_outranks_a_perfectly_good_frame)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	attach_and_beat();
	(void)cluster_frame_ring_publish(&ring, &f);
	zassert_equal(select_at(1000, &pick), APP_FRAME_OK);

	/* The frame is still there and still valid. The A53 is not. This is
	 * the case the whole design exists for: without it the M7 would keep
	 * showing a dead application's last frame under a live safety layer.
	 */
	zassert_equal(select_at(1000 + CLUSTER_FRAME_RING_TIMEOUT_MS - 1u, &pick), APP_FRAME_OK,
		      "still inside the timeout");
	zassert_equal(select_at(1000 + CLUSTER_FRAME_RING_TIMEOUT_MS, &pick), APP_FRAME_GONE);
	zassert_true(pick.attached);
	zassert_false(pick.a53_alive);
	zassert_equal(st.rejected, 0, "a dead producer is not a rejected frame");
}

ZTEST(app_frame, test_a_returning_a53_is_taken_again)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	attach_and_beat();
	(void)cluster_frame_ring_publish(&ring, &f);
	zassert_equal(select_at(10, &pick), APP_FRAME_OK);
	zassert_equal(select_at(10 + CLUSTER_FRAME_RING_TIMEOUT_MS, &pick), APP_FRAME_GONE);

	cluster_frame_ring_heartbeat(&ring);
	zassert_equal(select_at(11 + CLUSTER_FRAME_RING_TIMEOUT_MS, &pick), APP_FRAME_OK);
}

ZTEST(app_frame, test_a_torn_slot_is_skipped_and_counted)
{
	struct app_frame_pick pick;

	attach_and_beat();
	/* Forge what a producer that lapped us mid-copy leaves behind: the
	 * counter names a slot whose seq is not the counter's.
	 */
	ring.slot[1] = good_frame(M7_FB_APP_ADDR, 1);
	ring.slot[1].seq = 4u;
	ring.produced = 5u;

	zassert_equal(select_at(10, &pick), APP_FRAME_TORN);
	zassert_equal(st.taken, 0);
	zassert_equal(st.rejected, 1);
}

ZTEST(app_frame, test_geometry_must_match_exactly)
{
	static const struct {
		const char *what;
		uint32_t width, height, stride, format;
	} spoiled[] = {
		{ "width", M7_FB_W - 1u, M7_FB_H, M7_FB_W * 4u, 0x7 },
		{ "height", M7_FB_W, M7_FB_H - 1u, M7_FB_W * 4u, 0x7 },
		{ "stride", M7_FB_W, M7_FB_H, M7_FB_W * 4u + 4u, 0x7 },
		{ "format RGB565", M7_FB_W, M7_FB_H, M7_FB_W * 4u, 0x3 },
		{ "format zero", M7_FB_W, M7_FB_H, M7_FB_W * 4u, 0x0 },
	};

	/* Refused rather than scaled, cropped or letterboxed: the safety layer
	 * is placed at absolute coordinates, so a frame of another size would
	 * move it relative to what is underneath it.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(spoiled); i++) {
		struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
		struct app_frame_pick pick;

		setup(NULL);
		attach_and_beat();
		f.width = spoiled[i].width;
		f.height = spoiled[i].height;
		f.stride_bytes = spoiled[i].stride;
		f.format = spoiled[i].format;
		(void)cluster_frame_ring_publish(&ring, &f);

		zassert_equal(select_at(10, &pick), APP_FRAME_BAD_GEOMETRY, "%s",
			      spoiled[i].what);
		zassert_equal(st.rejected, 1, "%s", spoiled[i].what);
	}
}

ZTEST(app_frame, test_the_scan_out_buffers_are_not_offerable)
{
	static const uint64_t forbidden[] = {
		M7_FB_SCANOUT0_ADDR,
		M7_FB_SCANOUT1_ADDR,
		/* Straddling the start of the first one, which a containment
		 * check misses and an overlap check catches. */
		M7_FB_SCANOUT0_ADDR - 4096u,
	};

	/* The dangerous one. If the A53 could name a scan-out buffer, the M7
	 * would blend a frame on top of itself and hand the result back to the
	 * panel -- and every frame after that would compound it.
	 */
	for (size_t i = 0; i < ARRAY_SIZE(forbidden); i++) {
		const struct cluster_frame f = good_frame(forbidden[i], 1);
		struct app_frame_pick pick;

		setup(NULL);
		attach_and_beat();
		(void)cluster_frame_ring_publish(&ring, &f);
		zassert_equal(select_at(10, &pick), APP_FRAME_BAD_ADDRESS, "%llx",
			      (unsigned long long)forbidden[i]);
		zassert_equal(st.rejected, 1);
	}
}

ZTEST(app_frame, test_the_m7_own_memory_is_not_offerable)
{
	static const uint64_t forbidden[] = {
		0u,                  /* a cleared descriptor */
		M7_CACHEABLE_BASE,   /* the M7's own code */
		0x80400000u,         /* its data, bss, heap and stacks */
		M7_STATUS_ADDR,      /* the status and control blocks */
		M7_RAMLOG_ADDR,      /* the console ring */
		M7_RING_ADDR,        /* the frame ring itself */
		M7_FB_SAFETY_ADDR,   /* the safety overlay */
		M7_FB_BG_ADDR,       /* the background picture the A53 draws from */
		M7_FB_BG_ADDR - FRAME_BYTES + 4u, /* ...or a frame overlapping its start */
		M7_FB_APP_ADDR + 1u, /* not word aligned */
		CARVEOUT_END,        /* past the end of the carveout */
		0xC0000000u,         /* Linux's memory */
	};

	for (size_t i = 0; i < ARRAY_SIZE(forbidden); i++) {
		zassert_false(app_frame_addr_ok(forbidden[i], M7_FB_H, M7_FB_W * 4u), "%llx",
			      (unsigned long long)forbidden[i]);
	}
}

ZTEST(app_frame, test_address_rule_boundaries)
{
	const uint32_t stride = M7_FB_W * 4u;

	/* Exactly the buffer the map gives an application today. */
	zassert_true(app_frame_addr_ok(M7_FB_APP_ADDR, M7_FB_H, stride));

	/* One word below it is the safety overlay's slack, and out. */
	zassert_false(app_frame_addr_ok(M7_FB_APP_ADDR - 4u, M7_FB_H, stride));

	/* The last frame that still fits below the first scan-out buffer. */
	zassert_true(app_frame_addr_ok(M7_FB_SCANOUT0_ADDR - FRAME_BYTES, M7_FB_H, stride));
	zassert_false(app_frame_addr_ok(M7_FB_SCANOUT0_ADDR - FRAME_BYTES + 4u, M7_FB_H, stride));

	/* Degenerate descriptors must not pass, and must not be arithmetic
	 * hazards on the way to being refused.
	 */
	zassert_false(app_frame_addr_ok(M7_FB_APP_ADDR, 0u, stride));
	zassert_false(app_frame_addr_ok(M7_FB_APP_ADDR, M7_FB_H, 0u));
	zassert_false(app_frame_addr_ok(M7_FB_APP_ADDR, 0xFFFFFFFFu, 0xFFFFFFFFu),
		      "height * stride must not wrap into the valid range");
}


/*
 * The two DDR blocks are an interface to shell scripts, which address them by
 * absolute address and cannot be recompiled against the header. Inserting a
 * field in the middle shifts every one after it, and the next board session
 * then writes the wrong knob with no error anywhere -- the M7 would simply
 * never take the panel. So the addresses that are written down are pinned
 * here, and both blocks are append-only.
 */
/*
 * The ring a previous run left behind.
 *
 * The M7's carveout is no-map DDR. A SoC reset restarts this core and leaves
 * the page byte for byte as the last A53 run wrote it: magic, version, slot
 * count, a frame descriptor, and a heartbeat counter frozen at whatever it
 * had reached. Observed on the board on 2026-09-22 -- ring_flags 0x7 at Linux
 * "up 0 min", with no producer running at all.
 *
 * A consumer that asks only "is the beat non-zero" believes it, takes the
 * frame, and composites a dead producer's last picture under a live safety
 * layer. A frozen rich UI that looks like a running one is the single failure
 * this split exists to prevent, so this is the case that matters most in the
 * file.
 */
ZTEST(app_frame, test_a_ring_left_by_a_previous_boot_is_not_a_producer)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;
	uint32_t t;

	/* Exactly what a reset leaves: a complete, valid, published ring. */
	memset(&ring, 0, sizeof(ring));
	app_frame_state_init(&st);
	cluster_frame_ring_init(&ring);
	(void)cluster_frame_ring_publish(&ring, &f);
	for (unsigned int i = 0; i < 5000u; i++) {
		cluster_frame_ring_heartbeat(&ring); /* and then it stopped */
	}
	zassert_true(ring.a53_alive > 0u, "the stale page has a non-zero beat");
	zassert_true(ring.produced > 0u, "and a frame in it");

	/* Not on the first look, and not on any look after it. Walked past
	 * the alive timeout, because the bug it guards against is one that
	 * would let the frame through for exactly that long.
	 */
	for (t = 0; t <= CLUSTER_FRAME_RING_TIMEOUT_MS * 2u; t += 100u) {
		app_frame_select(&ring, t, &st, &pick);
		zassert_not_equal(pick.verdict, APP_FRAME_OK,
				  "a dead producer's frame was accepted at t=%u ms", t);
		zassert_false(pick.a53_alive, "and it was called alive at t=%u ms", t);
	}
	zassert_equal(pick.verdict, APP_FRAME_STALE,
		      "and it should say WHY: a ring from before this boot");
}

/* The other half of the same rule: a producer that really is beating must be
 * believed, and quickly. The M7 may be restarted while the A53 keeps running
 * -- that independence is what route 3 is for -- so a fix that waited out the
 * timeout, or that zeroed the page, would break the live case to fix the dead
 * one.
 */
ZTEST(app_frame, test_a_live_producer_is_believed_on_its_next_beat)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	memset(&ring, 0, sizeof(ring));
	app_frame_state_init(&st);
	cluster_frame_ring_init(&ring);
	(void)cluster_frame_ring_publish(&ring, &f);
	for (unsigned int i = 0; i < 5000u; i++) {
		cluster_frame_ring_heartbeat(&ring);
	}

	/* First look: whatever is there belongs to somebody else. */
	app_frame_select(&ring, 0, &st, &pick);
	zassert_not_equal(pick.verdict, APP_FRAME_OK);

	/* One beat from a producer that is actually running. */
	cluster_frame_ring_heartbeat(&ring);
	app_frame_select(&ring, 10, &st, &pick);
	zassert_equal(pick.verdict, APP_FRAME_OK,
		      "one beat is enough; the cost of the rule is a single tick");
	zassert_true(pick.a53_alive);
	zassert_equal(pick.pa, M7_FB_APP_ADDR);
}

/*
 * A cold start where the producer started this core itself and handed over its
 * ring's session first (frame_ring.h, `session`). The ring is then known to be
 * this boot's, so the very first look believes it: the producer's first frame
 * goes up with the safety layer on it, a whole beat period earlier than the
 * rule above would allow (2026-10-29: the panel showed the stand-in first).
 */
ZTEST(app_frame, test_a_handed_over_session_is_believed_on_the_first_look)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	memset(&ring, 0, sizeof(ring));
	app_frame_state_init(&st);
	cluster_frame_ring_init(&ring);
	ring.session = 0x5eed1234u;
	cluster_frame_ring_heartbeat(&ring);
	(void)cluster_frame_ring_publish(&ring, &f);
	st.session = 0x5eed1234u;

	app_frame_select(&ring, 0, &st, &pick);
	zassert_equal(pick.verdict, APP_FRAME_OK, "the handed-over ring on the first look");
	zassert_true(pick.a53_alive);

	/* The beat timeout still applies from there on. */
	app_frame_select(&ring, CLUSTER_FRAME_RING_TIMEOUT_MS + 1u, &st, &pick);
	zassert_not_equal(pick.verdict, APP_FRAME_OK, "a producer that stopped is still lost");
}

/* The session proves nothing when it is not this boot's: a ring left by an
 * earlier boot carries an earlier session, and is judged as before. */
ZTEST(app_frame, test_a_stale_ring_with_another_session_is_not_believed)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	memset(&ring, 0, sizeof(ring));
	app_frame_state_init(&st);
	cluster_frame_ring_init(&ring);
	ring.session = 0x11111111u;
	cluster_frame_ring_heartbeat(&ring);
	(void)cluster_frame_ring_publish(&ring, &f);
	st.session = 0x22222222u;

	for (uint32_t t = 0; t <= CLUSTER_FRAME_RING_TIMEOUT_MS * 2u; t += 100u) {
		app_frame_select(&ring, t, &st, &pick);
		zassert_not_equal(pick.verdict, APP_FRAME_OK, "another session believed at t=%u", t);
	}
}

/* And a producer that restarts: init() clears the beat to zero, which is a
 * change, but zero is not alive. It becomes alive on the beat after.
 */
ZTEST(app_frame, test_a_producer_that_restarts_is_believed_again)
{
	const struct cluster_frame f = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	attach_and_beat();                      /* a producer we have watched */
	(void)cluster_frame_ring_publish(&ring, &f);
	zassert_equal(select_at(10, &pick), APP_FRAME_OK, "running before the restart");

	cluster_frame_ring_init(&ring);          /* the A53 comes back */
	zassert_not_equal(select_at(20, &pick), APP_FRAME_OK, "nothing published yet");

	/* init() cleared the beat to zero. That IS a change, so the rule is
	 * satisfied -- but zero is not alive, so it still has to beat once
	 * more before its frames are believed.
	 */
	(void)cluster_frame_ring_publish(&ring, &f);
	zassert_not_equal(select_at(30, &pick), APP_FRAME_OK, "a zero beat is not alive");
	cluster_frame_ring_heartbeat(&ring);
	zassert_equal(select_at(40, &pick), APP_FRAME_OK, "and believed again once it beats");
}

ZTEST(app_frame, test_the_blocks_the_scripts_address_by_number)
{
	zassert_equal(M7_CTRL_ADDR, 0x81000800u, "scripts/install_route3.sh");
	zassert_equal(offsetof(struct m7_control, app_alive), 0x04,
		      "README.md writes 0x81000804");
	zassert_equal(offsetof(struct m7_control, takeover), 0x20,
		      "install_route3.sh and step4_takeover.sh write 0x81000820");

	zassert_equal(M7_STATUS_ADDR, 0x81000000u);
	zassert_equal(offsetof(struct m7_status, magic), 0, "the first word a reader checks");
	/* status.sh reads the block as a flat run of words and names them in
	 * order, so how many there are is part of that interface too.
	 */
	zassert_equal(sizeof(struct m7_status) / 4u, 76u,
		      "scripts/status.sh has STATUS_WORDS=76 and 76 names");
	/* Addressed by number from two board scripts that cannot be recompiled
	 * against this header: route3_boot.sh reports it and
	 * install_route3.sh refuses an install when it does not match the
	 * build it just copied.
	 */
	zassert_equal(offsetof(struct m7_status, build_id), 0xb8,
		      "route3_boot.sh and install_route3.sh read 0x810000b8");
	zassert_equal(offsetof(struct m7_status, lcdif_flags), 0x4c,
		      "route3_boot.sh reads 0x8100004c");
	zassert_equal(offsetof(struct m7_status, ring_addr), 0x74,
		      "route3_boot.sh reads 0x81000074");
	/* And the status block must still end before the control block starts,
	 * or appending to it would quietly overwrite the knobs.
	 */
	zassert_true(M7_STATUS_ADDR + sizeof(struct m7_status) <= M7_CTRL_ADDR,
		     "the status block has grown into the control block");

	/*
	 * The page the A53's fatal hook writes. The M7 never touches it, which
	 * is the point -- so nothing in this firmware would notice if it were
	 * placed on top of something. These three say where it may be.
	 */
	zassert_equal(M7_A53_FAULT_ADDR, 0x81006000u, "the A53 side writes this by number");
	zassert_true(M7_A53_FAULT_ADDR >= M7_RING_ADDR + 0x1000u,
		     "it must start past the frame ring");
	zassert_true(M7_A53_FAULT_ADDR + M7_A53_FAULT_SIZE <=
			     M7_UNCACHED_BASE + M7_UNCACHED_SIZE,
		     "and stay inside the non-cacheable window, or the two cores "
		     "would need cache maintenance to agree about a dead core's "
		     "last words");
	zassert_true(M7_A53_FAULT_ADDR + M7_A53_FAULT_SIZE <= M7_FB_SAFETY_ADDR,
		     "and below the first framebuffer");
}

ZTEST(app_frame, test_there_is_room_for_the_a53_three_buffers)
{
	/*
	 * A fact about the map, asserted so that changing the carveout is a
	 * deliberate act rather than something discovered on the board. It was
	 * 32 MiB, which left exactly one place an application frame could live
	 * -- fb_app -- and one buffer means the A53 draws into the frame the
	 * M7 is blending into and the LCDIF is scanning. It is 64 MiB now, and
	 * the three the producer names (mcui_ring_a53.c: 0x8140_8000,
	 * 0x8200_8000, 0x8240_8000) all have to be admissible.
	 */
	zassert_true(CARVEOUT_END - (M7_FB_SCANOUT1_ADDR + FRAME_BYTES) >= 2u * FRAME_BYTES,
		     "two more frames must fit above the scan-out buffers");
	zassert_true(app_frame_addr_ok(0x81408000u, M7_FB_H, M7_FB_W * 4u), "the A53's first");
	zassert_true(app_frame_addr_ok(0x82008000u, M7_FB_H, M7_FB_W * 4u), "its second");
	zassert_true(app_frame_addr_ok(0x82408000u, M7_FB_H, M7_FB_W * 4u), "its third");
	zassert_true(app_frame_addr_ok(0x82808000u, M7_FB_H, M7_FB_W * 4u), "its fourth");
	zassert_true(app_frame_addr_ok(0x82c08000u, M7_FB_H, M7_FB_W * 4u), "its fifth");
	/* The background sits right above them, and is not a frame. */
	zassert_equal(M7_FB_BG_ADDR, 0x83008000u);
	zassert_false(app_frame_addr_ok(M7_FB_BG_ADDR, M7_FB_H, M7_FB_W * 4u));
	zassert_true(app_frame_addr_ok(M7_FB_BG_ADDR + M7_FB_STRIDE, M7_FB_H, M7_FB_W * 4u),
		     "and the carveout above it is still admissible");

	/* And the end of the carveout is still the end: a frame that would run
	 * past it is refused however big the carveout grows.
	 */
	zassert_false(app_frame_addr_ok(CARVEOUT_END - FRAME_BYTES + 4u, M7_FB_H,
					M7_FB_W * 4u));
	zassert_true(app_frame_addr_ok(CARVEOUT_END - FRAME_BYTES, M7_FB_H, M7_FB_W * 4u));
}

ZTEST(app_frame, test_a_rejected_frame_does_not_disturb_the_heartbeat)
{
	const struct cluster_frame bad = good_frame(M7_FB_SCANOUT0_ADDR, 1);
	const struct cluster_frame ok = good_frame(M7_FB_APP_ADDR, 1);
	struct app_frame_pick pick;

	/* An A53 publishing nonsense is still an A53 that is alive, and the
	 * next good frame must be taken without waiting out a timeout.
	 */
	attach_and_beat();
	(void)cluster_frame_ring_publish(&ring, &bad);
	zassert_equal(select_at(10, &pick), APP_FRAME_BAD_ADDRESS);
	zassert_true(pick.a53_alive);

	cluster_frame_ring_heartbeat(&ring);
	(void)cluster_frame_ring_publish(&ring, &ok);
	zassert_equal(select_at(20, &pick), APP_FRAME_OK);
	zassert_equal(st.taken, 1);
	zassert_equal(st.rejected, 1);
}

ZTEST(app_frame, test_every_verdict_has_a_name)
{
	/* The status block reports the verdict as a number; these are what a
	 * log line and a human-readable dump turn it into.
	 */
	for (int v = APP_FRAME_NO_RING; v <= APP_FRAME_OLD_PRODUCER; v++) {
		const char *s = app_frame_verdict_str((enum app_frame_verdict)v);

		zassert_not_null(s);
		zassert_true(strlen(s) > 0);
		zassert_not_equal(strcmp(s, "?"), 0, "verdict %d has no name", v);
	}
}

ZTEST_SUITE(app_frame, NULL, NULL, setup, NULL, NULL);

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * What the M7 does with a tick (platform/fw_imx8mp/src/frame_policy.c).
 *
 * The firmware blends the safety layer *into* the frame the A53 published and
 * points the LCDIF at that buffer. Two mistakes follow from that, and neither
 * shows itself on a board in any useful way:
 *
 * - blending into the same buffer twice compounds every half-transparent
 *   pixel in it, which looks like a slightly wrong colour;
 * - treating "composited" as "on the panel" deadlocks the two cores, because
 *   the producer waits for `shown` to move past the sequence a slot holds and
 *   `shown` moves only when a flip latches. That looks like a frozen panel,
 *   from either side, with nothing to point at.
 *
 * Both are decisions about a pair of sequence numbers, so both are walked
 * here instead.
 */

#include <zephyr/ztest.h>
#include <string.h>

#include "frame_policy.h"

static struct frame_policy st;

/* A tick with a usable frame, the M7 driving the panel, in-place on. */
static struct frame_policy_in tick(uint32_t seq)
{
	const struct frame_policy_in in = {
		.ui_up = true,
		.freeze = false,
		.have_frame = true,
		.seq = seq,
		.inplace_knob = true,
		.takeover = true,
		.render_due = true,
	};

	return in;
}

static void setup(void *unused)
{
	ARG_UNUSED(unused);
	frame_policy_init(&st);
}

ZTEST(frame_policy, test_a_frame_is_composited_once_and_then_shown)
{
	struct frame_policy_in in = tick(1);

	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
	frame_policy_composited(&st, 1);
	frame_policy_flipped(&st);

	/* The same frame again: nothing. Blending it twice would compound
	 * every half-transparent pixel, and the panel already has it.
	 */
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING);
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING);

	in.seq = 2;
	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
}

/*
 * The deadlock. A composite whose flip does not latch has to be retried, or
 * `shown` never moves and the producer waits for a buffer that is never
 * released.
 */
ZTEST(frame_policy, test_a_composite_that_never_reached_the_panel_is_flipped_again)
{
	struct frame_policy_in in = tick(7);

	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
	frame_policy_composited(&st, 7);
	/* ...and the flip did not latch: no frame_policy_flipped(). */

	zassert_equal(frame_policy_next(&in, &st), FRAME_REFLIP, "it must try again");
	zassert_equal(frame_policy_next(&in, &st), FRAME_REFLIP, "and keep trying");

	/* Retrying must not mean blending again: only a flip. The action says
	 * so, and this is the assertion that says the caller can trust it.
	 */
	zassert_not_equal(frame_policy_next(&in, &st), FRAME_INPLACE);

	frame_policy_flipped(&st);
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING, "now it is on the panel");
}

ZTEST(frame_policy, test_a_newer_frame_beats_a_flip_still_owed)
{
	struct frame_policy_in in = tick(7);

	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
	frame_policy_composited(&st, 7);

	/* The A53 published again while the flip was failing. The newest frame
	 * is what a safety display shows, so that is what to composite -- the
	 * older one is superseded, not queued.
	 */
	in.seq = 8;
	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
	frame_policy_composited(&st, 8);
	zassert_equal(frame_policy_next(&in, &st), FRAME_REFLIP);
	frame_policy_flipped(&st);
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING);
}

ZTEST(frame_policy, test_the_m7_does_not_write_a_buffer_it_cannot_show)
{
	struct frame_policy_in in = tick(1);

	/*
	 * Blending into the A53's buffer is a write into another core's
	 * memory. With the panel still Linux's it would corrupt the producer's
	 * frame for a picture nobody would ever see, so it waits.
	 */
	in.takeover = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_FALLBACK);

	in.takeover = true;
	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
}

ZTEST(frame_policy, test_the_knob_switches_the_old_path_back_on)
{
	struct frame_policy_in in = tick(1);

	in.inplace_knob = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_FALLBACK,
		      "M7_CONTROL->inplace = 0 is how the two are measured against "
		      "each other on one image");
}

ZTEST(frame_policy, test_the_fallback_keeps_its_own_rate)
{
	struct frame_policy_in in = tick(1);

	/* No frame to blend into, so the M7 paints the whole screen: that is
	 * paced by CONFIG_MCUI_M7_RENDER_HZ, not by the panel.
	 */
	in.have_frame = false;
	in.render_due = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING);
	in.render_due = true;
	zassert_equal(frame_policy_next(&in, &st), FRAME_FALLBACK);
}

ZTEST(frame_policy, test_the_in_place_path_ignores_that_rate)
{
	struct frame_policy_in in = tick(1);

	/* The flip waits for a vblank, so the panel is the clock here and the
	 * fallback's timer must not hold a frame back.
	 */
	in.render_due = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
}

ZTEST(frame_policy, test_nothing_happens_before_the_layer_is_up_or_while_frozen)
{
	struct frame_policy_in in = tick(1);

	in.ui_up = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING);

	in.ui_up = true;
	in.freeze = true;
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING,
		      "freeze holds the panel still so a dump is one frame");

	/* ...and freeze must not be remembered as progress. */
	in.freeze = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
}

/*
 * A producer that restarts begins again at sequence 1. Its new frame 1 is not
 * the frame 1 this consumer composited before the restart, and treating it as
 * one would drop a frame and, worse, leave a flip owed against a buffer that
 * no longer holds what the M7 thinks it does.
 */
ZTEST(frame_policy, test_a_producer_that_restarts_is_not_mistaken_for_itself)
{
	struct frame_policy_in in = tick(1);

	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE);
	frame_policy_composited(&st, 1);
	frame_policy_flipped(&st);
	zassert_equal(frame_policy_next(&in, &st), FRAME_NOTHING);

	/* The A53 goes away: the ring has no frame for a tick or more. */
	in.have_frame = false;
	zassert_equal(frame_policy_next(&in, &st), FRAME_FALLBACK);

	/* It comes back, and its first frame is sequence 1 again. */
	in.have_frame = true;
	in.seq = 1;
	zassert_equal(frame_policy_next(&in, &st), FRAME_INPLACE,
		      "the new frame 1 must be composited, not skipped");
}

/* ---- layer_pick (display_m7.c, direct mode) ------------------------------ */
#include "layer_pick.h"

#define PA0 0x81808000u
#define PA1 0x81C08000u
#define A53 0x82008000u

ZTEST(frame_policy, test_layer_buffers_alternate_while_an_a53_frame_is_on_the_panel)
{
	/* Neither layer buffer is scanned: the one not holding the newest frame. */
	zassert_equal(layer_pick(0, PA0, PA1, A53, 0), 1);
	zassert_equal(layer_pick(1, PA0, PA1, A53, 0), 0);
	zassert_equal(layer_pick(0, PA0, PA1, 0, 0), 1);
}

ZTEST(frame_policy, test_the_scanned_layer_buffer_is_never_drawn_into)
{
	/* M7 alone: the newest frame (0) latched; draw the other. */
	zassert_equal(layer_pick(0, PA0, PA1, PA0, 0), 1);
	/* The newest (1) was flipped and did not latch: 0 still scanned and 1
	 * pending, so neither -- flip again first. */
	zassert_equal(layer_pick(1, PA0, PA1, PA0, PA1), 2);
	/* Back to the integrated path, its first flip not latched yet: the
	 * layer buffer still scanned is kept, the other is drawn, even when
	 * it is the newest (one frame old: a superset repaint). */
	zassert_equal(layer_pick(1, PA0, PA1, PA0, A53), 1);
	zassert_equal(layer_pick(0, PA0, PA1, PA1, A53), 0);
}

ZTEST_SUITE(frame_policy, NULL, NULL, setup, NULL, NULL);

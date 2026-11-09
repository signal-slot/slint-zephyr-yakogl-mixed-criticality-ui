/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * See frame_policy.h for why this is a file with no hardware in it.
 */

#include <string.h>

#include "frame_policy.h"

void frame_policy_init(struct frame_policy *st)
{
	memset(st, 0, sizeof(*st));
}

enum frame_action frame_policy_next(const struct frame_policy_in *in, struct frame_policy *st)
{
	bool in_place;

	if (!in->ui_up || in->freeze) {
		return FRAME_NOTHING;
	}

	/*
	 * Blending into the A53's buffer is a write into another core's
	 * memory. It only pays for itself if the M7 then puts that buffer on
	 * the panel, so it is conditional on the M7 driving the panel as well
	 * as on the knob: with the display still Linux's, it would corrupt the
	 * producer's frame for a picture nobody would see.
	 */
	in_place = in->have_frame && in->inplace_knob && in->takeover;

	if (!in->have_frame) {
		/*
		 * Nothing is being published. Forget which sequence numbers
		 * have been composited, because a producer that restarts
		 * begins again at 1 and its new frame 1 is not the old one.
		 */
		frame_policy_init(st);
	}

	if (!in_place) {
		return in->render_due ? FRAME_FALLBACK : FRAME_NOTHING;
	}

	if (in->seq != st->composited_seq) {
		return FRAME_INPLACE;
	}
	/*
	 * This frame is already blended into its own buffer, so it must not be
	 * blended again. But "composited" is not "on the panel": if the flip
	 * did not latch, `shown` never moved, and the producer is waiting for
	 * a buffer that will never be released. Retry the flip alone.
	 */
	if (st->composited_seq != 0u && st->composited_seq != st->flipped_seq) {
		return FRAME_REFLIP;
	}
	return FRAME_NOTHING;
}

void frame_policy_composited(struct frame_policy *st, uint32_t seq)
{
	st->composited_seq = seq;
}

void frame_policy_flipped(struct frame_policy *st)
{
	st->flipped_seq = st->composited_seq;
}

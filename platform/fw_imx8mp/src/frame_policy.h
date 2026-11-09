/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * What the M7 does with a tick: draw and blend into the A53's frame, flip
 * again because the last one did not latch, paint the whole screen itself, or
 * nothing at all.
 *
 * A file of its own, with no Zephyr and no MMIO in it, for the same reason
 * app_frame.c is: this is where the two mistakes live that a board does not
 * show you. Blending into the A53's buffer twice compounds every
 * half-transparent pixel in it, and treating "composited" as "on the panel"
 * deadlocks the two cores -- the producer waits for `shown` to move past the
 * sequence a slot holds, and `shown` moves only when a flip latches. Both are
 * decisions about sequence numbers, so both can be walked exhaustively on
 * native_sim (tests/frame_policy) instead of guessed at through a panel.
 */
#ifndef MCUI_M7_FRAME_POLICY_H_
#define MCUI_M7_FRAME_POLICY_H_

#include <stdbool.h>
#include <stdint.h>

enum frame_action {
	/* Draw nothing, flip nothing. The panel keeps what it has. */
	FRAME_NOTHING = 0,
	/* Render the layer, blend it into the frame the A53 published, flip
	 * the LCDIF to that buffer. The 60 fps path.
	 */
	FRAME_INPLACE,
	/* That composite never reached the panel. Flip it again -- and do not
	 * blend again, because the buffer already holds the layer.
	 */
	FRAME_REFLIP,
	/* Render the layer and composite it over a picture the M7 paints
	 * itself, in one of its own scan-out buffers.
	 */
	FRAME_FALLBACK,
};

struct frame_policy_in {
	bool ui_up;        /* the safety layer initialised */
	bool freeze;       /* M7_CONTROL->freeze: hold everything still */
	bool have_frame;   /* the ring gave a frame this tick worth using */
	uint32_t seq;      /* its sequence number; meaningless without the above */
	bool inplace_knob; /* M7_CONTROL->inplace */
	bool takeover;     /* M7_CONTROL->takeover: the M7 drives the panel */
	bool render_due;   /* the fallback's own rate says it is time */
};

struct frame_policy {
	uint32_t composited_seq; /* blended into its own buffer */
	uint32_t flipped_seq;    /* ...and that buffer latched on the panel */
};

void frame_policy_init(struct frame_policy *st);

/*
 * Decide this tick. Reads `in`, and may forget the sequence numbers in `st`:
 * a tick with no usable frame means the producer is not publishing, and a
 * producer that restarts begins again at sequence 1, which must not be
 * mistaken for a frame already composited.
 */
enum frame_action frame_policy_next(const struct frame_policy_in *in, struct frame_policy *st);

/* The caller reports back what it managed to do. */
void frame_policy_composited(struct frame_policy *st, uint32_t seq);
void frame_policy_flipped(struct frame_policy *st);

#endif /* MCUI_M7_FRAME_POLICY_H_ */

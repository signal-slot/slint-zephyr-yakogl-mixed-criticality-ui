/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Which of the two layer buffers to draw the next frame into (display_m7.c,
 * direct mode). No hardware in it, so that tests/frame_policy can run it.
 *
 * A buffer the LCDIF scans, or one a flip has named and not yet been seen to
 * latch, must not be drawn into: the panel would show the drawing half done.
 * Of the others, the one that does not hold the newest frame is preferred,
 * so that while neither is on the panel (an A53 frame is) the two alternate,
 * which is what RepaintBufferType::SwappedBuffers assumes. Drawing into the
 * same buffer twice running repaints a superset of what it needs (it is one
 * frame old, not two), so that case is correct too.
 *
 * Returns 0 or 1, or 2 when neither may be drawn into.
 */
#ifndef MCUI_M7_LAYER_PICK_H_
#define MCUI_M7_LAYER_PICK_H_
#include <stdint.h>

static inline unsigned int layer_pick(unsigned int cur, uint32_t pa0, uint32_t pa1,
				      uint32_t scanning, uint32_t pending)
{
	const uint32_t pa[2] = {pa0, pa1};
	const unsigned int other = cur ^ 1u;

	if (pa[other] != scanning && pa[other] != pending) {
		return other;
	}
	if (pa[cur & 1u] != scanning && pa[cur & 1u] != pending) {
		return cur & 1u;
	}
	return 2u;
}

#endif /* MCUI_M7_LAYER_PICK_H_ */

/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_M7_COMPOSE_H_
#define MCUI_M7_COMPOSE_H_

#include <stddef.h>
#include <stdint.h>

/*
 * Blend the premultiplied ARGB8888 `overlay` over the XRGB8888 `base` into
 * `out` (all three the same geometry). Returns the number of pixels the overlay
 * actually wrote -- blended or overwritten -- which is what the composite
 * costs beyond the scan for transparent runs.
 *
 * The three pointers address the same pixel of their own buffers, so a caller
 * that wants a sub-rectangle offsets all three by the same amount and passes
 * the rectangle's width and height with the buffers' stride.
 */
uint32_t compose_frame(uint32_t *out, const uint32_t *base, const uint32_t *overlay,
		       uint32_t width, uint32_t height, uint32_t stride_px);

/*
 * The integrated shape: blend into the buffer the LCDIF scans out. Pixels the
 * overlay leaves transparent are not written at all, so the A53's frame stays
 * where it is and the cost is bounded by what the safety layer draws.
 */
uint32_t compose_in_place(uint32_t *scanout, const uint32_t *overlay, uint32_t width,
			  uint32_t height, uint32_t stride_px);

/* Stand-in for the A53 frame: a corner gradient that moves with `phase`. */
void compose_fill_gradient(uint32_t *base, uint32_t width, uint32_t height, uint32_t stride_px,
			   uint32_t phase);

/*
 * One colour everywhere. This is what goes under the safety layer when there
 * is no A53 frame and the stand-in is switched off: a shipped system must not
 * leave the last rich-UI frame on screen around a live safety window, because
 * a frozen application looks exactly like a running one.
 */
void compose_fill_solid(uint32_t *base, uint32_t width, uint32_t height, uint32_t stride_px,
			uint32_t argb);


/* ------------------------------------------------------- the coverage map */

/*
 * Compositing the whole layer window every frame costs 614 400 cached reads
 * looking for the 1.1% of pixels the safety layer actually draws -- 15 ms on
 * this M7, measured on the board (2026-09-21). The map below is what makes
 * that proportional to what is drawn instead of to the window: one bit per
 * COMPOSE_SEG_PX pixels of every row, set when that segment holds at least
 * one pixel the overlay is not fully transparent in.
 *
 * It is a bitmap rather than a list of runs on purpose. A bit is positional,
 * so a rectangle that changed is updated by recomputing the bits it covers,
 * with no list to splice and no ordering to preserve -- which is what lets
 * Slint's dirty rectangles be applied to it directly.
 *
 * COMPOSE_SEG_PX is 32 pixels = 128 bytes = four of this core's cache lines,
 * so a covered segment is also the unit the cache maintenance works in.
 */
#define COMPOSE_SEG_PX 32u

struct compose_rect {
	uint32_t x, y, w, h;
};

struct compose_cover {
	uint32_t w, h;      /* the layer window, in pixels */
	uint32_t stride_px; /* of the buffers this indexes */
	uint32_t segs;      /* segments per row: (w + SEG-1) / SEG */
	uint32_t words;     /* mask words per row: (segs + 31) / 32 */
	uint32_t *mask;     /* h * words words, owned by the caller */
};

/*
 * Point the map at the caller's storage. Returns 0, or -EINVAL when the
 * geometry is impossible or `mask_words` is too small for it -- the caller
 * sizes the array with COMPOSE_COVER_WORDS().
 */
#define COMPOSE_COVER_WORDS(w, h)                                                                  \
	((((w) + COMPOSE_SEG_PX - 1u) / COMPOSE_SEG_PX + 31u) / 32u * (h))

int compose_cover_init(struct compose_cover *c, uint32_t *mask, uint32_t mask_words, uint32_t w,
		       uint32_t h, uint32_t stride_px);

/* Rebuild the whole map from the overlay. One full scan; use it once. */
void compose_cover_all(struct compose_cover *c, const uint32_t *overlay);

/*
 * Rebuild only the segments the rectangle touches, in layer coordinates.
 * This is the incremental path: one call per rectangle the renderer reports.
 */
void compose_cover_rect(struct compose_cover *c, const uint32_t *overlay,
			const struct compose_rect *r);

/* An upper bound on the pixels a composite will look at: covered segments
 * times their width, clipped to the window. What the journal has to hold.
 */
uint32_t compose_cover_px(const struct compose_cover *c);

/*
 * Blend the overlay into `dst` -- the same geometry, in place -- everywhere
 * the map says there is something, and nowhere else. Returns the pixels
 * written.
 *
 * `dst` is a buffer somebody else filled (the A53's published frame, or the
 * M7's own stand-in), so every covered run is invalidated before it is read
 * and flushed after it is written; the untouched 98.9% of the buffer is never
 * brought into this core's cache at all.
 *
 * It blends *into* the frame, which is only safe on a frame that is fresh:
 * blending twice over the same pixels would compound the half-transparent
 * ones. The caller's rule is therefore one composite per published frame --
 * src/main.c does not composite again until the ring hands it a new one.
 */
uint32_t compose_covered(uint32_t *dst, const uint32_t *overlay, const struct compose_cover *c);

/* The framebuffers are cacheable (src/m7_mem.h); their writers flush by hand. */
void compose_flush(const void *buf, size_t bytes);
void compose_invalidate(const void *buf, size_t bytes);

#endif /* MCUI_M7_COMPOSE_H_ */

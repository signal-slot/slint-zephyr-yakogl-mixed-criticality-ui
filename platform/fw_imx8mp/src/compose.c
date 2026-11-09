/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The compositor that replaces the AM62P's second DSS plane.
 *
 * On the AM62P the R5F owns two hardware planes: the A53's frame on one, the
 * safety layer on an ARGB8888 overlay on the other, blended by the display
 * subsystem. The i.MX8M Plus has no such plane. Its LCDIF v3 scans out one
 * plane, and -- contrary to the first plan for this port -- this SoC has no
 * PXP: the i.MX 8M Plus reference manual has no PXP chapter, the live Linux
 * device tree has no pxp node, and NXP's own MIMX8ML8 M7 headers define no
 * PXP base. The only 2D blender on the part is the Vivante GC520L, which
 * Linux's galcore driver owns and for which no bare-metal M7 driver exists.
 *
 * So the safety core blends in software, which is also the arrangement that
 * keeps it in charge: nothing reaches the panel that the M7 did not write.
 * The cost is paid only where the safety layer actually draws. The safety
 * layer is transparent over most of the screen, so compose_frame() skips
 * whole runs of fully transparent pixels, and compose_in_place() -- the shape
 * the integrated system will use, blending straight into the buffer the A53
 * filled and the LCDIF scans out -- touches nothing else at all.
 *
 * Pixel formats (little-endian words, as both Slint and the LCDIF see them):
 *   overlay  ARGB8888, alpha PREMULTIPLIED (rust/src/lib.rs draws it that way)
 *   base/out XRGB8888, the top byte ignored
 */

#include <zephyr/kernel.h>
#include <zephyr/cache.h>
#include <errno.h>
#include <string.h>
#include "m7_mem.h"
#include "compose.h"

/*
 * dst = src OVER dst, with src already premultiplied: dst = src + dst*(1-a).
 *
 * One channel at a time, which is what Slint's own TargetPixel::blend does
 * (platform/fw/rust/src/lib.rs), so the two agree pixel for pixel. Packing red
 * and blue into one multiply is tempting and was tried: `(dst & 0x00FF00FF) *
 * na / 255` keeps the lanes apart through the multiply but not through the
 * divide, because dividing the whole word by 255 carries red's remainder down
 * into blue. On the board that showed as coloured vertical bands across the
 * READY pill, the one large half-transparent area in the safety layer. A
 * packed version has to shift by 256, not divide by 255.
 */
static inline uint32_t blend_over(uint32_t src, uint32_t dst)
{
	const uint32_t na = 255u - (src >> 24);
	const uint32_t r = ((src >> 16) & 0xFFu) + (((dst >> 16) & 0xFFu) * na) / 255u;
	const uint32_t g = ((src >> 8) & 0xFFu) + (((dst >> 8) & 0xFFu) * na) / 255u;
	const uint32_t b = (src & 0xFFu) + ((dst & 0xFFu) * na) / 255u;

	/* Rounding can put a premultiplied sum one over; clamp rather than let
	 * it carry into the channel above.
	 */
	return (MIN(r, 255u) << 16) | (MIN(g, 255u) << 8) | MIN(b, 255u);
}

uint32_t compose_frame(uint32_t *out, const uint32_t *base, const uint32_t *overlay,
		       uint32_t width, uint32_t height, uint32_t stride_px)
{
	uint32_t touched = 0;

	for (uint32_t y = 0; y < height; y++) {
		const uint32_t *ov = overlay + (size_t)y * stride_px;
		const uint32_t *bs = base + (size_t)y * stride_px;
		uint32_t *ds = out + (size_t)y * stride_px;
		uint32_t x = 0;

		while (x < width) {
			/* A transparent run copies straight through. */
			uint32_t run = x;

			while (run < width && (ov[run] >> 24) == 0u) {
				run++;
			}
			if (run > x) {
				if (ds != bs) {
					memcpy(&ds[x], &bs[x], (run - x) * sizeof(uint32_t));
				}
				x = run;
				continue;
			}
			/* An opaque run overwrites; anything else blends. */
			for (; x < width && (ov[x] >> 24) != 0u; x++) {
				const uint32_t s = ov[x];

				ds[x] = (s >> 24) == 255u ? (s | 0xFF000000u)
							  : (blend_over(s, bs[x]) | 0xFF000000u);
				touched++;
			}
		}
	}
	return touched;
}

uint32_t compose_in_place(uint32_t *scanout, const uint32_t *overlay, uint32_t width,
			  uint32_t height, uint32_t stride_px)
{
	return compose_frame(scanout, scanout, overlay, width, height, stride_px);
}

/* ------------------------------------------------------- the coverage map */

static inline uint32_t *row_mask(const struct compose_cover *c, uint32_t y)
{
	return c->mask + (size_t)y * c->words;
}

static inline bool seg_set(const struct compose_cover *c, uint32_t y, uint32_t seg)
{
	return (row_mask(c, y)[seg / 32u] & BIT(seg % 32u)) != 0u;
}

/* Does this segment of this row hold anything the overlay is not fully
 * transparent in? The whole map is built out of this one question.
 */
static bool seg_covered(const struct compose_cover *c, const uint32_t *overlay, uint32_t y,
			uint32_t seg)
{
	const uint32_t x0 = seg * COMPOSE_SEG_PX;
	const uint32_t x1 = MIN(x0 + COMPOSE_SEG_PX, c->w);
	const uint32_t *row = overlay + (size_t)y * c->stride_px;

	for (uint32_t x = x0; x < x1; x++) {
		if ((row[x] >> 24) != 0u) {
			return true;
		}
	}
	return false;
}

static void seg_store(struct compose_cover *c, uint32_t y, uint32_t seg, bool on)
{
	uint32_t *w = &row_mask(c, y)[seg / 32u];

	if (on) {
		*w |= BIT(seg % 32u);
	} else {
		*w &= ~BIT(seg % 32u);
	}
}

int compose_cover_init(struct compose_cover *c, uint32_t *mask, uint32_t mask_words, uint32_t w,
		       uint32_t h, uint32_t stride_px)
{
	const uint32_t segs = (w + COMPOSE_SEG_PX - 1u) / COMPOSE_SEG_PX;
	const uint32_t words = (segs + 31u) / 32u;

	if (w == 0u || h == 0u || stride_px < w || mask == NULL ||
	    mask_words < (uint64_t)words * h) {
		return -EINVAL;
	}
	c->w = w;
	c->h = h;
	c->stride_px = stride_px;
	c->segs = segs;
	c->words = words;
	c->mask = mask;
	memset(mask, 0, (size_t)words * h * sizeof(uint32_t));
	return 0;
}

void compose_cover_all(struct compose_cover *c, const uint32_t *overlay)
{
	for (uint32_t y = 0; y < c->h; y++) {
		for (uint32_t seg = 0; seg < c->segs; seg++) {
			seg_store(c, y, seg, seg_covered(c, overlay, y, seg));
		}
	}
}

void compose_cover_rect(struct compose_cover *c, const uint32_t *overlay,
			const struct compose_rect *r)
{
	uint32_t y0, y1, s0, s1;

	if (r->w == 0u || r->h == 0u || r->x >= c->w || r->y >= c->h) {
		return;
	}
	y0 = r->y;
	y1 = MIN((uint64_t)r->y + r->h, (uint64_t)c->h);
	/* The rectangle's edges fall inside segments; those segments have to be
	 * recomputed whole, because one bit answers for all 32 of their pixels.
	 */
	s0 = r->x / COMPOSE_SEG_PX;
	s1 = MIN(((uint64_t)r->x + r->w + COMPOSE_SEG_PX - 1u) / COMPOSE_SEG_PX, (uint64_t)c->segs);

	for (uint32_t y = y0; y < y1; y++) {
		for (uint32_t seg = s0; seg < s1; seg++) {
			seg_store(c, y, seg, seg_covered(c, overlay, y, seg));
		}
	}
}

uint32_t compose_cover_px(const struct compose_cover *c)
{
	/* Counted rather than walked: this runs every frame only to fill a
	 * status counter, and walking 19 200 bits for it would be a real cost
	 * charged to a diagnostic. The last segment of a row is narrower than
	 * the rest when the window is not a multiple of COMPOSE_SEG_PX, so it
	 * is the one correction.
	 */
	const uint32_t tail = c->w - (c->segs - 1u) * COMPOSE_SEG_PX;
	uint32_t px = 0;

	for (uint32_t y = 0; y < c->h; y++) {
		const uint32_t *m = row_mask(c, y);

		for (uint32_t i = 0; i < c->words; i++) {
			px += (uint32_t)__builtin_popcount(m[i]) * COMPOSE_SEG_PX;
		}
		if (tail != COMPOSE_SEG_PX && seg_set(c, y, c->segs - 1u)) {
			px -= COMPOSE_SEG_PX - tail;
		}
	}
	return px;
}

/*
 * The walk compose_covered() follows:
 * left to right, top to bottom, adjacent covered segments merged into one run.
 * Merging is not only for speed -- it is what makes a run a whole number of
 * cache lines, so the invalidate and the flush below act on exactly the lines
 * the run occupies and on no others.
 */
static bool next_run(const struct compose_cover *c, uint32_t y, uint32_t *seg, uint32_t *x0,
		     uint32_t *x1)
{
	uint32_t s = *seg, e;

	while (s < c->segs && !seg_set(c, y, s)) {
		s++;
	}
	if (s == c->segs) {
		return false;
	}
	e = s;
	while (e < c->segs && seg_set(c, y, e)) {
		e++;
	}
	*seg = e;
	*x0 = s * COMPOSE_SEG_PX;
	*x1 = MIN(e * COMPOSE_SEG_PX, c->w);
	return true;
}

uint32_t compose_covered(uint32_t *dst, const uint32_t *overlay, const struct compose_cover *c)
{
	uint32_t touched = 0;

	for (uint32_t y = 0; y < c->h; y++) {
		const uint32_t *m = row_mask(c, y);
		const uint32_t *ov;
		uint32_t *ds;
		uint32_t seg = 0, x0, x1, any = 0;

		/* Most rows of the layer are empty, and asking next_run() to
		 * find that out costs it one test per segment. The row's own
		 * mask words answer it in one load.
		 */
		for (uint32_t i = 0; i < c->words; i++) {
			any |= m[i];
		}
		if (any == 0u) {
			continue;
		}
		ov = overlay + (size_t)y * c->stride_px;
		ds = dst + (size_t)y * c->stride_px;

		while (next_run(c, y, &seg, &x0, &x1)) {
			/* Whatever this core's cache holds for these lines is
			 * not what the producer wrote. frame_ring.h states the
			 * rule; this is the consumer's half of it, applied to
			 * the run rather than to the whole 4 MiB buffer.
			 */
			compose_invalidate(&ds[x0], (x1 - x0) * sizeof(uint32_t));
			for (uint32_t x = x0; x < x1; x++) {
				const uint32_t s = ov[x];
				const uint32_t a = s >> 24;

				if (a == 0u) {
					continue;
				}
				ds[x] = a == 255u ? (s | 0xFF000000u)
						  : (blend_over(s, ds[x]) | 0xFF000000u);
				touched++;
			}
			/* And the display is not a cache participant, so what
			 * was written has to be in DDR before the flip.
			 */
			compose_flush(&ds[x0], (x1 - x0) * sizeof(uint32_t));
		}
	}
	return touched;
}

void compose_fill_gradient(uint32_t *base, uint32_t width, uint32_t height, uint32_t stride_px,
			   uint32_t phase)
{
	/*
	 * Stands in for the A53's rich UI until that side is ready: a corner
	 * gradient that moves with `phase`, so a dump shows at a glance both
	 * that the M7 wrote it and which frame it is.
	 */
	for (uint32_t y = 0; y < height; y++) {
		uint32_t *row = base + (size_t)y * stride_px;
		const uint32_t g = y * 255u / (height - 1u);

		for (uint32_t x = 0; x < width; x++) {
			const uint32_t r = x * 255u / (width - 1u);
			const uint32_t b = (phase + x / 8u + y / 8u) & 0xFFu;

			row[x] = 0xFF000000u | (r << 16) | (g << 8) | b;
		}
	}
}

void compose_fill_solid(uint32_t *base, uint32_t width, uint32_t height, uint32_t stride_px,
			uint32_t argb)
{
	/*
	 * Row by row rather than one memset over the whole buffer, because
	 * `width` may be less than `stride_px` -- and because memset takes a
	 * byte, which only gives the right answer for colours whose four
	 * channels are equal.
	 */
	for (uint32_t y = 0; y < height; y++) {
		uint32_t *row = base + (size_t)y * stride_px;

		for (uint32_t x = 0; x < width; x++) {
			row[x] = argb;
		}
	}
}

void compose_flush(const void *buf, size_t bytes)
{
	sys_cache_data_flush_range((void *)buf, bytes);
}

void compose_invalidate(const void *buf, size_t bytes)
{
	sys_cache_data_invd_range((void *)buf, bytes);
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The coverage map the M7 composites through (platform/fw_imx8mp/src/compose.c).
 *
 * The compositor used to search the safety layer's whole 1024x600 window for
 * transparent runs every frame -- 614 400 cached reads for the 11 000 pixels
 * the layer actually draws, and 15 ms of a 16.5 ms frame. The map replaces
 * that search: one bit per 32 pixels of every row, kept up to date from the
 * renderer's own dirty rectangles.
 *
 * That makes the map a cache of what the overlay contains, and a cache that
 * disagrees with the overlay is a wrong picture on a safety display. So what
 * is tested here is agreement: for every overlay these tests build, the map
 * walk must write exactly the pixels the old exhaustive scan wrote, and
 * nothing outside them. compose_frame() -- the exhaustive one, still in the
 * firmware as the fallback path -- is the reference.
 */

#include <zephyr/ztest.h>
#include <errno.h>
#include <string.h>

#include "compose.h"

/* Small enough to compare pixel by pixel, wide enough for several segments
 * and for a partial one at the right edge.
 */
#define W 100u
#define H 12u
#define STRIDE 128u

static uint32_t overlay[STRIDE * H];
static uint32_t base[STRIDE * H];
static uint32_t got[STRIDE * H];
static uint32_t want[STRIDE * H];
static uint32_t mask[COMPOSE_COVER_WORDS(W, H)];
static struct compose_cover cover;

static void setup(void *unused)
{
	ARG_UNUSED(unused);
	memset(overlay, 0, sizeof(overlay));
	memset(mask, 0, sizeof(mask));
	/* A base that differs in every pixel, so a pixel written where none
	 * should be, or left where one was due, shows up as a mismatch.
	 */
	for (unsigned int i = 0; i < ARRAY_SIZE(base); i++) {
		base[i] = 0xFF000000u | (i * 2654435761u >> 8);
	}
	zassert_ok(compose_cover_init(&cover, mask, ARRAY_SIZE(mask), W, H, STRIDE));
}

static void put(uint32_t x, uint32_t y, uint32_t argb)
{
	overlay[y * STRIDE + x] = argb;
}

/*
 * Composite twice over the same base -- once through the map, once with the
 * exhaustive scan -- and insist the two buffers are identical.
 *
 * compose_frame() writes its output somewhere else and copies the transparent
 * runs across, while compose_covered() blends in place and leaves them alone;
 * over the same base that is the same answer, which is the property the
 * firmware relies on when it blends into the frame the A53 published.
 */
static void expect_same(void)
{
	uint32_t px_map, px_scan;

	memcpy(got, base, sizeof(got));
	memcpy(want, base, sizeof(want));

	px_map = compose_covered(got, overlay, &cover);
	px_scan = compose_frame(want, base, overlay, W, H, STRIDE);

	zassert_equal(px_map, px_scan, "wrote %u pixels, the full scan wrote %u", px_map,
		      px_scan);
	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = 0; x < STRIDE; x++) {
			const uint32_t i = y * STRIDE + x;

			zassert_equal(got[i], want[i],
				      "(%u,%u): map %08x, full scan %08x", x, y, got[i],
				      want[i]);
		}
	}
}

ZTEST(compose, test_init_refuses_what_it_cannot_describe)
{
	struct compose_cover c;

	zassert_equal(compose_cover_init(&c, mask, ARRAY_SIZE(mask), 0, H, STRIDE), -EINVAL);
	zassert_equal(compose_cover_init(&c, mask, ARRAY_SIZE(mask), W, 0, STRIDE), -EINVAL);
	/* a stride narrower than the window would index the next row */
	zassert_equal(compose_cover_init(&c, mask, ARRAY_SIZE(mask), W, H, W - 1u), -EINVAL);
	zassert_equal(compose_cover_init(&c, NULL, ARRAY_SIZE(mask), W, H, STRIDE), -EINVAL);
	/* one word short of what this geometry needs */
	zassert_equal(compose_cover_init(&c, mask, ARRAY_SIZE(mask) - 1u, W, H, STRIDE),
		      -EINVAL);
}

ZTEST(compose, test_empty_layer_writes_nothing)
{
	compose_cover_all(&cover, overlay);
	zassert_equal(compose_cover_px(&cover), 0, "nothing is drawn, so nothing to scan");
	expect_same();
}

ZTEST(compose, test_one_pixel_costs_one_segment)
{
	put(40, 5, 0xFF102030u);
	compose_cover_all(&cover, overlay);

	/* One pixel at x=40 is in the segment [32,64): the map's resolution is
	 * the segment, so that is what a composite looks at.
	 */
	zassert_equal(compose_cover_px(&cover), COMPOSE_SEG_PX);
	expect_same();
}

ZTEST(compose, test_opaque_and_blended_and_transparent)
{
	/* The three cases the blend distinguishes, side by side in one row,
	 * and a fourth row of them to prove rows are independent.
	 */
	for (uint32_t y = 2; y < 4; y++) {
		put(1, y, 0xFF00FF00u);  /* opaque: overwrite */
		put(2, y, 0x80204060u);  /* premultiplied half: blend */
		put(3, y, 0x00FFFFFFu);  /* transparent: leave the base */
		put(99, y, 0xFFFFFFFFu); /* the last pixel of a partial segment */
	}
	compose_cover_all(&cover, overlay);
	expect_same();
}

ZTEST(compose, test_the_edges_of_the_window)
{
	put(0, 0, 0xFF010203u);
	put(W - 1u, 0, 0xFF040506u);
	put(0, H - 1u, 0xFF070809u);
	put(W - 1u, H - 1u, 0xFF0a0b0cu);
	compose_cover_all(&cover, overlay);
	expect_same();
}

ZTEST(compose, test_nothing_outside_the_window_is_touched)
{
	uint32_t before[STRIDE * H];

	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = 0; x < W; x++) {
			put(x, y, 0xFF808080u); /* every pixel of the window */
		}
	}
	compose_cover_all(&cover, overlay);
	memcpy(got, base, sizeof(got));
	memcpy(before, base, sizeof(before));
	zassert_equal(compose_covered(got, overlay, &cover), W * H);

	/* The window is 100 wide in a 128-wide buffer. The 28 columns past it,
	 * and every row's tail, belong to whoever owns the rest of the screen.
	 */
	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = W; x < STRIDE; x++) {
			zassert_equal(got[y * STRIDE + x], before[y * STRIDE + x],
				      "(%u,%u) is outside the window and was written", x, y);
		}
	}
}

/*
 * The incremental path: after a rectangle is redrawn, updating just that
 * rectangle must leave the map saying exactly what a full rebuild would say.
 * This is the one that would hide a wrong picture, because a map that is
 * merely stale still composites something plausible.
 */
ZTEST(compose, test_a_rectangle_update_matches_a_full_rebuild)
{
	static uint32_t fresh[COMPOSE_COVER_WORDS(W, H)];
	struct compose_cover full;
	const struct compose_rect r = { .x = 30, .y = 3, .w = 40, .h = 4 };

	put(5, 1, 0xFF112233u); /* outside the rectangle, and it stays */
	compose_cover_all(&cover, overlay);

	/* what the renderer drew this frame, all of it inside `r` */
	for (uint32_t y = r.y; y < r.y + r.h; y++) {
		for (uint32_t x = r.x; x < r.x + 7u; x++) {
			put(x, y, 0xC0203040u);
		}
	}
	compose_cover_rect(&cover, overlay, &r);

	zassert_ok(compose_cover_init(&full, fresh, ARRAY_SIZE(fresh), W, H, STRIDE));
	compose_cover_all(&full, overlay);
	zassert_mem_equal(mask, fresh, sizeof(mask),
			  "the incremental map and the rebuilt one disagree");
	expect_same();
}

ZTEST(compose, test_a_rectangle_update_also_clears)
{
	static uint32_t fresh[COMPOSE_COVER_WORDS(W, H)];
	struct compose_cover full;
	const struct compose_rect r = { .x = 32, .y = 0, .w = 32, .h = H };

	for (uint32_t y = 0; y < H; y++) {
		put(33, y, 0xFF445566u);
	}
	compose_cover_all(&cover, overlay);
	zassert_true(compose_cover_px(&cover) > 0);

	/* The layer shrank: those pixels are transparent again, and the map has
	 * to forget them or the compositor would go on reading DDR for nothing.
	 */
	for (uint32_t y = 0; y < H; y++) {
		put(33, y, 0u);
	}
	compose_cover_rect(&cover, overlay, &r);
	zassert_equal(compose_cover_px(&cover), 0);

	zassert_ok(compose_cover_init(&full, fresh, ARRAY_SIZE(fresh), W, H, STRIDE));
	compose_cover_all(&full, overlay);
	zassert_mem_equal(mask, fresh, sizeof(mask));
	expect_same();
}

ZTEST(compose, test_a_rectangle_is_clipped_to_the_window)
{
	const struct compose_rect off = { .x = W + 10u, .y = 0, .w = 8, .h = 2 };
	const struct compose_rect over = { .x = W - 4u, .y = H - 2u, .w = 64, .h = 64 };

	put(W - 2u, H - 1u, 0xFF778899u);
	/* Neither of these may run off the end of the map. */
	compose_cover_rect(&cover, overlay, &off);
	compose_cover_rect(&cover, overlay, &over);
	/* 100 pixels is three whole segments and a fourth of four, and the
	 * pixel that was drawn is in that fourth one.
	 */
	zassert_equal(compose_cover_px(&cover), W % COMPOSE_SEG_PX);
	expect_same();
}

/*
 * A layer that looks like the real one: mostly empty, with scattered runs and
 * one large half-transparent area -- the READY pill, which is where the blend
 * arithmetic went wrong the first time (src/compose.c).
 */
ZTEST(compose, test_a_layer_shaped_like_the_real_one)
{
	uint32_t seed = 12345u;

	for (uint32_t y = 0; y < H; y++) {
		for (uint32_t x = 0; x < W; x++) {
			seed = seed * 1103515245u + 12345u;
			if ((seed >> 28) == 0u) {
				put(x, y, 0xFF000000u | (seed & 0xFFFFFFu));
			}
		}
	}
	for (uint32_t y = 6; y < 9; y++) {
		for (uint32_t x = 60; x < 90; x++) {
			put(x, y, 0x60301020u);
		}
	}
	compose_cover_all(&cover, overlay);
	zassert_true(compose_cover_px(&cover) <= W * H);
	expect_same();
}


/*
 * The map exists for speed, and every test above it would still pass if it
 * stopped saving any work at all -- a map with every bit set composites
 * perfectly correctly and scans the whole window, which is what the firmware
 * did before. So one test asserts selectivity, at the real geometry.
 *
 * The layer is synthetic and this is said plainly: it is the shape of the
 * cluster, not the cluster. What it pins is the property, not a number off
 * the board -- the measured layer covers 1.1% of its window
 * (board measurement, 2026-09-21), and a map that made a compositor look at more
 * than a fifth of the window for that would not be worth having.
 */
#define BIG_W 1024u
#define BIG_H 600u
#define BIG_STRIDE 1280u

static uint32_t big_overlay[BIG_STRIDE * BIG_H];
static uint32_t big_dst[BIG_STRIDE * BIG_H];
static uint32_t big_mask[COMPOSE_COVER_WORDS(BIG_W, BIG_H)];

static void big_put(uint32_t x, uint32_t y, uint32_t argb)
{
	if (x < BIG_W && y < BIG_H) {
		big_overlay[y * BIG_STRIDE + x] = argb;
	}
}

/* Counted from the overlay rather than from the calls that built it: an arc
 * drawn point by point writes some pixels more than once, and what the
 * compositor owes is the distinct ones.
 */
static uint32_t big_drawn(void)
{
	uint32_t n = 0;

	for (uint32_t y = 0; y < BIG_H; y++) {
		for (uint32_t x = 0; x < BIG_W; x++) {
			if ((big_overlay[y * BIG_STRIDE + x] >> 24) != 0u) {
				n++;
			}
		}
	}
	return n;
}

static uint32_t isqrt(uint32_t v)
{
	uint32_t r = 0;

	while ((r + 1u) * (r + 1u) <= v) {
		r++;
	}
	return r;
}

ZTEST(compose, test_the_map_is_worth_having_at_the_real_geometry)
{
	struct compose_cover c;
	uint32_t drawn, scan, written;

	memset(big_overlay, 0, sizeof(big_overlay));
	zassert_ok(compose_cover_init(&c, big_mask, ARRAY_SIZE(big_mask), BIG_W, BIG_H,
				      BIG_STRIDE));

	/* Two dial rings, three pixels thick: thin, long, and spread over most
	 * of the window, which is the hard case for a map whose unit is a run
	 * of pixels -- a ring puts a few lit pixels in a great many segments.
	 */
	for (uint32_t i = 0; i < 2u; i++) {
		const uint32_t cx = i == 0u ? 230u : 790u;
		const uint32_t cy = 300u;
		const uint32_t rr = 180u;

		for (uint32_t dx = 0; dx <= rr; dx++) {
			const uint32_t dy = isqrt(rr * rr - dx * dx);

			for (uint32_t t = 0; t < 3u; t++) {
				big_put(cx + dx, cy + dy - t, 0xFFE0E0E0u);
				big_put(cx - dx, cy + dy - t, 0xFFE0E0E0u);
				big_put(cx + dx, cy - dy + t, 0xFFE0E0E0u);
				big_put(cx - dx, cy - dy + t, 0xFFE0E0E0u);
			}
		}
	}
	/* The speed digits: three 60x90 blocks in the middle. */
	for (uint32_t n = 0; n < 3u; n++) {
		for (uint32_t y = 250u; y < 340u; y++) {
			for (uint32_t x = 460u + n * 70u; x < 520u + n * 70u; x++) {
				big_put(x, y, 0xFFFFFFFFu);
			}
		}
	}
	/* The READY pill: the one large half-transparent area. */
	for (uint32_t y = 440u; y < 480u; y++) {
		for (uint32_t x = 420u; x < 620u; x++) {
			big_put(x, y, 0x80304050u);
		}
	}
	drawn = big_drawn();

	compose_cover_all(&c, big_overlay);
	scan = compose_cover_px(&c);
	memset(big_dst, 0, sizeof(big_dst));
	written = compose_covered(big_dst, big_overlay, &c);

	/* Printed, not just asserted: the ratio is the whole reason the map
	 * exists, and a reader of the test log should see it without running
	 * anything.
	 */
	TC_PRINT("layer draws %u px of %u (%u.%02u%%); the map sends the compositor at %u "
		 "(%u.%02u%%)\n",
		 drawn, BIG_W * BIG_H, drawn * 100u / (BIG_W * BIG_H),
		 drawn * 10000u / (BIG_W * BIG_H) % 100u, scan,
		 scan * 100u / (BIG_W * BIG_H), scan * 10000u / (BIG_W * BIG_H) % 100u);

	zassert_equal(written, drawn, "wrote %u of the %u pixels drawn", written, drawn);
	zassert_true(scan >= written, "the map must cover everything that is drawn");
	zassert_true(scan < BIG_W * BIG_H / 5u,
		     "the map sends the compositor at %u of %u pixels: it has stopped "
		     "being selective", scan, BIG_W * BIG_H);

	/* And the incremental path must reach the same map, because that is
	 * the one that runs every frame.
	 */
	memset(big_mask, 0, sizeof(big_mask));
	for (uint32_t y = 0; y < BIG_H; y += 40u) {
		const struct compose_rect r = { .x = 0, .y = y, .w = BIG_W, .h = 40u };

		compose_cover_rect(&c, big_overlay, &r);
	}
	zassert_equal(compose_cover_px(&c), scan,
		      "rectangles covering the window must rebuild the same map");
}


/*
 * A row wider than 32 segments, which is where the map needs a second mask
 * word and the indexing stops being a single shift.
 *
 * This is not hypothetical geometry. The safety layer became the whole
 * 1280x800 panel in step 8, and 1280 is 40 segments -- so every row of the
 * shipping layer now takes two words, and every test above this one uses a
 * width that fits in one. A bug in the second word would have been invisible
 * here and obvious on the panel.
 */
#define WIDE_W 1280u
#define WIDE_H 16u
static uint32_t wide_overlay[WIDE_W * WIDE_H];
static uint32_t wide_dst[WIDE_W * WIDE_H];
static uint32_t wide_ref[WIDE_W * WIDE_H];
static uint32_t wide_mask[COMPOSE_COVER_WORDS(WIDE_W, WIDE_H)];

ZTEST(compose, test_a_row_that_needs_two_mask_words)
{
	struct compose_cover c;
	uint32_t px_map, px_scan;

	BUILD_ASSERT(WIDE_W / COMPOSE_SEG_PX > 32u,
		     "this case exists to cross the one-word boundary");
	memset(wide_overlay, 0, sizeof(wide_overlay));
	zassert_ok(compose_cover_init(&c, wide_mask, ARRAY_SIZE(wide_mask), WIDE_W, WIDE_H,
				      WIDE_W));

	/* One pixel in the first word's range, one in the second's, and one in
	 * the last segment of all -- the three places an off-by-one in the
	 * word index would drop or invent.
	 */
	wide_overlay[3u * WIDE_W + 10u] = 0xFF112233u;          /* segment 0 */
	wide_overlay[5u * WIDE_W + 1100u] = 0xFF445566u;        /* segment 34 */
	wide_overlay[7u * WIDE_W + WIDE_W - 1u] = 0x80304050u;  /* segment 39 */

	compose_cover_all(&c, wide_overlay);
	zassert_equal(compose_cover_px(&c), 3u * COMPOSE_SEG_PX,
		      "three segments, one of them past the first mask word");

	for (unsigned int i = 0; i < ARRAY_SIZE(wide_dst); i++) {
		wide_dst[i] = 0xFF000000u | (i * 2654435761u >> 8);
		wide_ref[i] = wide_dst[i];
	}
	px_map = compose_covered(wide_dst, wide_overlay, &c);
	px_scan = compose_frame(wide_ref, wide_ref, wide_overlay, WIDE_W, WIDE_H, WIDE_W);
	zassert_equal(px_map, px_scan);
	zassert_mem_equal(wide_dst, wide_ref, sizeof(wide_dst),
			  "the two-word walk and the full scan disagree");

	/* And an incremental update whose rectangle starts in the second word
	 * must not disturb the first.
	 */
	wide_overlay[3u * WIDE_W + 10u] = 0u;
	{
		const struct compose_rect r = { .x = 1024u, .y = 0, .w = 256u, .h = WIDE_H };

		compose_cover_rect(&c, wide_overlay, &r);
	}
	zassert_equal(compose_cover_px(&c), 3u * COMPOSE_SEG_PX,
		      "a rectangle in the second word must leave the first word alone");
}

/* The same, with a width that is not a whole number of segments, so the tail
 * correction in compose_cover_px() runs on a two-word row as well.
 */
ZTEST(compose, test_two_words_and_a_partial_last_segment)
{
	static uint32_t mask2[COMPOSE_COVER_WORDS(1290u, 4u)];
	static uint32_t ov[1290u * 4u];
	struct compose_cover c;

	memset(ov, 0, sizeof(ov));
	zassert_ok(compose_cover_init(&c, mask2, ARRAY_SIZE(mask2), 1290u, 4u, 1290u));

	ov[1u * 1290u + 1289u] = 0xFF778899u; /* the very last pixel */
	compose_cover_all(&c, ov);
	/* 1290 is 40 whole segments and a 41st of ten pixels. */
	zassert_equal(compose_cover_px(&c), 1290u % COMPOSE_SEG_PX);
}

ZTEST_SUITE(compose, NULL, NULL, setup, NULL, NULL);

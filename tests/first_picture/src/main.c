/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Which picture the panel shows first (platform/fw/src/first_picture.c).
 *
 * The rule under test: the backlight goes on exactly once, and only at a
 * vsync that finds a whole picture latched -- the safety layer in its
 * transparent form over a running application's frame, or, after the
 * deadline, the safety layer's own opaque form. Never the transparent layer
 * over nothing, and never the opaque layer before the deadline.
 */
#include <zephyr/ztest.h>

#include "first_picture.h"

#define DEADLINE 1500u

static struct first_picture fp;

static bool vsync(bool layer, bool opaque, bool app)
{
	const struct first_picture_latched l = {
		.layer = layer, .layer_opaque = opaque, .app_picture = app,
	};

	return first_picture_latch(&fp, &l);
}

static void before(void *f)
{
	ARG_UNUSED(f);
	first_picture_init(&fp, DEADLINE);
}

ZTEST(first_picture, test_dark_until_the_application_frame_is_latched)
{
	zassert_equal(fp.state, FIRST_PICTURE_WAIT);
	zassert_true(first_picture_layer_alive(&fp, false), "the layer is rendered transparent ahead");
	/* nothing rendered yet; then the transparent layer alone, for 600 ms */
	zassert_false(vsync(false, false, false));
	for (uint32_t t = 100; t < 660; t += 17) {
		zassert_false(first_picture_deadline(&fp, t, false));
		zassert_false(vsync(true, false, false), "lit over nothing at %u ms", t);
	}
	/* the application's frame is latched: this vsync lights the composite */
	zassert_true(vsync(true, false, true));
	zassert_true(first_picture_lit(&fp));
	zassert_equal(fp.kind, FIRST_PICTURE_COMPOSITE);
	/* once */
	zassert_false(vsync(true, false, true));
	zassert_false(first_picture_deadline(&fp, DEADLINE + 1, false));
	zassert_equal(fp.kind, FIRST_PICTURE_COMPOSITE);
}

ZTEST(first_picture, test_an_application_frame_without_the_layer_is_not_a_picture)
{
	/* the plane is latched before any safety buffer was flipped */
	zassert_false(vsync(false, false, true));
	zassert_equal(fp.state, FIRST_PICTURE_WAIT);
	zassert_true(vsync(true, false, true));
}

ZTEST(first_picture, test_fallback_lights_the_opaque_layer_only)
{
	zassert_false(first_picture_deadline(&fp, DEADLINE - 1, false));
	zassert_true(first_picture_layer_alive(&fp, false));
	zassert_true(first_picture_deadline(&fp, DEADLINE, false), "the deadline gives up waiting");
	zassert_equal(fp.state, FIRST_PICTURE_FALLBACK);
	zassert_false(first_picture_deadline(&fp, DEADLINE + 10, false), "it gives up once");
	zassert_false(first_picture_layer_alive(&fp, false), "the layer goes opaque");
	/* the transparent buffer is still the latched one while the opaque
	 * frame is drawn: dark */
	zassert_false(vsync(true, false, false));
	/* an application frame that arrives now does not light the panel
	 * under a layer that is about to turn opaque */
	zassert_false(vsync(true, false, true));
	zassert_true(vsync(true, true, false));
	zassert_equal(fp.kind, FIRST_PICTURE_OWN);
	zassert_true(first_picture_lit(&fp));
	/* lit: the layer follows the application from here on */
	zassert_true(first_picture_layer_alive(&fp, true));
	zassert_false(first_picture_layer_alive(&fp, false));
}

ZTEST(first_picture, test_a_picture_that_is_there_at_the_deadline_is_kept)
{
	/* the main thread sees the application's picture when the deadline
	 * comes: no fallback, the next vsync lights the composite */
	zassert_false(first_picture_deadline(&fp, DEADLINE, true));
	zassert_equal(fp.state, FIRST_PICTURE_WAIT);
	zassert_true(vsync(true, false, true));
	zassert_equal(fp.kind, FIRST_PICTURE_COMPOSITE);
}

ZTEST(first_picture, test_the_opaque_layer_never_lights_before_the_deadline)
{
	/* cannot happen while waiting (the layer is rendered transparent),
	 * and must not light the panel if it did */
	zassert_false(vsync(true, true, false));
	zassert_false(vsync(true, true, true));
	zassert_equal(fp.state, FIRST_PICTURE_WAIT);
}

ZTEST(first_picture, test_deadline_zero_is_lit_from_the_start)
{
	first_picture_init(&fp, 0);
	zassert_true(first_picture_lit(&fp));
	zassert_equal(fp.kind, FIRST_PICTURE_NONE);
	zassert_false(vsync(true, false, true), "nothing to switch on");
	zassert_false(first_picture_deadline(&fp, 5000, false));
	zassert_false(first_picture_layer_alive(&fp, false));
}

ZTEST_SUITE(first_picture, NULL, NULL, before, NULL, NULL);

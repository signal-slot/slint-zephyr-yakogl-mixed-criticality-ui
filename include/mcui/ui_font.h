/* SPDX-License-Identifier: Apache-2.0
 *
 * Anti-aliased bitmap fonts generated from TrueType at build time
 * (sdk/tools/fontgen.py) and the blending primitives that draw them.
 */
#ifndef MCUI_UI_FONT_H_
#define MCUI_UI_FONT_H_
#include <stdint.h>
#include <stddef.h>

struct ui_glyph {
	int16_t advance_q2;  /* horizontal advance in 1/4 px */
	int8_t bearing_x;    /* ink box left relative to the pen */
	int8_t bearing_y;    /* ink box top relative to the line top (ascent line) */
	uint8_t w, h;        /* ink box size */
	uint32_t offset;     /* into bitmap */
};

struct ui_font {
	uint16_t px, ascent, descent;
	const struct ui_glyph *glyphs; /* ASCII 32..126 */
	const uint8_t *bitmap;         /* 8-bit coverage */
};

/* faces generated into font_sans.h (defined once in lib/platform_core/ui_fonts.c) */
extern const struct ui_font ui_font_small;  /* Noto Sans Regular 16 px */
extern const struct ui_font ui_font_label;  /* Noto Sans SemiBold 20 px */
extern const struct ui_font ui_font_medium; /* Noto Sans SemiBold 30 px */
extern const struct ui_font ui_font_big;    /* Noto Sans SemiBold 48 px */
/* display faces generated into font_display.h (lib/platform_core/ui_fonts_display.c,
 * platform core only -- not linked into application packages)
 */
extern const struct ui_font ui_font_speed;  /* Noto Sans Light 108 px, digits */
extern const struct ui_font ui_font_vital;  /* Noto Sans Medium 72 px, digits */
extern const struct ui_font ui_font_gear;   /* Noto Sans Light 34 px, R N D P 1-6 */

#endif

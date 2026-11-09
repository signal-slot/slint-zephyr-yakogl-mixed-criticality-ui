/* SPDX-License-Identifier: Apache-2.0
 *
 * Small integer-only 2D toolkit shared by the R5F safety layer and the
 * application SDK: alpha-blended fills, rounded rectangles and anti-aliased
 * text from the build-time glyph tables.  Targets are non-premultiplied
 * ARGB8888 (the DSS overlay plane) or RGB565 (application surfaces).
 */
#ifndef MCUI_UI_DRAW_H_
#define MCUI_UI_DRAW_H_
#include <stdint.h>
#include <stdbool.h>
#include <mcui/ui_font.h>

#define UI_ARGB(a, r, g, b) (((uint32_t)(a) << 24) | ((uint32_t)(r) << 16) | ((uint32_t)(g) << 8) | (uint32_t)(b))
#define UI_RGB565(r, g, b)  ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))

struct ui_argb {
	uint32_t *px;
	int w, h, stride_px;
};

struct ui_rgb565 {
	uint16_t *px;
	int w, h, stride_px;
};

/* ARGB8888 targets */
void ui_argb_fill(const struct ui_argb *d, int x, int y, int w, int h, uint32_t argb);       /* overwrite */
void ui_argb_blend_rect(const struct ui_argb *d, int x, int y, int w, int h, uint32_t argb); /* source over */
void ui_argb_round_rect(const struct ui_argb *d, int x, int y, int w, int h, int r, uint32_t argb);
void ui_argb_hgradient(const struct ui_argb *d, int x, int y, int w, int h, uint32_t top, uint32_t bottom);
int ui_argb_text(const struct ui_argb *d, const struct ui_font *f, int x, int y, uint32_t argb, const char *s);

/* RGB565 targets (opaque surfaces: the alpha of `argb` is the blend weight) */
void ui_rgb565_blend_rect(const struct ui_rgb565 *d, int x, int y, int w, int h, uint32_t argb);
void ui_rgb565_round_rect(const struct ui_rgb565 *d, int x, int y, int w, int h, int r, uint32_t argb);
int ui_rgb565_text(const struct ui_rgb565 *d, const struct ui_font *f, int x, int y, uint32_t argb, const char *s);

/* text metrics: width in pixels; y in the text calls is the top of the line box */
/* Anti-aliased geometry.  Angles in degrees, 0 at 12 o'clock, clockwise; the
 * stroke is centred on radius r with width `thick` and coloured c0 -> c1 along
 * the sweep (pass the same colour twice for a flat stroke).  A 360 degree
 * sweep with thick == 2 * r is a filled disc.  Float maths without libm so the
 * same code links into the application packages (llext).
 */
void ui_argb_arc(const struct ui_argb *d, float cx, float cy, float r, float thick, float a0, float a1,
		 uint32_t c0, uint32_t c1);
void ui_rgb565_arc(const struct ui_rgb565 *d, float cx, float cy, float r, float thick, float a0,
		   float a1, uint32_t c0, uint32_t c1);
/* Same arc (gradient still spans a0..a1) but only the pixels within the angular
 * window clip0..clip1 are touched, with a hard cut at the window edges: for
 * redrawing just the part of a gauge that changed.
 */
void ui_argb_arc_clip(const struct ui_argb *d, float cx, float cy, float r, float thick, float a0, float a1,
		      uint32_t c0, uint32_t c1, float clip0, float clip1);
void ui_rgb565_arc_clip(const struct ui_rgb565 *d, float cx, float cy, float r, float thick, float a0,
			float a1, uint32_t c0, uint32_t c1, float clip0, float clip1);
void ui_argb_line_aa(const struct ui_argb *d, float x0, float y0, float x1, float y1, float width,
		     uint32_t argb);
void ui_rgb565_line_aa(const struct ui_rgb565 *d, float x0, float y0, float x1, float y1, float width,
		       uint32_t argb);
/* text with its horizontal centre at cx */
int ui_argb_text_c(const struct ui_argb *d, const struct ui_font *f, int cx, int y, uint32_t argb, const char *s);
int ui_rgb565_text_c(const struct ui_rgb565 *d, const struct ui_font *f, int cx, int y, uint32_t argb, const char *s);
/* text with its right edge at rx */
int ui_argb_text_r(const struct ui_argb *d, const struct ui_font *f, int rx, int y, uint32_t argb, const char *s);
int ui_rgb565_text_r(const struct ui_rgb565 *d, const struct ui_font *f, int rx, int y, uint32_t argb, const char *s);
/* alpha-composite an ARGB8888 image (row-major, w*h) onto the surface at (x,y) */
void ui_rgb565_blit_argb(const struct ui_rgb565 *d, int x, int y, int w, int h, const uint32_t *argb);
void ui_argb_blit_argb(const struct ui_argb *d, int x, int y, int w, int h, const uint32_t *argb);
int ui_text_width(const struct ui_font *f, const char *s);
static inline int ui_text_height(const struct ui_font *f) { return f->ascent + f->descent; }

#endif

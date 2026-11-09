/* SPDX-License-Identifier: Apache-2.0 */
#include <mcui/ui_draw.h>

/* non-premultiplied "source over" of (rgb, sa) onto d */
static inline uint32_t over(uint32_t d, uint32_t rgb, unsigned int sa)
{
	unsigned int da = d >> 24;

	if (sa == 0) {
		return d;
	}
	if (sa >= 255 || da == 0) {
		return ((uint32_t)sa << 24) | (rgb & 0xffffff);
	}
	unsigned int inv = 255 - sa;
	unsigned int oa = sa + (da * inv + 127) / 255;
	uint32_t out = (uint32_t)oa << 24;

	for (int sh = 0; sh < 24; sh += 8) {
		unsigned int cs = (rgb >> sh) & 0xff, cd = (d >> sh) & 0xff;
		unsigned int num = cs * sa * 255 + cd * da * inv;

		out |= (uint32_t)((num + oa * 127) / (oa * 255)) << sh;
	}
	return out;
}

static inline uint16_t lerp565(uint16_t d, uint32_t rgb, unsigned int a)
{
	if (a == 0) {
		return d;
	}
	if (a >= 255) {
		return UI_RGB565((rgb >> 16) & 0xff, (rgb >> 8) & 0xff, rgb & 0xff);
	}
	unsigned int dr = ((d >> 11) & 0x1f) << 3, dg = ((d >> 5) & 0x3f) << 2, db = (d & 0x1f) << 3;
	unsigned int sr = (rgb >> 16) & 0xff, sg = (rgb >> 8) & 0xff, sb = rgb & 0xff;
	/* x / 255 == (x + 128) * 257 >> 16 for 0 <= x <= 65025: no division */
	unsigned int r = ((sr * a + dr * (255 - a)) + 128) * 257 >> 16;
	unsigned int g = ((sg * a + dg * (255 - a)) + 128) * 257 >> 16;
	unsigned int b = ((sb * a + db * (255 - a)) + 128) * 257 >> 16;

	return UI_RGB565(r, g, b);
}

static inline bool clip(int *x, int *y, int *w, int *h, int cw, int ch)
{
	int x1 = *x + *w, y1 = *y + *h;

	if (*x < 0) {
		*x = 0;
	}
	if (*y < 0) {
		*y = 0;
	}
	if (x1 > cw) {
		x1 = cw;
	}
	if (y1 > ch) {
		y1 = ch;
	}
	*w = x1 - *x;
	*h = y1 - *y;
	return *w > 0 && *h > 0;
}

void ui_argb_fill(const struct ui_argb *d, int x, int y, int w, int h, uint32_t argb)
{
	if (!clip(&x, &y, &w, &h, d->w, d->h)) {
		return;
	}
	for (int yy = y; yy < y + h; yy++) {
		uint32_t *row = d->px + (size_t)yy * d->stride_px + x;

		for (int xx = 0; xx < w; xx++) {
			row[xx] = argb;
		}
	}
}

void ui_argb_blend_rect(const struct ui_argb *d, int x, int y, int w, int h, uint32_t argb)
{
	unsigned int a = argb >> 24;

	if (!clip(&x, &y, &w, &h, d->w, d->h)) {
		return;
	}
	for (int yy = y; yy < y + h; yy++) {
		uint32_t *row = d->px + (size_t)yy * d->stride_px + x;

		for (int xx = 0; xx < w; xx++) {
			row[xx] = over(row[xx], argb, a);
		}
	}
}

void ui_argb_hgradient(const struct ui_argb *d, int x, int y, int w, int h, uint32_t top, uint32_t bottom)
{
	int rows = h;

	if (!clip(&x, &y, &w, &h, d->w, d->h) || rows <= 1) {
		return;
	}
	for (int yy = y; yy < y + h; yy++) {
		uint32_t c = 0;

		for (int sh = 0; sh < 32; sh += 8) {
			unsigned int t = (top >> sh) & 0xff, b = (bottom >> sh) & 0xff;

			c |= (uint32_t)((t * (rows - 1 - yy) + b * yy) / (rows - 1)) << sh;
		}
		uint32_t *row = d->px + (size_t)yy * d->stride_px + x;

		for (int xx = 0; xx < w; xx++) {
			row[xx] = c;
		}
	}
}

/* coverage (0..4) of a pixel against a rounded rectangle, 2x2 subsamples in the corners */
static inline unsigned int rr_cov(int px, int py, int x, int y, int w, int h, int r)
{
	int cx, cy;

	if (px >= x + r && px < x + w - r) {
		return 4;
	}
	if (py >= y + r && py < y + h - r) {
		return 4;
	}
	cx = px < x + r ? x + r : x + w - r;
	cy = py < y + r ? y + r : y + h - r;
	/* circle of radius r around (cx, cy) in the same integer pixel space; centre of subsample k */
	unsigned int cov = 0;

	for (int k = 0; k < 4; k++) {
		int sx4 = px * 4 + 1 + (k & 1) * 2 - cx * 4;   /* quarter pixels, sample at .25 / .75 */
		int sy4 = py * 4 + 1 + (k >> 1) * 2 - cy * 4;

		if (sx4 * sx4 + sy4 * sy4 <= (r * 4) * (r * 4)) {
			cov++;
		}
	}
	return cov;
}

void ui_argb_round_rect(const struct ui_argb *d, int x, int y, int w, int h, int r, uint32_t argb)
{
	int cx = x, cy = y, cw = w, ch = h;
	unsigned int a = argb >> 24;

	if (r * 2 > w || r * 2 > h) {
		r = (w < h ? w : h) / 2;
	}
	if (!clip(&cx, &cy, &cw, &ch, d->w, d->h)) {
		return;
	}
	for (int yy = cy; yy < cy + ch; yy++) {
		uint32_t *row = d->px + (size_t)yy * d->stride_px;

		for (int xx = cx; xx < cx + cw; xx++) {
			unsigned int cov = rr_cov(xx, yy, x, y, w, h, r);

			if (cov) {
				row[xx] = over(row[xx], argb, (a * cov + 2) / 4);
			}
		}
	}
}

void ui_rgb565_blend_rect(const struct ui_rgb565 *d, int x, int y, int w, int h, uint32_t argb)
{
	unsigned int a = argb >> 24;

	if (!clip(&x, &y, &w, &h, d->w, d->h)) {
		return;
	}
	for (int yy = y; yy < y + h; yy++) {
		uint16_t *row = d->px + (size_t)yy * d->stride_px + x;

		for (int xx = 0; xx < w; xx++) {
			row[xx] = lerp565(row[xx], argb, a);
		}
	}
}

void ui_rgb565_round_rect(const struct ui_rgb565 *d, int x, int y, int w, int h, int r, uint32_t argb)
{
	int cx = x, cy = y, cw = w, ch = h;
	unsigned int a = argb >> 24;

	if (r * 2 > w || r * 2 > h) {
		r = (w < h ? w : h) / 2;
	}
	if (!clip(&cx, &cy, &cw, &ch, d->w, d->h)) {
		return;
	}
	for (int yy = cy; yy < cy + ch; yy++) {
		uint16_t *row = d->px + (size_t)yy * d->stride_px;

		for (int xx = cx; xx < cx + cw; xx++) {
			unsigned int cov = rr_cov(xx, yy, x, y, w, h, r);

			if (cov) {
				row[xx] = lerp565(row[xx], argb, (a * cov + 2) / 4);
			}
		}
	}
}

int ui_text_width(const struct ui_font *f, const char *s)
{
	int q2 = 0;

	for (; *s; s++) {
		unsigned char c = (unsigned char)*s;

		if (c < 32 || c > 126) {
			c = '?';
		}
		q2 += f->glyphs[c - 32].advance_q2;
	}
	return (q2 + 2) / 4;
}

#define GLYPH_LOOP(PUT)                                                                            \
	unsigned int a = argb >> 24;                                                               \
	int pen_q2 = x * 4;                                                                        \
	for (; *s; s++) {                                                                          \
		unsigned char c = (unsigned char)*s;                                               \
		if (c < 32 || c > 126) {                                                           \
			c = '?';                                                                   \
		}                                                                                  \
		const struct ui_glyph *g = &f->glyphs[c - 32];                                     \
		int gx = pen_q2 / 4 + g->bearing_x, gy = y + g->bearing_y;                         \
		const uint8_t *bm = f->bitmap + g->offset;                                         \
		for (int j = 0; j < g->h; j++) {                                                   \
			int py = gy + j;                                                           \
			if (py < 0 || py >= d->h) {                                                \
				continue;                                                          \
			}                                                                          \
			for (int i = 0; i < g->w; i++) {                                           \
				int px = gx + i;                                                   \
				unsigned int cov = bm[j * g->w + i];                               \
				if (px < 0 || px >= d->w || cov == 0) {                            \
					continue;                                                  \
				}                                                                  \
				unsigned int pa = (cov * a + 127) / 255;                           \
				PUT;                                                               \
			}                                                                          \
		}                                                                                  \
		pen_q2 += g->advance_q2;                                                           \
	}                                                                                          \
	return pen_q2 / 4;

int ui_argb_text(const struct ui_argb *d, const struct ui_font *f, int x, int y, uint32_t argb, const char *s)
{
	GLYPH_LOOP({
		uint32_t *pp = d->px + (size_t)py * d->stride_px + px;
		*pp = over(*pp, argb, pa);
	})
}

int ui_rgb565_text(const struct ui_rgb565 *d, const struct ui_font *f, int x, int y, uint32_t argb, const char *s)
{
	GLYPH_LOOP({
		uint16_t *pp = d->px + (size_t)py * d->stride_px + px;
		*pp = lerp565(*pp, argb, pa);
	})
}

/* ---- anti-aliased geometry ------------------------------------------------
 * No libm: the application packages are llext objects that can only resolve
 * kernel-exported symbols, so sqrt/atan are done here (rsqrt bit trick + three
 * Newton steps, odd polynomial atan; both far below a quarter pixel of error).
 */
static inline float fsqrt_(float x)
{
	if (x <= 0.0f) {
		return 0.0f;
	}
	union { float f; uint32_t i; } u = { x };

	u.i = 0x5f3759dfu - (u.i >> 1);
	float y = u.f;

	y = y * (1.5f - 0.5f * x * y * y);
	y = y * (1.5f - 0.5f * x * y * y);
	y = y * (1.5f - 0.5f * x * y * y);
	return x * y;
}

static inline float fatan_(float z) /* |z| <= 1 */
{
	float z2 = z * z;

	return z * (0.99997726f + z2 * (-0.33262347f + z2 * (0.19354346f + z2 * (-0.11643287f +
		    z2 * (0.05265332f + z2 * -0.01172120f)))));
}

/* 0..360 degrees, 0 at 12 o'clock, clockwise */
static inline float ang_deg_(float dx, float dy)
{
	float ax = dx < 0 ? -dx : dx, ay = dy < 0 ? -dy : dy;
	float a; /* atan2(|dx|, |dy|) in radians: angle from the vertical */

	if (ax <= ay) {
		a = ay > 0 ? fatan_(ax / ay) : 0.0f;
	} else {
		a = 1.57079633f - fatan_(ay / ax);
	}
	a *= 57.2957795f;
	if (dy > 0) {          /* below the centre */
		a = 180.0f - a;
	}
	if (dx < 0) {          /* left half */
		a = 360.0f - a;
	}
	return a >= 360.0f ? a - 360.0f : a;
}

/* sin of an angle in degrees (0 at 12 o'clock is irrelevant here: plain sine) */
static inline float fsin_deg_(float a)
{
	while (a < 0.0f) {
		a += 360.0f;
	}
	while (a >= 360.0f) {
		a -= 360.0f;
	}
	float x = a * 0.0174533f, sign = 1.0f;

	if (x > 3.14159265f) {
		x -= 3.14159265f;
		sign = -1.0f;
	}
	/* Bhaskara I, max error 0.0016 */
	float num = 16.0f * x * (3.14159265f - x), den = 49.348022f - 4.0f * x * (3.14159265f - x);

	return sign * num / den;
}

static inline float clamp01_(float v)
{
	return v < 0.0f ? 0.0f : (v > 1.0f ? 1.0f : v);
}

static inline float fmin_(float a, float b)
{
	return a < b ? a : b;
}

static inline int ifloor_(float v)
{
	int i = (int)v;

	return (float)i > v ? i - 1 : i;
}

static inline uint32_t lerp_argb_(uint32_t c0, uint32_t c1, float t)
{
	uint32_t out = 0;

	for (int sh = 0; sh < 32; sh += 8) {
		float a = (float)((c0 >> sh) & 0xff), b = (float)((c1 >> sh) & 0xff);

		out |= (uint32_t)(int)(a + (b - a) * t + 0.5f) << sh;
	}
	return out;
}

/* Visit every pixel of the stroke with pa = alpha * coverage and c = colour. */
#define ARC_LOOP(PUT)                                                                              \
	float sweep = a1 - a0;                                                                     \
	if (sweep <= 0.0f || thick <= 0.0f || r <= 0.0f) {                                         \
		return;                                                                            \
	}                                                                                          \
	if (sweep > 360.0f) {                                                                      \
		sweep = 360.0f;                                                                    \
	}                                                                                          \
	float ri = r - thick * 0.5f, ro = r + thick * 0.5f;                                        \
	float ro2 = (ro + 1.0f) * (ro + 1.0f);                                                     \
	float rin = ri - 1.0f, rin2 = rin > 0.0f ? rin * rin : -1.0f;                              \
	/* squared radii of the fully covered band: no square root needed inside it */            \
	float full_i2 = ri + 0.5f > 0.0f ? (ri + 0.5f) * (ri + 0.5f) : 0.0f;                       \
	float full_o2 = (ro - 0.5f) * (ro - 0.5f);                                                 \
	float kdeg = r * 0.0174533f; /* px per degree at the band centre */                        \
	/* unit vectors of the two end rays (x right, y down) and the gradient LUT: the      \
	 * exact angle is only computed for pixels within 1.5 px of an end ray or when     \
	 * the colour varies along the sweep; everything else is classified with two      \
	 * cross products                                                                  \
	 */                                                                                        \
	float sx = fsin_deg_(a0), sy = -fsin_deg_(a0 + 90.0f);                                     \
	float ex = fsin_deg_(a1), ey = -fsin_deg_(a1 + 90.0f);                                     \
	bool grad = c0 != c1;                                                                      \
	uint32_t lut[33];                                                                          \
	if (grad) {                                                                                \
		for (int i = 0; i <= 32; i++) {                                                    \
			lut[i] = lerp_argb_(c0, c1, (float)i / 32.0f);                             \
		}                                                                                  \
	}                                                                                          \
	/* only the rows/columns the drawn window can touch: its two ends (inner and       \
	 * outer radius) plus any axis crossing inside it                                  \
	 */                                                                                        \
	float w0 = clip0 > a0 ? clip0 : a0, w1 = clip1 < a1 ? clip1 : a1;                          \
	float bx0 = cx, bx1 = cx, by0 = cy, by1 = cy;                                              \
	if (ri > 1.0f && sweep < 360.0f) {                                                         \
		bx0 = bx1 = cx + (ro + 1.0f) * fsin_deg_(w0);                                      \
		by0 = by1 = cy - (ro + 1.0f) * fsin_deg_(w0 + 90.0f);                              \
	}                                                                                          \
	{                                                                                          \
		float cand[12][2];                                                                 \
		int nc = 0;                                                                        \
		float rr[2] = { rin > 0.0f ? rin : 0.0f, ro + 1.0f };                              \
		for (int k = 0; k < 2; k++) {                                                      \
			cand[nc][0] = cx + rr[k] * fsin_deg_(w0);                                  \
			cand[nc++][1] = cy - rr[k] * fsin_deg_(w0 + 90.0f);                        \
			cand[nc][0] = cx + rr[k] * fsin_deg_(w1);                                  \
			cand[nc++][1] = cy - rr[k] * fsin_deg_(w1 + 90.0f);                        \
		}                                                                                  \
		for (float ax = -720.0f; ax <= 720.0f; ax += 90.0f) {                              \
			if (ax > w0 && ax < w1) {                                                  \
				cand[nc][0] = cx + (ro + 1.0f) * fsin_deg_(ax);                    \
				cand[nc++][1] = cy - (ro + 1.0f) * fsin_deg_(ax + 90.0f);          \
				if (nc >= 12) {                                                    \
					break;                                                     \
				}                                                                  \
			}                                                                          \
		}                                                                                  \
		if (sweep >= 360.0f || ri <= 1.0f) {                                               \
			nc = 0; /* full ring or disc: the whole circle */                          \
			bx0 = cx - ro - 1.0f; bx1 = cx + ro + 1.0f;                                \
			by0 = cy - ro - 1.0f; by1 = cy + ro + 1.0f;                                \
		}                                                                                  \
		for (int k = 0; k < nc; k++) {                                                     \
			bx0 = fmin_(bx0, cand[k][0]); bx1 = -fmin_(-bx1, -cand[k][0]);              \
			by0 = fmin_(by0, cand[k][1]); by1 = -fmin_(-by1, -cand[k][1]);              \
		}                                                                                  \
	}                                                                                          \
	int y0 = ifloor_(by0 - 2.0f), y1 = ifloor_(by1 + 3.0f);                                    \
	int bxa = ifloor_(bx0 - 2.0f), bxb = ifloor_(bx1 + 3.0f);                                  \
	/* clip window end vectors (hard cut, no AA: callers redraw whole windows) */              \
	bool clipped = clip0 > a0 || clip1 < a1;                                                   \
	float csx = fsin_deg_(w0), csy = -fsin_deg_(w0 + 90.0f);                                   \
	float cex = fsin_deg_(w1), cey = -fsin_deg_(w1 + 90.0f);                                   \
	float cwin = w1 - w0;                                                                      \
	for (int py = y0; py <= y1; py++) {                                                        \
		if (py < 0 || py >= d->h) {                                                        \
			continue;                                                                  \
		}                                                                                  \
		float dy = (float)py + 0.5f - cy, dy2 = dy * dy;                                   \
		if (dy2 >= ro2) {                                                                  \
			continue;                                                                  \
		}                                                                                  \
		float half = fsqrt_(ro2 - dy2);                                                    \
		float hole = (rin2 > 0.0f && dy2 < rin2) ? fsqrt_(rin2 - dy2) : -1.0f;             \
		int x0 = ifloor_(cx - half), x1 = ifloor_(cx + half + 1.0f);                       \
		if (x0 < bxa) {                                                                    \
			x0 = bxa;                                                                  \
		}                                                                                  \
		if (x1 > bxb) {                                                                    \
			x1 = bxb;                                                                  \
		}                                                                                  \
		for (int px = x0; px <= x1; px++) {                                                \
			if (px < 0 || px >= d->w) {                                                \
				continue;                                                          \
			}                                                                          \
			if (clipped) {                                                             \
				float vx = (float)px + 0.5f - cx, vy = dy;                         \
				float c1_ = csx * vy - csy * vx, c2_ = vx * cey - vy * cex;        \
				bool in = cwin <= 180.0f ? (c1_ >= 0.0f && c2_ >= 0.0f)            \
							  : !(c1_ <= 0.0f && c2_ <= 0.0f);         \
				if (!in) {                                                         \
					continue;                                                  \
				}                                                                  \
			}                                                                          \
			float dx = (float)px + 0.5f - cx;                                          \
			if (hole > 0.0f && dx > -hole && dx < hole) {                              \
				/* jump to the last pixel inside the hole; the loop's ++ lands   \
				 * on the first one outside (dx >= hole), never moving backwards  \
				 */                                                                \
				int nx = ifloor_(cx + hole - 0.5f);                                \
				px = nx > px ? nx : px;                                            \
				continue;                                                          \
			}                                                                          \
			float d2 = dx * dx + dy2, cov;                                             \
			if (d2 >= full_i2 && d2 <= full_o2) {                                      \
				cov = 1.0f;                                                        \
			} else {                                                                   \
				float dist = fsqrt_(d2);                                           \
				cov = clamp01_(fmin_(dist - ri + 0.5f, ro + 0.5f - dist));         \
				if (cov <= 0.0f) {                                                 \
					continue;                                                  \
				}                                                                  \
			}                                                                          \
			if (sweep >= 360.0f && !grad) {                                            \
				unsigned int pa = (unsigned int)((float)(c0 >> 24) * cov + 0.5f);  \
				uint32_t c = c0;                                                   \
				if (pa) {                                                          \
					PUT;                                                       \
				}                                                                  \
				continue;                                                          \
			}                                                                          \
			if (sweep < 360.0f) {                                                      \
				float cs = sx * dy - sy * dx, ce = dx * ey - dy * ex;              \
				bool near_s = (cs < 1.5f && cs > -1.5f) && dx * sx + dy * sy > 0;  \
				bool near_e = (ce < 1.5f && ce > -1.5f) && dx * ex + dy * ey > 0;  \
				if (!near_s && !near_e) {                                          \
					bool inside = sweep <= 180.0f ? (cs >= 0.0f && ce >= 0.0f)  \
								      : !(cs <= 0.0f && ce <= 0.0f); \
					if (!inside) {                                             \
						continue; /* outside the sweep: no angle needed */ \
					}                                                          \
					if (!grad) {                                               \
						unsigned int pa = (unsigned int)((float)(c0 >> 24) * cov + 0.5f); \
						uint32_t c = c0;                                   \
						if (pa) {                                          \
							PUT;                                       \
						}                                                  \
						continue;                                          \
					}                                                          \
				}                                                                  \
			}                                                                          \
			float rel = ang_deg_(dx, dy) - a0, t;                                      \
			while (rel < 0.0f) {                                                       \
				rel += 360.0f;                                                     \
			}                                                                          \
			while (rel >= 360.0f) {                                                    \
				rel -= 360.0f;                                                     \
			}                                                                          \
			if (sweep < 360.0f) {                                                      \
				float edge = rel <= sweep ? fmin_(rel, sweep - rel)                \
							  : -fmin_(rel - sweep, 360.0f - rel);     \
				cov *= clamp01_(edge * kdeg + 0.5f);                               \
				if (cov <= 0.0f) {                                                 \
					continue;                                                  \
				}                                                                  \
				t = clamp01_(rel / sweep);                                         \
			} else {                                                                   \
				t = rel / 360.0f;                                                  \
			}                                                                          \
			uint32_t c = grad ? lut[(int)(t * 32.0f + 0.5f)] : c0;                    \
			unsigned int pa = (unsigned int)((float)(c >> 24) * cov + 0.5f);           \
			if (pa == 0) {                                                             \
				continue;                                                          \
			}                                                                          \
			PUT;                                                                       \
		}                                                                                  \
	}

void ui_argb_arc_clip(const struct ui_argb *d, float cx, float cy, float r, float thick, float a0, float a1,
		      uint32_t c0, uint32_t c1, float clip0, float clip1)
{
	ARC_LOOP({
		uint32_t *pp = d->px + (size_t)py * d->stride_px + px;
		*pp = over(*pp, c, pa);
	})
}

void ui_rgb565_arc_clip(const struct ui_rgb565 *d, float cx, float cy, float r, float thick, float a0,
			float a1, uint32_t c0, uint32_t c1, float clip0, float clip1)
{
	ARC_LOOP({
		uint16_t *pp = d->px + (size_t)py * d->stride_px + px;
		*pp = lerp565(*pp, c, pa);
	})
}

void ui_argb_arc(const struct ui_argb *d, float cx, float cy, float r, float thick, float a0, float a1,
		 uint32_t c0, uint32_t c1)
{
	ui_argb_arc_clip(d, cx, cy, r, thick, a0, a1, c0, c1, a0, a1);
}

void ui_rgb565_arc(const struct ui_rgb565 *d, float cx, float cy, float r, float thick, float a0,
		   float a1, uint32_t c0, uint32_t c1)
{
	ui_rgb565_arc_clip(d, cx, cy, r, thick, a0, a1, c0, c1, a0, a1);
}

#define LINE_LOOP(PUT)                                                                             \
	unsigned int a = argb >> 24;                                                               \
	float hw = width * 0.5f;                                                                   \
	float vx = x1 - x0, vy = y1 - y0, len2 = vx * vx + vy * vy;                                \
	int px0 = ifloor_(fmin_(x0, x1) - hw - 1.0f), px1 = ifloor_(-fmin_(-x0, -x1) + hw + 2.0f); \
	int py0 = ifloor_(fmin_(y0, y1) - hw - 1.0f), py1 = ifloor_(-fmin_(-y0, -y1) + hw + 2.0f); \
	for (int py = py0; py <= py1; py++) {                                                      \
		if (py < 0 || py >= d->h) {                                                        \
			continue;                                                                  \
		}                                                                                  \
		for (int px = px0; px <= px1; px++) {                                              \
			if (px < 0 || px >= d->w) {                                                \
				continue;                                                          \
			}                                                                          \
			float qx = (float)px + 0.5f - x0, qy = (float)py + 0.5f - y0;              \
			float t = len2 > 0.0f ? clamp01_((qx * vx + qy * vy) / len2) : 0.0f;       \
			float ex = qx - t * vx, ey = qy - t * vy;                                  \
			float cov = clamp01_(hw + 0.5f - fsqrt_(ex * ex + ey * ey));               \
			unsigned int pa = (unsigned int)((float)a * cov + 0.5f);                   \
			if (pa == 0) {                                                             \
				continue;                                                          \
			}                                                                          \
			PUT;                                                                       \
		}                                                                                  \
	}

void ui_argb_line_aa(const struct ui_argb *d, float x0, float y0, float x1, float y1, float width,
		     uint32_t argb)
{
	LINE_LOOP({
		uint32_t *pp = d->px + (size_t)py * d->stride_px + px;
		*pp = over(*pp, argb, pa);
	})
}

void ui_rgb565_line_aa(const struct ui_rgb565 *d, float x0, float y0, float x1, float y1, float width,
		       uint32_t argb)
{
	LINE_LOOP({
		uint16_t *pp = d->px + (size_t)py * d->stride_px + px;
		*pp = lerp565(*pp, argb, pa);
	})
}

int ui_argb_text_c(const struct ui_argb *d, const struct ui_font *f, int cx, int y, uint32_t argb, const char *s)
{
	return ui_argb_text(d, f, cx - ui_text_width(f, s) / 2, y, argb, s);
}

int ui_rgb565_text_c(const struct ui_rgb565 *d, const struct ui_font *f, int cx, int y, uint32_t argb, const char *s)
{
	return ui_rgb565_text(d, f, cx - ui_text_width(f, s) / 2, y, argb, s);
}

int ui_argb_text_r(const struct ui_argb *d, const struct ui_font *f, int rx, int y, uint32_t argb, const char *s)
{
	return ui_argb_text(d, f, rx - ui_text_width(f, s), y, argb, s);
}

int ui_rgb565_text_r(const struct ui_rgb565 *d, const struct ui_font *f, int rx, int y, uint32_t argb, const char *s)
{
	return ui_rgb565_text(d, f, rx - ui_text_width(f, s), y, argb, s);
}

void ui_rgb565_blit_argb(const struct ui_rgb565 *d, int x, int y, int w, int h, const uint32_t *argb)
{
	for (int j = 0; j < h; j++) {
		int py = y + j;

		if (py < 0 || py >= d->h) {
			continue;
		}
		const uint32_t *srow = argb + (size_t)j * w;
		uint16_t *drow = d->px + (size_t)py * d->stride_px;

		for (int i = 0; i < w; i++) {
			int px = x + i;

			if (px < 0 || px >= d->w) {
				continue;
			}
			uint32_t c = srow[i];
			unsigned int a = c >> 24;

			if (a) {
				drow[px] = lerp565(drow[px], c & 0xffffff, a);
			}
		}
	}
}

void ui_argb_blit_argb(const struct ui_argb *d, int x, int y, int w, int h, const uint32_t *argb)
{
	for (int j = 0; j < h; j++) {
		int py = y + j;

		if (py < 0 || py >= d->h) {
			continue;
		}
		const uint32_t *srow = argb + (size_t)j * w;
		uint32_t *drow = d->px + (size_t)py * d->stride_px;

		for (int i = 0; i < w; i++) {
			int px = x + i;

			if (px < 0 || px >= d->w) {
				continue;
			}
			uint32_t c = srow[i];
			unsigned int a = c >> 24;

			if (a) {
				drow[px] = over(drow[px], c & 0xffffff, a);
			}
		}
	}
}

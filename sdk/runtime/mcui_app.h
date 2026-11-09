/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * App SDK runtime — the part of an application that runs inside the
 * unprivileged domain.  Self-contained: no dependency on kernel symbols
 * beyond the capability system calls.
 */
#ifndef MCUI_APP_SDK_H_
#define MCUI_APP_SDK_H_

#include <mcui/app_api.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Application entry point: implemented by the app. */
int cluster_app_main(const struct cluster_app_context *ctx);

/* Heap inside the app's own memory partition. */
void mcui_heap_init(const struct cluster_app_context *ctx);
void *mcui_malloc(size_t n);
void *mcui_calloc(size_t n, size_t sz);
void mcui_free(void *p);

/* Deliberately fatal: raises a real CPU exception in the app's own context. */
void mcui_trap(const char *why) __attribute__((noreturn));

/*
 * Checked integer division.  AArch64 integer division by zero does not
 * trap in hardware (it yields 0), so the runtime makes it a real fault the
 * same way Rust's checked arithmetic does: a BRK instruction in the app.
 */
static inline int32_t mcui_div(int32_t num, int32_t den)
{
	if (den == 0) {
		mcui_trap("division by zero");
	}
	return num / den;
}

/* printf-lite: %d %u %x %s %c %% only */
int mcui_logf(const char *fmt, ...);
int mcui_snprintf(char *buf, size_t len, const char *fmt, ...);

/* RGB565 drawing helpers operating on the app surface */
#define MCUI_RGB(r, g, b) ((uint16_t)((((r) >> 3) << 11) | (((g) >> 2) << 5) | ((b) >> 3)))
void mcui_fill(const struct cluster_surface_info *s, uint16_t color);
void mcui_fill_rect(const struct cluster_surface_info *s, int x, int y, int w, int h, uint16_t color);
void mcui_line(const struct cluster_surface_info *s, int x0, int y0, int x1, int y1, uint16_t color);
void mcui_text(const struct cluster_surface_info *s, int x, int y, int scale, uint16_t color, const char *str);

/* Anti-aliased text with the build-time Noto Sans glyph tables (mcui/ui_font.h):
 * y is the top of the line box, colour is 0xAARRGGBB (alpha = opacity).  Returns the pen x after the text.
 */
struct ui_font;
int mcui_text_aa(const struct cluster_surface_info *s, const struct ui_font *font, int x, int y, uint32_t argb, const char *str);
int mcui_text_aa_width(const struct ui_font *font, const char *str);
void mcui_round_rect(const struct cluster_surface_info *s, int x, int y, int w, int h, int r, uint32_t argb);
/* alpha-composite an ARGB8888 image (row-major) onto the surface at (x,y) */
void mcui_blit_argb(const struct cluster_surface_info *s, int x, int y, int w, int h, const uint32_t *argb);
/* anti-aliased arc stroke centred on radius r, width thick, degrees from 12 o'clock
 * clockwise, coloured c0 -> c1 along the sweep (same colour twice = flat)
 */
void mcui_arc(const struct cluster_surface_info *s, float cx, float cy, float r, float thick, float a0,
		float a1, uint32_t c0, uint32_t c1);
/* only the pixels inside the angular window clip0..clip1 (redraw what changed) */
void mcui_arc_clip(const struct cluster_surface_info *s, float cx, float cy, float r, float thick, float a0,
		     float a1, uint32_t c0, uint32_t c1, float clip0, float clip1);
void mcui_line_aa(const struct cluster_surface_info *s, float x0, float y0, float x1, float y1, float width,
		    uint32_t argb);
int mcui_text_aa_c(const struct cluster_surface_info *s, const struct ui_font *font, int cx, int y, uint32_t argb, const char *str);
int mcui_text_aa_r(const struct cluster_surface_info *s, const struct ui_font *font, int rx, int y, uint32_t argb, const char *str);

/* freestanding libc subset (also referenced by compiler-generated code) */
void *memcpy(void *d, const void *s, size_t n);
void *memset(void *d, int c, size_t n);
void *memmove(void *d, const void *s, size_t n);
size_t strlen(const char *s);
int strcmp(const char *a, const char *b);

#ifdef __cplusplus
}
#endif

#endif /* MCUI_APP_SDK_H_ */

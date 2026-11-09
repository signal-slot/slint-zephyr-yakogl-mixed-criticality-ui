/* SPDX-License-Identifier: Apache-2.0
 *
 * App SDK runtime.  Compiled into every application package; runs
 * entirely inside the app's unprivileged memory domain.
 */

#include "mcui_app.h"
#include <mcui/ui_draw.h>
#include <mcui/font8x8.h>
#include <zephyr/llext/symbol.h>
#include <stdarg.h>

/* The entry point the Supervisor looks up in the package. */
EXPORT_SYMBOL(cluster_app_main);

/* ---------- freestanding libc subset ---------- */

__attribute__((weak)) void *memcpy(void *d, const void *s, size_t n)
{
	uint8_t *dd = d;
	const uint8_t *ss = s;

	while (n--) {
		*dd++ = *ss++;
	}
	return d;
}

__attribute__((weak)) void *memset(void *d, int c, size_t n)
{
	uint8_t *dd = d;

	while (n--) {
		*dd++ = (uint8_t)c;
	}
	return d;
}

__attribute__((weak)) void *memmove(void *d, const void *s, size_t n)
{
	uint8_t *dd = d;
	const uint8_t *ss = s;

	if (dd < ss) {
		while (n--) {
			*dd++ = *ss++;
		}
	} else {
		dd += n;
		ss += n;
		while (n--) {
			*--dd = *--ss;
		}
	}
	return d;
}

__attribute__((weak)) size_t strlen(const char *s)
{
	size_t n = 0;

	while (s[n]) {
		n++;
	}
	return n;
}

__attribute__((weak)) int strcmp(const char *a, const char *b)
{
	while (*a && *a == *b) {
		a++;
		b++;
	}
	return (unsigned char)*a - (unsigned char)*b;
}

/* ---------- heap: address-ordered first-fit with coalescing ---------- */

struct blk {
	size_t size;      /* payload size, multiple of 16 */
	struct blk *next; /* next free block (address order) */
};

#define BLK_HDR ((size_t)sizeof(struct blk))

static struct blk *free_list;
static uint8_t *heap_lo, *heap_hi;

void mcui_heap_init(const struct cluster_app_context *ctx)
{
	heap_lo = ctx->heap_base;
	heap_hi = heap_lo + ctx->heap_size;
	free_list = (struct blk *)heap_lo;
	free_list->size = (ctx->heap_size - BLK_HDR) & ~(size_t)15;
	free_list->next = NULL;
}

void *mcui_malloc(size_t n)
{
	n = (n + 15) & ~(size_t)15;
	if (n == 0) {
		n = 16;
	}
	struct blk **pp = &free_list;

	for (struct blk *b = free_list; b; pp = &b->next, b = b->next) {
		if (b->size < n) {
			continue;
		}
		if (b->size >= n + BLK_HDR + 16) {
			/* split: the remainder stays in the list at the same position */
			struct blk *rest = (struct blk *)((uint8_t *)(b + 1) + n);

			rest->size = b->size - n - BLK_HDR;
			rest->next = b->next;
			b->size = n;
			*pp = rest;
		} else {
			*pp = b->next;
		}
		b->next = NULL;
		return b + 1;
	}
	return NULL;
}

void *mcui_calloc(size_t n, size_t sz)
{
	void *p = mcui_malloc(n * sz);

	if (p) {
		memset(p, 0, n * sz);
	}
	return p;
}

void mcui_free(void *p)
{
	if (!p) {
		return;
	}
	struct blk *b = (struct blk *)p - 1;

	if ((uint8_t *)b < heap_lo || (uint8_t *)b >= heap_hi) {
		mcui_trap("free of foreign pointer");
	}
	/* insert in address order */
	struct blk **pp = &free_list;
	struct blk *prev = NULL;

	while (*pp && *pp < b) {
		prev = *pp;
		pp = &(*pp)->next;
	}
	b->next = *pp;
	*pp = b;
	/* merge with the following block */
	if (b->next && (uint8_t *)(b + 1) + b->size == (uint8_t *)b->next) {
		b->size += BLK_HDR + b->next->size;
		b->next = b->next->next;
	}
	/* merge with the preceding block */
	if (prev && (uint8_t *)(prev + 1) + prev->size == (uint8_t *)b) {
		prev->size += BLK_HDR + b->size;
		prev->next = b->next;
	}
}

/* ---------- fatal ---------- */

void mcui_trap(const char *why)
{
	mcui_log(why, strlen(why));
	__builtin_trap();
	for (;;) {
	}
}

/* ---------- formatting ---------- */

static int put_num(char *out, size_t len, size_t pos, uint64_t v, int base, bool neg)
{
	char tmp[24];
	int n = 0;

	do {
		int d = (int)(v % (uint64_t)base);

		tmp[n++] = (char)(d < 10 ? '0' + d : 'a' + d - 10);
		v /= (uint64_t)base;
	} while (v);
	if (neg) {
		tmp[n++] = '-';
	}
	while (n > 0) {
		if (pos + 1 < len) {
			out[pos] = tmp[n - 1];
		}
		pos++;
		n--;
	}
	return (int)pos;
}

static int vformat(char *out, size_t len, const char *fmt, va_list ap)
{
	size_t pos = 0;

	for (; *fmt; fmt++) {
		if (*fmt != '%') {
			if (pos + 1 < len) {
				out[pos] = *fmt;
			}
			pos++;
			continue;
		}
		fmt++;
		switch (*fmt) {
		case 'd': {
			int v = va_arg(ap, int);

			pos = put_num(out, len, pos, v < 0 ? (uint64_t)(-(int64_t)v) : (uint64_t)v, 10, v < 0);
			break;
		}
		case 'u':
			pos = put_num(out, len, pos, va_arg(ap, unsigned int), 10, false);
			break;
		case 'x':
			pos = put_num(out, len, pos, va_arg(ap, unsigned int), 16, false);
			break;
		case 'c':
			if (pos + 1 < len) {
				out[pos] = (char)va_arg(ap, int);
			}
			pos++;
			break;
		case 's': {
			const char *s = va_arg(ap, const char *);

			if (!s) {
				s = "(null)";
			}
			for (; *s; s++) {
				if (pos + 1 < len) {
					out[pos] = *s;
				}
				pos++;
			}
			break;
		}
		case '%':
			if (pos + 1 < len) {
				out[pos] = '%';
			}
			pos++;
			break;
		default:
			break;
		}
	}
	if (len) {
		out[pos < len ? pos : len - 1] = '\0';
	}
	return (int)pos;
}

int mcui_snprintf(char *buf, size_t len, const char *fmt, ...)
{
	va_list ap;

	va_start(ap, fmt);
	int n = vformat(buf, len, fmt, ap);

	va_end(ap);
	return n;
}

int mcui_logf(const char *fmt, ...)
{
	char buf[120];
	va_list ap;

	va_start(ap, fmt);
	int n = vformat(buf, sizeof(buf), fmt, ap);

	va_end(ap);
	if (n >= (int)sizeof(buf)) {
		n = (int)sizeof(buf) - 1;
	}
	return mcui_log(buf, (size_t)n);
}

/* ---------- drawing ---------- */

static inline void put_px(const struct cluster_surface_info *s, int x, int y, uint16_t c)
{
	if (x < 0 || y < 0 || x >= (int)s->width || y >= (int)s->height) {
		return;
	}
	uint16_t *row = (uint16_t *)((uint8_t *)s->pixels + (size_t)y * s->stride_bytes);

	row[x] = c;
}

void mcui_fill(const struct cluster_surface_info *s, uint16_t color)
{
	mcui_fill_rect(s, 0, 0, (int)s->width, (int)s->height, color);
}

void mcui_fill_rect(const struct cluster_surface_info *s, int x, int y, int w, int h, uint16_t color)
{
	int x0 = x < 0 ? 0 : x;
	int y0 = y < 0 ? 0 : y;
	int x1 = x + w > (int)s->width ? (int)s->width : x + w;
	int y1 = y + h > (int)s->height ? (int)s->height : y + h;

	for (int yy = y0; yy < y1; yy++) {
		uint16_t *row = (uint16_t *)((uint8_t *)s->pixels + (size_t)yy * s->stride_bytes);

		for (int xx = x0; xx < x1; xx++) {
			row[xx] = color;
		}
	}
}

void mcui_line(const struct cluster_surface_info *s, int x0, int y0, int x1, int y1, uint16_t color)
{
	int dx = x1 > x0 ? x1 - x0 : x0 - x1;
	int dy = y1 > y0 ? y1 - y0 : y0 - y1;
	int sx = x0 < x1 ? 1 : -1;
	int sy = y0 < y1 ? 1 : -1;
	int err = dx - dy;

	for (int guard = 0; guard < 4096; guard++) {
		put_px(s, x0, y0, color);
		if (x0 == x1 && y0 == y1) {
			break;
		}
		int e2 = 2 * err;

		if (e2 > -dy) {
			err -= dy;
			x0 += sx;
		}
		if (e2 < dx) {
			err += dx;
			y0 += sy;
		}
	}
}

static struct ui_rgb565 surf565(const struct cluster_surface_info *s)
{
	return (struct ui_rgb565){ .px = (uint16_t *)s->pixels, .w = (int)s->width, .h = (int)s->height,
				   .stride_px = (int)(s->stride_bytes / 2) };
}

int mcui_text_aa(const struct cluster_surface_info *s, const struct ui_font *font, int x, int y, uint32_t argb, const char *str)
{
	struct ui_rgb565 d = surf565(s);

	return ui_rgb565_text(&d, font, x, y, argb, str);
}

int mcui_text_aa_width(const struct ui_font *font, const char *str)
{
	return ui_text_width(font, str);
}

void mcui_arc(const struct cluster_surface_info *s, float cx, float cy, float r, float thick, float a0,
		float a1, uint32_t c0, uint32_t c1)
{
	struct ui_rgb565 d = surf565(s);

	ui_rgb565_arc(&d, cx, cy, r, thick, a0, a1, c0, c1);
}

void mcui_arc_clip(const struct cluster_surface_info *s, float cx, float cy, float r, float thick, float a0,
		     float a1, uint32_t c0, uint32_t c1, float clip0, float clip1)
{
	struct ui_rgb565 d = surf565(s);

	ui_rgb565_arc_clip(&d, cx, cy, r, thick, a0, a1, c0, c1, clip0, clip1);
}

void mcui_line_aa(const struct cluster_surface_info *s, float x0, float y0, float x1, float y1, float width,
		    uint32_t argb)
{
	struct ui_rgb565 d = surf565(s);

	ui_rgb565_line_aa(&d, x0, y0, x1, y1, width, argb);
}

int mcui_text_aa_c(const struct cluster_surface_info *s, const struct ui_font *font, int cx, int y, uint32_t argb, const char *str)
{
	struct ui_rgb565 d = surf565(s);

	return ui_rgb565_text_c(&d, font, cx, y, argb, str);
}

int mcui_text_aa_r(const struct cluster_surface_info *s, const struct ui_font *font, int rx, int y, uint32_t argb, const char *str)
{
	struct ui_rgb565 d = surf565(s);

	return ui_rgb565_text_r(&d, font, rx, y, argb, str);
}

void mcui_blit_argb(const struct cluster_surface_info *s, int x, int y, int w, int h, const uint32_t *argb)
{
	struct ui_rgb565 d = surf565(s);

	ui_rgb565_blit_argb(&d, x, y, w, h, argb);
}

void mcui_round_rect(const struct cluster_surface_info *s, int x, int y, int w, int h, int r, uint32_t argb)
{
	struct ui_rgb565 d = surf565(s);

	ui_rgb565_round_rect(&d, x, y, w, h, r, argb);
}

void mcui_text(const struct cluster_surface_info *s, int x, int y, int scale, uint16_t color, const char *str)
{
	if (scale < 1) {
		scale = 1;
	}
	for (; *str; str++, x += 8 * scale) {
		for (int r = 0; r < 8; r++) {
			uint8_t bits = mcui_font8x8_row(*str, r);

			for (int c = 0; c < 8; c++) {
				if (bits & (0x80 >> c)) {
					mcui_fill_rect(s, x + c * scale, y + r * scale, scale, scale, color);
				}
			}
		}
	}
}

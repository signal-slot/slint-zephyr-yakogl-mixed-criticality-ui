/* SPDX-License-Identifier: Apache-2.0 */
/* See frame_stats.h. */
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include "frame_stats.h"
#include "m7_mem.h"
#include <cmsis_core.h>

struct stretch {
	bool with_a53;
	uint64_t start_ms;
	uint64_t end_ms;
	uint32_t flips;
	uint32_t missed;
	uint32_t max_us;
	uint32_t first_us[3];
	uint32_t nolatch;
	uint64_t render_sum, compose_sum;
	uint32_t render_max, compose_max;
	uint64_t arr_sum;
	uint32_t arr_max, arr_n, miss_late, miss_m7, miss_other, miss_ahead;
	uint64_t ahead_sum;
	uint32_t ahead_max, ahead_n;
	/* ahead_trace */
	uint32_t tr_n, tr_long, tr_late_start;
	uint32_t w_start, w_dur, w_rects;
	uint32_t w_rect[4 * 4];
	/* render_trace: the stretch's first renders */
	uint32_t start_cyc;
	uint32_t r_n;
	struct {
		uint32_t t_us, dur_us, flags, rects;
		uint32_t bb[4];
	} r[8];
};

static struct stretch cur_s;

int fw_display_slint_dirty(uint32_t *rects, uint32_t max);

void ahead_trace(uint32_t start_us, uint32_t dur_us, uint32_t rects)
{
	cur_s.tr_n++;
	if (dur_us > 8000u) {
		cur_s.tr_long++;
	}
	if (start_us > 8000u) {
		cur_s.tr_late_start++;
	}
	/* the first renders of a stretch repaint the whole window (the
	 * application came back): not what is looked for here */
	if (cur_s.tr_n > 5u && start_us + dur_us > cur_s.w_start + cur_s.w_dur) {
		cur_s.w_start = start_us;
		cur_s.w_dur = dur_us;
		cur_s.w_rects = rects;
		(void)fw_display_slint_dirty(cur_s.w_rect, 4u);
	}
}
static bool have_cur;

void render_trace(uint32_t t0_cyc, uint32_t dur_us, uint32_t flags, uint32_t rects)
{
	uint32_t r[4 * 4];
	uint32_t n, x0 = UINT32_MAX, y0 = UINT32_MAX, x1 = 0u, y1 = 0u;

	if (!have_cur || cur_s.r_n >= ARRAY_SIZE(cur_s.r)) {
		return;
	}
	n = (uint32_t)fw_display_slint_dirty(r, 4u);
	for (uint32_t i = 0; i < MIN(n, 4u); i++) {
		x0 = MIN(x0, r[i * 4]);
		y0 = MIN(y0, r[i * 4 + 1]);
		x1 = MAX(x1, r[i * 4] + r[i * 4 + 2]);
		y1 = MAX(y1, r[i * 4 + 1] + r[i * 4 + 3]);
	}
	cur_s.r[cur_s.r_n].t_us = k_cyc_to_us_floor32(t0_cyc - cur_s.start_cyc);
	cur_s.r[cur_s.r_n].dur_us = dur_us;
	cur_s.r[cur_s.r_n].flags = flags;
	cur_s.r[cur_s.r_n].rects = rects;
	if (n != 0u) {
		cur_s.r[cur_s.r_n].bb[0] = x0;
		cur_s.r[cur_s.r_n].bb[1] = y0;
		cur_s.r[cur_s.r_n].bb[2] = x1 - x0;
		cur_s.r[cur_s.r_n].bb[3] = y1 - y0;
	}
	cur_s.r_n++;
}
static uint32_t last_cyc;
static bool have_last;

static struct stretch out_s;
static K_SEM_DEFINE(out_go, 0, 1);
static atomic_t out_busy;

void mode_stats_flip(bool with_a53_frame, bool latched, uint64_t now_ms, uint32_t render_us,
		     uint32_t compose_us, uint32_t arrival_us, bool inline_render,
		     uint32_t ahead_done_us)
{
	const uint32_t at = k_cycle_get_32();

	if (!have_cur || cur_s.with_a53 != with_a53_frame) {
		if (have_cur && !atomic_set(&out_busy, 1)) {
			cur_s.end_ms = now_ms;
			out_s = cur_s;
			k_sem_give(&out_go);
		}
		cur_s = (struct stretch){.with_a53 = with_a53_frame, .start_ms = now_ms,
					 .start_cyc = k_cycle_get_32()};
		have_cur = true;
	}
	if (!latched) {
		cur_s.nolatch++;
		return;
	}
	if (ahead_done_us != 0u) {
		cur_s.ahead_sum += ahead_done_us;
		cur_s.ahead_n++;
		cur_s.ahead_max = MAX(cur_s.ahead_max, ahead_done_us);
	}
	if (arrival_us != 0u) {
		cur_s.arr_sum += arrival_us;
		cur_s.arr_n++;
		cur_s.arr_max = MAX(cur_s.arr_max, arrival_us);
	}
	cur_s.render_sum += render_us;
	cur_s.compose_sum += compose_us;
	cur_s.render_max = MAX(cur_s.render_max, render_us);
	cur_s.compose_max = MAX(cur_s.compose_max, compose_us);
	if (have_last) {
		const uint32_t dt = k_cyc_to_us_floor32(at - last_cyc);
		const uint32_t periods = (dt + M7_PANEL_PERIOD_US / 2u) / M7_PANEL_PERIOD_US;

		if (dt < 1000000u) {
			if (periods > 1u) {
				cur_s.missed += periods - 1u;
				if (ahead_done_us >= 13000u) {
					cur_s.miss_ahead++;
				} else if (arrival_us >= 13500u) {
					cur_s.miss_late++;
				} else if (inline_render) {
					cur_s.miss_m7++;
				} else {
					cur_s.miss_other++;
				}
			}
			cur_s.max_us = MAX(cur_s.max_us, dt);
			if (cur_s.flips < 3u) {
				cur_s.first_us[cur_s.flips] = dt;
			}
		}
	}
	cur_s.flips++;
	last_cyc = at;
	have_last = true;
}

/* UART1 as the touch diagnostic uses it (src/touch_m7.c): polled, 115200. */
#define F_UART1 0x30860000u

static void f_putc(char c)
{
	while (sys_read32(F_UART1 + 0xB4u) & BIT(4)) {
	}
	sys_write32((uint8_t)c, F_UART1 + 0x40u);
}

static void f_puts(const char *s)
{
	for (; *s; s++) {
		if (*s == '\n') {
			f_putc('\r');
		}
		f_putc(*s);
	}
}

static void f_dec(uint32_t u)
{
	char b[11];
	int i = 10;

	b[i] = '\0';
	do {
		b[--i] = (char)('0' + u % 10u);
		u /= 10u;
	} while (u != 0u && i > 0);
	f_puts(&b[i]);
}

/* ---- PC profile ---------------------------------------------------------- */
#define PROF_MAX 4096u
static uint32_t prof_pc[PROF_MAX];
static volatile uint32_t prof_n;
static volatile bool prof_on;
static uint32_t prof_t0;
static uint32_t prof_us;
static K_SEM_DEFINE(prof_go, 0, 1);
static atomic_t prof_busy;

static void prof_tick(struct k_timer *t)
{
	const uint32_t *psp = (const uint32_t *)__get_PSP();

	ARG_UNUSED(t);
	if (prof_on && prof_n < PROF_MAX && psp != NULL) {
		prof_pc[prof_n++] = psp[6];
	}
}
K_TIMER_DEFINE(prof_timer, prof_tick, NULL);

void prof_begin(void)
{
	if (atomic_get(&prof_busy)) {
		return;
	}
	prof_n = 0u;
	prof_t0 = k_cycle_get_32();
	prof_on = true;
	k_timer_start(&prof_timer, K_USEC(100), K_USEC(100));
}

void prof_end(void)
{
	if (!prof_on) {
		return;
	}
	prof_on = false;
	k_timer_stop(&prof_timer);
	prof_us = k_cyc_to_us_floor32(k_cycle_get_32() - prof_t0);
	if (prof_n > 50u && !atomic_set(&prof_busy, 1)) {
		k_sem_give(&prof_go);
	}
}

static void f_hex(uint32_t v)
{
	static const char h[] = "0123456789abcdef";

	for (int sh = 28; sh >= 0; sh -= 4) {
		f_putc(h[(v >> sh) & 0xFu]);
	}
}

static void prof_thread(void *a, void *b, void *c)
{
	static uint32_t bins[PROF_MAX], counts[PROF_MAX];

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		uint32_t nb = 0u;

		k_sem_take(&prof_go, K_FOREVER);
		for (uint32_t i = 0; i < prof_n; i++) {
			const uint32_t bin = prof_pc[i] & ~0x1Fu;
			uint32_t k = 0u;

			while (k < nb && bins[k] != bin) {
				k++;
			}
			if (k == nb) {
				bins[nb] = bin;
				counts[nb++] = 0u;
			}
			counts[k]++;
		}
		f_puts("M7P samples ");
		f_dec(prof_n);
		f_puts(" us ");
		f_dec(prof_us);
		f_puts(" |");
		for (int t = 0; t < 32; t++) {
			uint32_t best = 0u;

			for (uint32_t k = 1; k < nb; k++) {
				if (counts[k] > counts[best]) {
					best = k;
				}
			}
			if (nb == 0u || counts[best] == 0u) {
				break;
			}
			f_puts(" ");
			f_hex(bins[best]);
			f_puts(":");
			f_dec(counts[best]);
			counts[best] = 0u;
		}
		f_puts("\n");
		atomic_set(&prof_busy, 0);
	}
}
K_THREAD_DEFINE(frame_prof, 1024, prof_thread, NULL, NULL, NULL, 14, 0, 0);

static void report_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	for (;;) {
		k_sem_take(&out_go, K_FOREVER);
		f_puts("M7F ");
		f_puts(out_s.with_a53 ? "with-a53" : "m7-alone");
		f_puts(" ms ");
		f_dec((uint32_t)(out_s.end_ms - out_s.start_ms));
		f_puts(" flips ");
		f_dec(out_s.flips);
		f_puts(" missed ");
		f_dec(out_s.missed);
		f_puts(" max_us ");
		f_dec(out_s.max_us);
		f_puts(" first3_us ");
		f_dec(out_s.first_us[0]);
		f_puts("/");
		f_dec(out_s.first_us[1]);
		f_puts("/");
		f_dec(out_s.first_us[2]);
		f_puts(" nolatch ");
		f_dec(out_s.nolatch);
		if (out_s.flips != 0u) {
			f_puts(" render ");
			f_dec((uint32_t)(out_s.render_sum / out_s.flips));
			f_puts("/");
			f_dec(out_s.render_max);
			f_puts(" compose ");
			f_dec((uint32_t)(out_s.compose_sum / out_s.flips));
			f_puts("/");
			f_dec(out_s.compose_max);
		}
		if (out_s.arr_n != 0u) {
			f_puts(" arr ");
			f_dec((uint32_t)(out_s.arr_sum / out_s.arr_n));
			f_puts("/");
			f_dec(out_s.arr_max);
			f_puts(" miss late ");
			f_dec(out_s.miss_late);
			f_puts(" m7 ");
			f_dec(out_s.miss_m7);
			f_puts(" other ");
			f_dec(out_s.miss_other);
			f_puts(" ahead ");
			f_dec(out_s.miss_ahead);
		}
		if (out_s.tr_n != 0u) {
			f_puts("\nM7A worst start ");
			f_dec(out_s.w_start);
			f_puts(" dur ");
			f_dec(out_s.w_dur);
			f_puts(" rects ");
			f_dec(out_s.w_rects);
			f_puts(" |");
			for (uint32_t i = 0; i < MIN(out_s.w_rects, 4u); i++) {
				f_puts(" ");
				f_dec(out_s.w_rect[i * 4]);
				f_puts(",");
				f_dec(out_s.w_rect[i * 4 + 1]);
				f_puts(",");
				f_dec(out_s.w_rect[i * 4 + 2]);
				f_puts(",");
				f_dec(out_s.w_rect[i * 4 + 3]);
			}
			f_puts(" | dur>8ms ");
			f_dec(out_s.tr_long);
			f_puts(" start>8ms ");
			f_dec(out_s.tr_late_start);
			f_puts(" of ");
			f_dec(out_s.tr_n);
		}
		if (out_s.ahead_n != 0u) {
			f_puts(" ahead_done ");
			f_dec((uint32_t)(out_s.ahead_sum / out_s.ahead_n));
			f_puts("/");
			f_dec(out_s.ahead_max);
		}
		for (uint32_t i = 0; i < out_s.r_n; i++) {
			f_puts("\nM7R ");
			f_dec(i);
			f_puts(" t ");
			f_dec(out_s.r[i].t_us);
			f_puts(" dur ");
			f_dec(out_s.r[i].dur_us);
			f_puts(" flags ");
			f_dec(out_s.r[i].flags);
			f_puts(" rects ");
			f_dec(out_s.r[i].rects);
			f_puts(" bb ");
			for (uint32_t k = 0; k < 4u; k++) {
				f_dec(out_s.r[i].bb[k]);
				f_puts(k < 3u ? "," : "");
			}
		}
		f_puts("\n");
		atomic_set(&out_busy, 0);
	}
}
K_THREAD_DEFINE(frame_report, 1024, report_thread, NULL, NULL, NULL, 14, 0, 0);

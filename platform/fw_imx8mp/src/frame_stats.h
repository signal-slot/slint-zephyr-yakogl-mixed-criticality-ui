/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Frame pacing per stretch of one kind (CONFIG_MCUI_M7_FRAME_REPORT): with
 * an A53 frame (the integrated path) or without (the M7 alone). When the
 * kind changes, the stretch that ended goes out on UART1 as one line, from a
 * thread of its own so that the frame loop never waits on the UART:
 *
 *   M7F <kind> ms <length> flips <n> missed <vblanks> max_us <worst gap>
 *       first3_us <a>/<b>/<c> nolatch <n> render <avg>/<max> compose <avg>/<max>
 *       arr <avg>/<max> miss late <n> m7 <n> other <n>
 * arr: how long after the previous latch the A53's frame was seen (us);
 * ahead <avg>/<max>: when the layer drawn ahead was done after the latch;
 * a missed vblank is "ahead" when that was 13 ms or more after the latch
 * (the M7 was still drawing when the frame came), else "late" when its frame
 * was seen 13.5 ms or more after the
 * previous latch, "m7" when the M7 had to render the layer on the frame's
 * tick, else "other".
 *
 * `missed` counts the vblanks between two latched flips beyond the first
 * (the panel's period is M7_PANEL_PERIOD_US); `first3_us` are the gaps
 * before the stretch's first three flips, where a change of picture costs.
 */
#ifndef MCUI_M7_FRAME_STATS_H_
#define MCUI_M7_FRAME_STATS_H_
#include <stdbool.h>
#include <stdint.h>

#if defined(CONFIG_MCUI_M7_FRAME_REPORT)
void mode_stats_flip(bool with_a53_frame, bool latched, uint64_t now_ms, uint32_t render_us,
		     uint32_t compose_us, uint32_t arrival_us, bool inline_render,
		     uint32_t ahead_done_us);
#else
static inline void mode_stats_flip(bool with_a53_frame, bool latched, uint64_t now_ms,
				   uint32_t render_us, uint32_t compose_us, uint32_t arrival_us,
				   bool inline_render, uint32_t ahead_done_us)
{
	(void)ahead_done_us;
	(void)arrival_us;
	(void)inline_render;
	(void)with_a53_frame;
	(void)latched;
	(void)now_ms;
	(void)render_us;
	(void)compose_us;
}
#endif

/*
 * A PC profile of one stretch of the main thread (CONFIG_MCUI_M7_FRAME_REPORT):
 * a 10 kHz timer samples the interrupted thread's PC between prof_begin() and
 * prof_end(); the report thread then prints the 32-byte bins hit most, as
 *   M7P samples <n> us <length> | <bin>:<count> ...
 * to be named on the host from the ELF (arm-zephyr-eabi-addr2line -f).
 */
/*
 * One render drawn ahead: when it started after the latch, what it cost and
 * how many dirty rectangles it drew. The worst (by end time) of a stretch is
 * printed with the stretch, with the rectangles:
 *   M7A worst start <us> dur <us> rects <n> | x,y,w,h ...
 *   M7A dur>8ms <n> start>8ms <n> of <renders>
 */
/*
 * Every render (display_m7_render), the first 8 of a stretch: when it started
 * after the stretch began (its first flip), what it cost, how it was asked
 * (flags: 1 full asked, 2 full done, 4 an application alive, 8 target buffer
 * 1, 16 cur was 1) and the bounding box of what Slint drew:
 *   M7R <i> t <us> dur <us> flags <f> rects <n> bb x,y,w,h
 */
#if defined(CONFIG_MCUI_M7_FRAME_REPORT)
void render_trace(uint32_t t0_cyc, uint32_t dur_us, uint32_t flags, uint32_t rects);
#else
static inline void render_trace(uint32_t t0_cyc, uint32_t dur_us, uint32_t flags, uint32_t rects)
{
	(void)t0_cyc;
	(void)dur_us;
	(void)flags;
	(void)rects;
}
#endif

#if defined(CONFIG_MCUI_M7_FRAME_REPORT)
void ahead_trace(uint32_t start_us, uint32_t dur_us, uint32_t rects);
#else
static inline void ahead_trace(uint32_t start_us, uint32_t dur_us, uint32_t rects)
{
	(void)start_us;
	(void)dur_us;
	(void)rects;
}
#endif

#if defined(CONFIG_MCUI_M7_FRAME_REPORT)
void prof_begin(void);
void prof_end(void);
#else
static inline void prof_begin(void)
{
}
static inline void prof_end(void)
{
}
#endif

#endif /* MCUI_M7_FRAME_STATS_H_ */

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The Supervisor's start-up timeline: when each step on the way to the first
 * rich-UI frame on the panel was reached, stamped once and printed once.
 *
 * The clock is the kernel's cycle counter. On the AM62P that is the A53's
 * generic timer, which counts the SoC's GTC (200 MHz): the counter the SBL
 * stages stamp their own timeline with (sbl/verdin-am62p/common/
 * yk_boot_timeline.h), so a stamp here and the SBL's "stage1 time = GTC time
 * + N us" line give the time since stage1's first instruction. The MCU R5F
 * prints its own steps in its uptime ("[YKTL] r5f ..."); its "first A53
 * frame latched" is this file's "shown", less the mailbox's delay.
 *
 * A stamp costs one counter read; nothing is printed before the R5F has
 * reported a frame of the rich UI on its plane (or three seconds after the
 * first one was handed over, should it never do).
 */
#include "supervisor.h"
#include <zephyr/init.h>
#include <zephyr/sys/printk.h>
#if defined(CONFIG_MCUI_M7_BOOT)
#include "m7_boot.h"
#endif
#if defined(CONFIG_MCUI_IMX_WDOG)
#include "wdog_imx.h"
#endif

#if defined(CONFIG_YAKOGL_SHADERC_ONLINE)
uint32_t shc_online_compiler_runs(void);
#endif
#if defined(CONFIG_YAKOGL_PRECOMPILED_SHADERS)
uint32_t shc_precompiled_hits(void);
#endif

static uint64_t s_at[SUP_TL_COUNT];
static bool s_printed;

void sup_timeline_mark(enum sup_tl point)
{
	if (s_at[point] == 0U) {
		s_at[point] = k_cycle_get_64();
#if defined(CONFIG_MCUI_M7_BOOT)
		/* ...and into the page the M7 reads (m7_boot.c), for the
		 * steps that are stages of the cold-start timeline. */
		m7_boot_tl_sup_mark(point);
#endif
	}
}

static uint32_t us(enum sup_tl point)
{
	return (uint32_t)k_cyc_to_us_floor64(s_at[point]);
}

void sup_timeline_report(void)
{
#if defined(CONFIG_MCUI_IMX_WDOG)
	wdog_imx_report();
#endif
#if defined(CONFIG_MCUI_M7_BOOT)
	/* The M7 start's own lines: when it has something to say. */
	m7_boot_report();
#endif
	if (s_printed || s_at[SUP_TL_SENT] == 0U) {
		return;
	}
	if (s_at[SUP_TL_SHOWN] == 0U &&
	    k_cycle_get_64() - s_at[SUP_TL_SENT] < 3ULL * sys_clock_hw_cycles_per_sec()) {
		return;
	}
	s_printed = true;
	printk("[YKTL] a53 us of the system counter (%u Hz): entry %u kernel %u main %u app %u\n",
	       sys_clock_hw_cycles_per_sec(), us(SUP_TL_ENTRY), us(SUP_TL_KERNEL), us(SUP_TL_MAIN),
	       us(SUP_TL_APP));
	printk("[YKTL] a53 rich UI: thread %u egl %u built %u rendered %u gpu %u sent %u vsync %u "
	       "shown %u\n",
	       us(SUP_TL_UI_THREAD), us(SUP_TL_EGL), us(SUP_TL_BUILT), us(SUP_TL_RENDERED),
	       us(SUP_TL_GPU_DONE), us(SUP_TL_SENT), us(SUP_TL_VSYNC), us(SUP_TL_SHOWN));
#if defined(CONFIG_YAKOGL_SHADERC_ONLINE)
	printk("[YKTL] a53 shaders: %u compiled on the board"
#if defined(CONFIG_YAKOGL_PRECOMPILED_SHADERS)
	       ", %u taken from the precompiled table"
#endif
	       "\n",
	       shc_online_compiler_runs()
#if defined(CONFIG_YAKOGL_PRECOMPILED_SHADERS)
	       , shc_precompiled_hits()
#endif
	       );
#endif
}

static int tl_entry(void)
{
	sup_timeline_mark(SUP_TL_ENTRY);
	return 0;
}
SYS_INIT(tl_entry, PRE_KERNEL_1, 0);

static int tl_kernel(void)
{
	sup_timeline_mark(SUP_TL_KERNEL);
	return 0;
}
SYS_INIT(tl_kernel, APPLICATION, 0);

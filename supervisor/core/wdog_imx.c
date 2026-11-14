/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * WDOG1 on the Verdin iMX8M Plus: armed by this image as it starts, then fed
 * from a kernel timer (CONFIG_MCUI_IMX_WDOG).
 *
 * Why here: on route 3 no stage before this image arms a watchdog that is
 * still someone's to feed (no U-Boot proper, no Linux), so an image that
 * hangs would hold the board, and the M7 with it, until the power is cut.
 * The AM62P build is in the same position on its loader routes and arms
 * MAIN RTI0 through yakogl (direct.conf, sbl.conf:
 * CONFIG_YAKOGL_AM62P_RTI_SELF_ARM); this is the same arrangement for this
 * SoC.
 *
 * How: the register logic is yakogl's, used directly. yd_imx_wdog_arm() is
 * part of its drivers library (Rust, ip::imx_wdog), which this image links
 * for the display chain already: it opens the CCM's WDOG root and gate,
 * writes WCR for whatever state WDOG1 is found in, reads it back and refuses
 * when the read-back is not what was asked. yakogl's Zephyr side of it
 * (gc_wdog_arm.c) is not used: it belongs to the sample support library of
 * its board layer (CONFIG_YAKOGL_GC_BOARD), which records the result in the
 * SNVS, feeds through the samples' gc_sample.c and stops feeding at a
 * sample's lifetime. What that file does around the call is repeated here:
 *
 *   PRE_KERNEL_1, 1   arm for 60 s with WDOG_B on a timeout (the board's
 *                     reset path: its U-Boot and Linux device trees give
 *                     WDOG1 fsl,ext-reset-output). An image that cannot arm
 *                     its watchdog does not run: the SoC is reset through
 *                     PSCI at once, as yakogl's images and the AM62P's RTI
 *                     arming do.
 *   POST_KERNEL, 0    a 1 s kernel timer services WDOG1 (0x5555, 0xaaaa to
 *                     WSR). The same place the AM62P build feeds from: a
 *                     timer, so a thread that is stuck does not reset the
 *                     board, and a kernel whose timer interrupt has stopped
 *                     does, within 60 s.
 *
 * The feeding has no end by default (CONFIG_MCUI_IMX_WDOG_SECONDS = 0). The
 * AM62P confs bound theirs at an hour, after which the board resets and
 * boots the showcase again. Here that reset is not known to come back: the
 * one time a direct image on this board ran into its bound (yakogl,
 * 2026-10-22) the panel stayed dark until a power cycle, and no warm restart
 * of a direct image has been watched since. Its images have fed without a
 * bound from then on.
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>

#include <yakogl_drivers.h>
#include "wdog_imx.h"

#define WDOG1_PHYS 0x30280000u /* hal_nxp WDOG1_BASE */
#define CCM_PHYS 0x30380000u   /* hal_nxp CCM_BASE */
#define CCM_SIZE 0x10000u      /* TARGET_ROOT[141] ends at 0xc6ff */
#define WDOG_WSR 0x2u
#define WDOG_TIMEOUT_MS 60000u

static mm_reg_t wdog;
static struct yd_imx_wdog_arm arm;
static uint32_t feeds;

/* PSCI SYSTEM_RESET straight through SMC (SMCCC 0x84000009): at PRE_KERNEL_1
 * no reboot driver can be assumed. */
static FUNC_NORETURN void psci_system_reset(void)
{
	register unsigned long x0 __asm__("x0") = 0x84000009UL;

	__asm__ volatile("smc #0" : "+r"(x0) : : "x1", "x2", "x3", "memory");
	for (;;) {
	}
}

static int wdog_arm_init(void)
{
	mm_reg_t ccm;
	int rc;

	device_map(&wdog, WDOG1_PHYS, 0x1000, K_MEM_CACHE_NONE);
	device_map(&ccm, CCM_PHYS, CCM_SIZE, K_MEM_CACHE_NONE);
	rc = yd_imx_wdog_arm(wdog, ccm, WDOG_TIMEOUT_MS, 1u, &arm);
	if (rc != 0) {
		printk("[YKWD] WDOG1 NOT ARMED (rc %d, refusal %u): WCR found 0x%04x read 0x%04x, "
		       "WMCR 0x%04x, flags 0x%x: resetting the SoC now\n",
		       rc, arm.refusal, arm.wcr_found, arm.wcr_now, arm.wmcr_found, arm.flags);
		psci_system_reset();
	}
	return 0;
}
SYS_INIT(wdog_arm_init, PRE_KERNEL_1, 1);

static void feed_tick(struct k_timer *t)
{
#if CONFIG_MCUI_IMX_WDOG_SECONDS > 0
	if (k_uptime_get() >= (int64_t)CONFIG_MCUI_IMX_WDOG_SECONDS * MSEC_PER_SEC) {
		/* The bound: WDOG1 is left alone and resets the board within
		 * its 60 s. One line; nothing after it matters. */
		k_timer_stop(t);
		printk("[YKWD] feeding bound of %d s over after %u feeds; WDOG1 resets the board\n",
		       CONFIG_MCUI_IMX_WDOG_SECONDS, feeds);
		return;
	}
#else
	ARG_UNUSED(t);
#endif
	sys_write16(0x5555, wdog + WDOG_WSR);
	sys_write16(0xaaaa, wdog + WDOG_WSR);
	feeds++;
}
static K_TIMER_DEFINE(feeder, feed_tick, NULL);

static int wdog_feed_start(void)
{
	k_timer_start(&feeder, K_SECONDS(1), K_SECONDS(1));
	return 0;
}
SYS_INIT(wdog_feed_start, POST_KERNEL, 0);

void wdog_imx_report(void)
{
	static bool said;

	if (said) {
		return;
	}
	said = true;
	printk("[YKWD] WDOG1 armed: WCR 0x%04x -> 0x%04x (%s), WMCR 0x%04x, flags 0x%x, expiry %u ms; "
	       "fed every second, %u so far, bound %d s (0: none)\n",
	       arm.wcr_found, arm.wcr_now,
	       (arm.flags & YD_IMX_WDOG_WAS_RUNNING) != 0u ? "was running" : "was stopped",
	       arm.wmcr_found, arm.flags, arm.timeout_ms, feeds, CONFIG_MCUI_IMX_WDOG_SECONDS);
}

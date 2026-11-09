/* SPDX-License-Identifier: Apache-2.0
 *
 * Hardware bring-up diagnostics: is the system timer ticking, does its
 * interrupt reach the VIM, what does TISCI say about it.  Output goes to the
 * console (RAM console -> remoteproc trace0 when loaded from Linux).
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/printk.h>
#include <mcui/tisci_poll.h>

#define VIM_BASE   DT_REG_ADDR(DT_INST(0, ti_vim))
#define TIMER_BASE DT_REG_ADDR(DT_INST(0, ti_am654_timer))
#define TIMER_IRQ  DT_IRQ_BY_IDX(DT_INST(0, ti_am654_timer), 0, irq)
#define TIMER_DEV  35 /* AM62P MCU_TIMER0 */

static int diag_init(void)
{
	const struct device *tisci = DEVICE_DT_GET_ONE(mcui_tisci_poll);
	bool on = false;
	uint64_t hz = 0;

	printk("DIAG: VIM @%08lx PID=%08x INFO=%08x\n", (unsigned long)VIM_BASE,
	       sys_read32(VIM_BASE), sys_read32(VIM_BASE + 4));
	if (device_is_ready(tisci)) {
		int rc = mcui_tisci_device_is_on(tisci, TIMER_DEV, &on);

		printk("DIAG: TISCI dev %u is_on=%d (rc %d)\n", TIMER_DEV, on, rc);
		rc = mcui_tisci_clock_get_freq(tisci, TIMER_DEV, 2, &hz);
		printk("DIAG: TISCI dev %u clk 2 = %llu Hz (rc %d), Zephyr assumes %u\n", TIMER_DEV,
		       (unsigned long long)hz, rc, CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC);
	} else {
		printk("DIAG: TISCI not ready\n");
	}
	printk("DIAG: timer @%08lx TIDR=%08x TCLR=%08x TCRR=%08x TLDR=%08x TMAR=%08x IRQEN=%08x\n",
	       (unsigned long)TIMER_BASE, sys_read32(TIMER_BASE), sys_read32(TIMER_BASE + 0x38),
	       sys_read32(TIMER_BASE + 0x3c), sys_read32(TIMER_BASE + 0x40),
	       sys_read32(TIMER_BASE + 0x4c), sys_read32(TIMER_BASE + 0x2c));

	uint32_t c0 = k_cycle_get_32();
	int64_t u0 = k_uptime_get();
	uint32_t t0 = sys_read32(TIMER_BASE + 0x3c);

	for (volatile uint32_t spin = 0; spin < 2000000U; spin++) {
	}
	uint32_t c1 = k_cycle_get_32();
	int64_t u1 = k_uptime_get();
	uint32_t t1 = sys_read32(TIMER_BASE + 0x3c);

	printk("DIAG: spin: cycles %u -> %u (d=%u), TCRR d=%u, uptime %lld -> %lld ms\n", c0, c1,
	       c1 - c0, t1 - t0, (long long)u0, (long long)u1);

	uint32_t grp = TIMER_IRQ / 32U, bit = TIMER_IRQ % 32U;
	mem_addr_t g = VIM_BASE + 0x400 + grp * 0x20;
	uint32_t cpsr;

	__asm__ volatile("mrs %0, cpsr" : "=r"(cpsr));
	printk("DIAG: CPSR=%08x (I=%u F=%u mode=%x)\n", cpsr, (cpsr >> 7) & 1, (cpsr >> 6) & 1,
	       cpsr & 0x1f);
	printk("DIAG: timer irq %u: VIM grp %u RAW=%08x STS=%08x EN=%08x (bit %u) IRQGSTS=%08x\n",
	       TIMER_IRQ, grp, sys_read32(g), sys_read32(g + 4), sys_read32(g + 8), bit,
	       sys_read32(VIM_BASE + 0x10));
	printk("DIAG: after spin: TMAR=%08x TCRR=%08x IRQSTATUS_RAW=%08x IRQSTATUS=%08x IRQEN=%08x\n",
	       sys_read32(TIMER_BASE + 0x4c), sys_read32(TIMER_BASE + 0x3c),
	       sys_read32(TIMER_BASE + 0x24), sys_read32(TIMER_BASE + 0x28),
	       sys_read32(TIMER_BASE + 0x2c));
	for (uint32_t i = 0; i < 16; i++) {
		uint32_t raw = sys_read32(VIM_BASE + 0x400 + i * 0x20);

		if (raw) {
			printk("DIAG: VIM grp %u RAW=%08x\n", i, raw);
		}
	}
	printk("DIAG: k_sleep(100 ms) at uptime %lld ms ...\n", (long long)k_uptime_get());
	k_sleep(K_MSEC(100));
	printk("DIAG: ... woke at %lld ms\n", (long long)k_uptime_get());
	return 0;
}

SYS_INIT(diag_init, POST_KERNEL, 95);

/* Independent heartbeat: proves the scheduler/timer keep working even if the
 * main loop stalls, and gives a timeline in the trace.
 */
static void heartbeat(void *a, void *b, void *c)
{
	uint32_t n = 0;

	for (;;) {
		k_sleep(K_MSEC(10));
		if (++n % 200 == 0) {
			printk("HB %u uptime=%lld ms\n", n / 200, (long long)k_uptime_get());
		}
	}
}

K_THREAD_DEFINE(diag_hb_tid, 1024, heartbeat, NULL, NULL, NULL, 5, 0, 0);

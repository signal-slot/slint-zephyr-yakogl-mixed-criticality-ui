/* SPDX-License-Identifier: Apache-2.0
 *
 * AM62Px MCU R5F: put the system-tick DM timer into non-posted mode before
 * the Zephyr ti_dmtimer driver programs it.
 *
 * Measured on the Verdin AM62P: MCU_TIMER0 comes up with TSICR.POSTED = 1.
 * In posted mode back-to-back writes to TCLR are dropped unless the writer
 * waits for TWPS, which the generic driver does not do; the result was
 * TCLR = ST|AR with CE lost, so the match interrupt never fired and the
 * kernel never ticked.  Runs at PRE_KERNEL_1 after the TISCI client has
 * powered the timer (device 35) and before PRE_KERNEL_2 timer init.
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/devicetree.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/printk.h>
#include <zephyr/drivers/interrupt_controller/intc_vim.h>

#include "boot_marker.h"

/*
 * The VIM is not reset when Linux remoteproc restarts this core: an IRQ that
 * was in service when the core was stopped stays "active" and blocks every
 * interrupt of equal or lower priority in the next firmware instance.  Clear
 * all enables and acknowledge any active IRQ/FIQ before drivers connect
 * their interrupts (runs right after the arch-level VIM init).
 */
/* Bring-up visibility: dump SCTLR and the first MPU regions as programmed. */
static int am62px_mpu_dump(void)
{
	uint32_t sctlr, rgnr_saved;

	__asm__ volatile("mrc p15, 0, %0, c1, c0, 0" : "=r"(sctlr));
	__asm__ volatile("mrc p15, 0, %0, c6, c2, 0" : "=r"(rgnr_saved));
#if CONFIG_LOG_DEFAULT_LEVEL >= 4
	/* bring-up only: nine polled 115200 Bd lines, about 60 ms, are on the
	 * way to the safety layer's first picture */
	printk("am62px: SCTLR=%08x (M=%u C=%u I=%u BR=%u)\n", sctlr, sctlr & 1,
	       (sctlr >> 2) & 1, (sctlr >> 12) & 1, (sctlr >> 17) & 1);
	for (uint32_t r = 0; r < 8; r++) {
		uint32_t base, size, acc;

		__asm__ volatile("mcr p15, 0, %0, c6, c2, 0" :: "r"(r));
		__asm__ volatile("mrc p15, 0, %0, c6, c1, 0" : "=r"(base));
		__asm__ volatile("mrc p15, 0, %0, c6, c1, 2" : "=r"(size));
		__asm__ volatile("mrc p15, 0, %0, c6, c1, 4" : "=r"(acc));
		if (size & 1) {
			printk("am62px: MPU[%u] base=%08x size=%08x (2^%u) acc=%08x\n", r, base, size,
			       ((size >> 1) & 0x1f) + 1, acc);
		}
	}
	__asm__ volatile("mcr p15, 0, %0, c6, c2, 0" :: "r"(rgnr_saved));
#else
	ARG_UNUSED(sctlr);
	ARG_UNUSED(rgnr_saved);
#endif
	am62px_boot_marker('M');
	return 0;
}

SYS_INIT(am62px_mpu_dump, PRE_KERNEL_1, 70);

#if DT_HAS_COMPAT_STATUS_OKAY(ti_vim)
/* VIM_IRQVEC .. VIM_INTR_EN_CLR(g): <zephyr/drivers/interrupt_controller/intc_vim.h> */
#define VIM_GROUPS      (CONFIG_NUM_IRQS / 32)


static int am62px_vim_cleanup(void)
{
	am62px_boot_marker('V');
	uint32_t act_irq = sys_read32(VIM_ACTIRQ), act_fiq = sys_read32(VIM_ACTFIQ);

	for (uint32_t g = 0; g < VIM_GROUPS; g++) {
		sys_write32(0xffffffffU, VIM_INTR_EN_CLR(g));
		sys_write32(0xffffffffU, VIM_STS(g));
	}
	/* a write to the vector register signals end-of-interrupt; unwind any depth */
	for (int i = 0; i < 16; i++) {
		sys_write32(0, VIM_IRQVEC);
		sys_write32(0, VIM_FIQVEC);
	}
	if ((act_irq | act_fiq) & BIT(31)) {
		printk("am62px: VIM had a stale active interrupt (ACTIRQ %08x ACTFIQ %08x), cleared\n",
		       act_irq, act_fiq);
	}
	return 0;
}

SYS_INIT(am62px_vim_cleanup, PRE_KERNEL_1, 0);
#endif

#if DT_HAS_COMPAT_STATUS_OKAY(ti_am654_timer)
#define TIMER_BASE DT_REG_ADDR(DT_INST(0, ti_am654_timer))
#define TSICR      0x54
#define TSICR_POSTED BIT(2)
#define TWPS       0x48

static int am62px_timer_nonposted(void)
{
	uint32_t tsicr = sys_read32(TIMER_BASE + TSICR);

	/* wait for any pending posted write before switching modes */
	for (int i = 0; i < 1000 && sys_read32(TIMER_BASE + TWPS); i++) {
	}
	sys_write32(tsicr & ~TSICR_POSTED, TIMER_BASE + TSICR);
	printk("am62px: timer @%08lx TSICR %08x -> %08x (non-posted)\n", (unsigned long)TIMER_BASE,
	       tsicr, sys_read32(TIMER_BASE + TSICR));
	return 0;
}

SYS_INIT(am62px_timer_nonposted, PRE_KERNEL_1, 85);
#endif

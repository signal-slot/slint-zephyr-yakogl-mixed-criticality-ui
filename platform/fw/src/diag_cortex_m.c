/* SPDX-License-Identifier: Apache-2.0 */
/* Bring-up on a Cortex-M with the RAM console: what the core's fault
 * registers say when the kernel stops, beside Zephyr's own report. An
 * imprecise bus fault has no address; the M7's ABFSR at least names the bus.
 */
#include <zephyr/kernel.h>
#include <zephyr/fatal.h>
#include <zephyr/sys/printk.h>
#include <cmsis_core.h>
#include <zephyr/init.h>
#include <zephyr/devicetree.h>
#include <string.h>

/* The RAM console's buffer starts as whatever the DDR held: zero it before the
 * console's first character, so that a reader on the other core finds the
 * text's end. */
static int ram_console_clear(void)
{
	memset((void *)DT_REG_ADDR(DT_CHOSEN(zephyr_ram_console)), 0,
	       DT_REG_SIZE(DT_CHOSEN(zephyr_ram_console)));
	return 0;
}
SYS_INIT(ram_console_clear, PRE_KERNEL_1, 0);

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);
	printk("DIAG: reason %u CFSR %08x HFSR %08x BFAR %08x MMFAR %08x SHCSR %08x ICSR %08x\n",
	       reason, (uint32_t)SCB->CFSR, (uint32_t)SCB->HFSR, (uint32_t)SCB->BFAR,
	       (uint32_t)SCB->MMFAR, (uint32_t)SCB->SHCSR, (uint32_t)SCB->ICSR);
	printk("DIAG: ABFSR %08x AFSR %08x FPCCR %08x FPCAR %08x CCR %08x uptime %u ms\n",
	       *(volatile uint32_t *)0xE000EFA8, (uint32_t)SCB->AFSR, (uint32_t)FPU->FPCCR,
	       (uint32_t)FPU->FPCAR, (uint32_t)SCB->CCR, k_uptime_get_32());
	for (int i = 0; i < 8; i++) {
		printk("DIAG: NVIC[%d] ISER %08x ISPR %08x IABR %08x\n", i,
		       (uint32_t)NVIC->ISER[i], (uint32_t)NVIC->ISPR[i], (uint32_t)NVIC->IABR[i]);
	}
	for (;;) {
	}
}

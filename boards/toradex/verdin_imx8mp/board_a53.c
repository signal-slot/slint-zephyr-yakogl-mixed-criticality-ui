/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Verdin iMX8M Plus, A53 cluster: what a kexec from Linux leaves behind.
 *
 * Linux runs the GICv3 CPU interface in split EOI/deactivate mode
 * (ICC_CTLR_EL1.EOImode = 1) and does not restore it before jumping to a new
 * image. Zephyr's GIC driver never writes ICC_CTLR_EL1 and ends an interrupt
 * with ICC_EOIR1 only, so in that mode every interrupt stays active after its
 * first delivery: the system timer ticks once and the kernel hangs in its
 * first timed wait. Put the interface back into the reset mode on the boot
 * CPU (the secondary CPUs come out of PSCI CPU_ON with reset state). The same
 * fix lives in yakogl's driver/soc/ti/k3/am62px/soc_a53.c for the AM62P; the i.MX8MP A53 SoC
 * is Zephyr's own, so it goes in the board extension here.
 */
#include <zephyr/kernel.h>
#include <zephyr/arch/arm64/lib_helpers.h>
#include <zephyr/sys/barrier.h>

#define ICC_CTLR_EL1_EOIMODE BIT(1)

void board_early_init_hook(void)
{
	if (read_sysreg(ICC_SRE_EL1) & BIT(0)) {
		uint64_t ctlr = read_sysreg(ICC_CTLR_EL1);

		if (ctlr & ICC_CTLR_EL1_EOIMODE) {
			write_sysreg(ctlr & ~ICC_CTLR_EL1_EOIMODE, ICC_CTLR_EL1);
			barrier_isync_fence_full();
		}
	}
}

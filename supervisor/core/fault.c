/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Fatal error policy: a fault in an application thread
 * terminates that application only.  A fault anywhere else is a Supervisor
 * failure and is left to the second-stage recovery owned by the R5F.
 */

#include "supervisor.h"
#include <zephyr/fatal.h>
#include <zephyr/logging/log.h>
#include <zephyr/logging/log_ctrl.h>
#include <zephyr/linker/linker-defs.h>
#ifdef CONFIG_SOC_AM62PX_A53_FEED_INHERITED_WDT
#include <soc_a53_wdt.h>
#endif

LOG_MODULE_REGISTER(fault, CONFIG_MCUI_LOG_LEVEL);

void k_sys_fatal_error_handler(unsigned int reason, const struct arch_esf *esf)
{
	ARG_UNUSED(esf);
	struct app_slot *s = app_slot_by_thread(k_current_get());

	if (s != NULL && reason != K_ERR_KERNEL_PANIC) {
#if defined(CONFIG_ARM64)
		/* SPSR_EL1.M[3:0] == 0b0000 => the exception was taken from EL0 */
		bool user = (esf != NULL) ? ((esf->spsr & 0xF) == 0) : false;
#else
		bool user = (k_current_get()->base.user_options & K_USER) != 0;
#endif

		LOG_WRN("app fault: slot %d [%s] thread %p reason %u (%s mode) -> terminating app only",
			s->index, s->manifest.app_id, k_current_get(), reason,
			user ? "user" : "kernel");
#if defined(CONFIG_ARM64)
		/* where in the package: offset into its .text (objdump -d <app>.llext) */
		if (esf != NULL && s->ext != NULL) {
			uintptr_t pc = esf->elr, base = (uintptr_t)s->ext->mem[LLEXT_MEM_TEXT];

			if (pc >= base && pc < base + s->ext->mem_size[LLEXT_MEM_TEXT]) {
				LOG_WRN("  pc at .text+0x%lx (lr .text+0x%lx)", (unsigned long)(pc - base),
					(unsigned long)(esf->lr - base));
			} else {
				LOG_WRN("  pc 0x%lx outside app text (lr 0x%lx)", (unsigned long)pc,
					(unsigned long)esf->lr);
			}
		}
#endif
		if (!user) {
			/* A fault while servicing this app's syscall is a Supervisor bug;
			 * still contain it to the app, but make it visible.
			 */
			LOG_ERR("fault occurred in kernel mode on behalf of app: check syscall handlers");
		}
		app_fault_from_exception(s, reason);
		/* Returning lets z_fatal_error() abort the faulting thread. */
		return;
	}

	LOG_PANIC();
	LOG_ERR("FATAL: fault in Supervisor context (thread %p, reason %u). "
		"Halting A53; R5F heartbeat monitor performs second-stage recovery.",
		k_current_get(), reason);
#if defined(CONFIG_ARM64)
	/* The words around the faulting instruction, when it lies in the
	 * Supervisor's own text: an "unknown reason" exception there means the
	 * instruction in memory is not the one in the ELF (text corrupted). */
	if (esf != NULL && esf->elr >= (uintptr_t)__text_region_start + 8 &&
	    esf->elr + 12 <= (uintptr_t)__text_region_end) {
		const uint32_t *pc = (const uint32_t *)(esf->elr & ~3ULL);

		LOG_ERR("  text at pc-8: %08x %08x [%08x] %08x %08x", pc[-2], pc[-1], pc[0], pc[1],
			pc[2]);
	}
#endif
#ifdef CONFIG_SOC_AM62PX_A53_FEED_INHERITED_WDT
	/* k_fatal_halt() stops this CPU only; the timer feeding the inherited
	 * RTI watchdog would keep running on the others and the SoC would hang
	 * until someone cuts the power. Hand the watchdog back instead.
	 */
	soc_am62px_inherited_wdt_release();
#endif
	k_fatal_halt(reason);
}

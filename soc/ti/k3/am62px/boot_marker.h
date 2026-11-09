/* SPDX-License-Identifier: Apache-2.0
 *
 * Boot-progress markers written to the first bytes of the RAM console buffer
 * so Linux (remoteproc trace0) can tell how far the R5F got even when the
 * console never comes up.  Each stage owns one slot: H = soc_early_init_hook,
 * V = first PRE_KERNEL_1 init (after MPU init), M = MPU dump done.
 */
#ifndef AM62PX_BOOT_MARKER_H
#define AM62PX_BOOT_MARKER_H
#include <zephyr/devicetree.h>

#if DT_HAS_CHOSEN(zephyr_ram_console)
#define AM62PX_RC_BASE DT_REG_ADDR(DT_CHOSEN(zephyr_ram_console))
static inline void am62px_boot_marker(char stage)
{
	volatile char *p = (volatile char *)AM62PX_RC_BASE;
	int slot = (stage == 'H') ? 0 : (stage == 'V') ? 1 : 2;

	/* Only while the console has not started writing here: the trace is read
	 * as a C string by Linux, so never place a NUL after live text.
	 */
	if (p[slot] == 0 || p[slot] == 'H' || p[slot] == 'V' || p[slot] == 'M') {
		p[slot] = stage;
	}
	__asm__ volatile("dsb" ::: "memory");
}
#else
static inline void am62px_boot_marker(char stage) { (void)stage; }
#endif
#endif

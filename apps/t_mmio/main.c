/* SPDX-License-Identifier: Apache-2.0 */
/* tries to poke the UART (a peripheral MMIO) directly */
#include <mcui_app.h>
#ifndef MCUI_TEST_MMIO_ADDR
#define MCUI_TEST_MMIO_ADDR 0x09000000UL /* PL011 on QEMU virt; GICD on AM62P would be 0x01800000 */
#endif
int cluster_app_main(const struct cluster_app_context *ctx)
{
	mcui_heap_init(ctx);
	mcui_logf("mmio: writing to peripheral register");
	volatile uint32_t *uart = (volatile uint32_t *)MCUI_TEST_MMIO_ADDR;
	*uart = 'X';
	mcui_logf("mmio: UNREACHABLE");
	return 0;
}

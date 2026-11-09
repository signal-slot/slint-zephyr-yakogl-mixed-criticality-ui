/* SPDX-License-Identifier: Apache-2.0
 *
 * Minimal Linux-remoteproc resource table for the AM62Px MCU R5F.
 *
 * The k3_r5 remoteproc driver refuses to boot an ELF without a
 * ".resource_table" section.  This table is self-contained (no OpenAMP
 * dependency) and, when the Zephyr RAM console is enabled, publishes its
 * buffer as an RSC_TRACE entry so the firmware log can be read from Linux:
 *   /sys/kernel/debug/remoteproc/remoteprocN/trace0
 */
#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <stdint.h>

#define RSC_TRACE 2U

struct fw_rsc_trace {
	uint32_t type;
	uint32_t da;
	uint32_t len;
	uint32_t reserved;
	uint8_t name[32];
};

struct am62px_rsc_table {
	uint32_t ver;
	uint32_t num;
	uint32_t reserved[2];
#if defined(CONFIG_RAM_CONSOLE)
	uint32_t offset[1];
	struct fw_rsc_trace trace;
#endif
};

#if defined(CONFIG_RAM_CONSOLE)
extern char ram_console_buf[CONFIG_RAM_CONSOLE_BUFFER_SIZE];
#endif

const struct am62px_rsc_table Z_GENERIC_SECTION(.resource_table) am62px_resource_table = {
	.ver = 1,
#if defined(CONFIG_RAM_CONSOLE)
	.num = 1,
	.offset = { offsetof(struct am62px_rsc_table, trace) },
	.trace = {
		.type = RSC_TRACE,
		.da = (uint32_t)ram_console_buf,
		.len = CONFIG_RAM_CONSOLE_BUFFER_SIZE,
		.name = "mcui_fw_log",
	},
#else
	.num = 0,
#endif
};

/* SPDX-License-Identifier: Apache-2.0 */
/* AM62Px MCU R5F linker script (mirrors soc/ti/k3/common/cortex_r/linker.ld) */

#include <zephyr/arch/arm/cortex_a_r/scripts/linker.ld>

#ifdef CONFIG_SOC_AM62PX_BOOT_SPRINGBOARD
ENTRY(__boot_spring)
#endif

SECTIONS
{
#if defined(CONFIG_OPENAMP_RSC_TABLE) || defined(CONFIG_SOC_AM62PX_RSC_TABLE)
	SECTION_PROLOGUE(.resource_table,, SUBALIGN(4))
	{
		KEEP(*(.resource_table*))
	} GROUP_LINK_IN(RSC_TABLE)
#endif

#ifdef CONFIG_SOC_AM62PX_BOOT_SPRINGBOARD
	SECTION_PROLOGUE(boot_start,, SUBALIGN(4))
	{
		KEEP(*(.boot_section._start))
		KEEP(*(.boot_section*))
	} GROUP_LINK_IN(ATCM)
#endif
}

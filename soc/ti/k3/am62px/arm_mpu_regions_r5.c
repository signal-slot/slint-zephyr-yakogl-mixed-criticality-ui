/* SPDX-License-Identifier: Apache-2.0
 *
 * AM62Px MCU R5F static MPU map -- documentation copy of what boot_r5.S
 * programs before Zephyr starts (CONFIG_ARM_MPU_SKIP_ARCH_INIT keeps it).
 *
 * With the I/D caches enabled (CONFIG_CACHE_MANAGEMENT) every address that is
 * not covered by a Device region is fetched as Normal cacheable memory: a
 * 32-byte line fill from the secure proxy caused a Synchronous External Abort
 * on the first TISCI access.  Region 0 therefore marks the whole peripheral
 * half of the map (0x0-0x7FFFFFFF, incl. the TCMs) as shareable Device, XN;
 * the higher-numbered DDR region and the devicetree memory-region entries
 * (RSC_TABLE cacheable, RAM_CONSOLE non-cacheable) override it where needed.
 */
#include <zephyr/arch/arm/mpu/arm_mpu_mem_cfg.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel.h>
#include <zephyr/arch/arm/mpu/arm_mpu.h>

#ifdef CONFIG_USERSPACE
#define PERM_Msk P_RW_U_RO_Msk
#else
#define PERM_Msk P_RW_U_NA_Msk
#endif

#define DDR_ATTR {NORMAL_OUTER_INNER_WRITE_BACK_WRITE_READ_ALLOCATE_NON_SHAREABLE | PERM_Msk}

/* ARMv7-R regions must be naturally aligned, so the 12 MiB Zephyr image
 * window at 0x9ba00000 (Linux carveout mcu_r5fss0_core0_memory) is covered by
 * 2 MiB + 4 MiB + 8 MiB regions; the last one also spans the 0x9c600000 link
 * shared memory, which a devicetree memory-attr region turns non-cacheable.
 */
BUILD_ASSERT(DT_CHOSEN_SRAM_ADDR == 0x9ba00000, "MPU map assumes the Zephyr image at 0x9ba00000");

static const struct arm_mpu_region mpu_regions[] = {
	MPU_REGION_ENTRY("Device", 0x0, REGION_2G, {MPU_RASR_S_Msk | NOT_EXEC | PERM_Msk}),
	MPU_REGION_ENTRY("DDR_A", 0x9ba00000, REGION_2M, DDR_ATTR),
	MPU_REGION_ENTRY("DDR_B", 0x9bc00000, REGION_4M, DDR_ATTR),
	MPU_REGION_ENTRY("DDR_C", 0x9c000000, REGION_8M, DDR_ATTR),
	/* RAM console: Linux reads it through the remoteproc trace, so it must never
	 * sit in the R5F data cache (static here, independent of DT memory-attr).
	 */
	MPU_REGION_ENTRY("RAM_CONSOLE", 0x9b910000, REGION_64K,
			 {NORMAL_OUTER_INNER_NON_CACHEABLE_NON_SHAREABLE | NOT_EXEC | PERM_Msk}),
	MPU_REGION_ENTRY("LINK_SHM", 0x9c600000, REGION_2M,
			 {NORMAL_OUTER_INNER_NON_CACHEABLE_NON_SHAREABLE | PERM_Msk}),
	/* the springboard itself runs from ATCM after enabling the MPU */
	MPU_REGION_ENTRY("ATCM", 0x0, REGION_32K, DDR_ATTR),
};

const struct arm_mpu_config mpu_config = {
	.num_regions = ARRAY_SIZE(mpu_regions),
	.mpu_regions = mpu_regions,
};

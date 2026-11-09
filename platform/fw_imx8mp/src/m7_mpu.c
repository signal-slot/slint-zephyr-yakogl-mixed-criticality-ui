/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Give the M7 the cacheability its DDR map needs (see src/m7_mem.h).
 *
 * The SoC's static MPU table (zephyr/soc/nxp/imx/imx8m/m7/mpu_regions.c)
 * leaves 0x8000_0000..0xBFFF_FFFF normal *non-cacheable* (region 5) and, for
 * CONFIG_CODE_DDR, marks only the first 4 MiB cacheable again (region 6).
 * That 4 MiB was sized for a whole NXP SDK image; a Slint safety layer needs
 * more than that for its heap alone, and its software renderer reads back
 * every framebuffer pixel it blends, so running either out of non-cacheable
 * DDR would cost a full DDR round trip per access.
 *
 * ARMv7-M resolves overlapping MPU regions in favour of the highest region
 * number, and the SoC table uses 0..6 of the 16 regions the M7 implements, so
 * two more regions say it: the whole 32 MiB carveout becomes write-back
 * cacheable, then the 32 KiB that Linux polls (the status block and the log
 * ring) is carved back out as non-cacheable. The framebuffers stay cacheable
 * and are flushed once per frame by their writers.
 *
 * Then the caches are turned on, which on this SoC nobody else does.
 * soc/nxp/imx/imx8m/m7/soc.c has no cache init at all -- compare
 * soc/nxp/imx/imx9/imx95/m7/soc.c, whose soc_early_init_hook() calls
 * sys_cache_data_enable() and sys_cache_instr_enable(). Without this the M7
 * runs entirely out of DDR, instruction fetches included. Measured on the
 * board before the call was added: a full Slint redraw of the safety layer
 * took 378 ms and compositing one 1280x800 frame took 519 ms, about 15 MB/s
 * of memory traffic. The order matters -- the MPU has to say which regions
 * are cacheable before the D-cache starts using them.
 *
 * Zephyr now enables the caches itself in soc_early_init_hook() (since
 * c162980efd9, 2026-02-05, in the pinned revision). This file keeps its own
 * enable, after its own MPU map; the two are written not to fight.
 */

#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/arch/arm/mpu/arm_mpu.h>
#include <zephyr/cache.h>
#include <cmsis_core.h>
#include "m7_mem.h"

/* An ARMv7-M region is a power of two, aligned to its own size. */
#define M7_MPU_CHECK(base, size, what)                                                             \
	BUILD_ASSERT(((size) & ((size) - 1u)) == 0u, what " size must be a power of two");         \
	BUILD_ASSERT(((base) & ((size) - 1u)) == 0u, what " base must be aligned to its size")

M7_MPU_CHECK(M7_CACHEABLE_BASE, M7_CACHEABLE_SIZE, "cacheable window");
M7_MPU_CHECK(M7_UNCACHED_BASE, M7_UNCACHED_SIZE, "uncached window");

/* ARM_MPU_REGION_SIZE_* are the encoded log2(size) - 1. */
#define M7_MPU_SIZE_ENC(size) (__builtin_ctz(size) - 1u)

static void m7_mpu_set(uint8_t region, uint32_t base, uint32_t size_enc, uint32_t cacheable)
{
	MPU->RNR = region;
	MPU->RBAR = base & MPU_RBAR_ADDR_Msk;
	/* XN=0, full access, TEX=0, S=0, C=B=cacheable: normal memory,
	 * write-back write-allocate when cacheable, plain normal when not.
	 */
	MPU->RASR = ARM_MPU_RASR(0, ARM_MPU_AP_FULL, 0, 0, cacheable, cacheable, 0, size_enc);
}

static int m7_mpu_init(void)
{
	const uint8_t first = mpu_config.num_regions;
	const uint8_t have = (MPU->TYPE & MPU_TYPE_DREGION_Msk) >> MPU_TYPE_DREGION_Pos;

	/*
	 * The earliest thing this firmware can say about itself. The console
	 * does not exist yet -- the banner is printed by the main thread, much
	 * later -- so an image that dies anywhere before that is silent, and
	 * the status page then still holds whatever the PREVIOUS firmware left
	 * there, which reads as "nothing happened". One store fixes that. It
	 * needs no driver and no kernel service: 0x8100_0000 is plain normal
	 * memory under the SoC's own static MPU table, above the 4 MiB it maps
	 * cacheable, so this lands in DDR immediately.
	 */
	M7_STATUS->boot_mark = M7_BOOT_MPU_ENTER;

	if (first + 2u > have) {
		printk("m7_mpu: need 2 spare MPU regions, %u of %u used\n", first, have);
		return -ENOSPC;
	}

	/*
	 * The caches come off across the region change and go back on after.
	 * While the MPU is disabled the ARMv7-M default map applies, which
	 * calls 0x8000_0000 write-through where the regions here call it
	 * write-back; holding lines under one attribute and then changing it
	 * is exactly the mismatch the architecture leaves unpredictable. At
	 * boot the cache is nearly empty, so this costs almost nothing, and
	 * SCB_DisableDCache cleans and invalidates on the way out.
	 *
	 * It is also needed because Zephyr enables the caches in
	 * soc_early_init_hook(), which runs before any SYS_INIT, so without this
	 * they would already be on at this point. SCB_EnableDCache
	 * returns early when the cache is enabled, so the two never fight.
	 */
	sys_cache_data_disable();
	sys_cache_instr_disable();

	ARM_MPU_Disable();
	m7_mpu_set(first, M7_CACHEABLE_BASE, M7_MPU_SIZE_ENC(M7_CACHEABLE_SIZE), 1u);
	m7_mpu_set(first + 1u, M7_UNCACHED_BASE, M7_MPU_SIZE_ENC(M7_UNCACHED_SIZE), 0u);
	ARM_MPU_Enable(MPU_CTRL_PRIVDEFENA_Msk);

	sys_cache_instr_enable();
	sys_cache_data_enable();

	M7_STATUS->boot_mark |= M7_BOOT_MPU_DONE;

	/* PRE_KERNEL_1 priority 0 runs before the console, so this line is for
	 * anyone attaching a debugger; main() reports the same state to the log.
	 */
	printk("m7_mpu: region %u = %#x +%u MiB cacheable, region %u = %#x +%u KiB uncached\n",
	       first, M7_CACHEABLE_BASE, M7_CACHEABLE_SIZE / (1024u * 1024u), first + 1u,
	       M7_UNCACHED_BASE, M7_UNCACHED_SIZE / 1024u);
	return 0;
}

/* After the arch MPU init (kernel pre-init), before any driver runs. */
SYS_INIT(m7_mpu_init, PRE_KERNEL_1, 0);

void m7_mpu_report(void)
{
	const uint8_t first = mpu_config.num_regions;

	for (uint8_t r = first; r < first + 2u; r++) {
		uint32_t rasr;

		MPU->RNR = r;
		rasr = MPU->RASR;
		printk("m7_mpu: region %u base %#010x size %u KiB C=%u B=%u enabled=%u\n", r,
		       (unsigned int)(MPU->RBAR & MPU_RBAR_ADDR_Msk),
		       (unsigned int)((2u << ((rasr & MPU_RASR_SIZE_Msk) >> MPU_RASR_SIZE_Pos)) /
				      1024u),
		       (rasr & MPU_RASR_C_Msk) != 0u, (rasr & MPU_RASR_B_Msk) != 0u,
		       (rasr & MPU_RASR_ENABLE_Msk) != 0u);
	}
	printk("m7_mpu: MPU %s, D-cache %s, I-cache %s\n",
	       (MPU->CTRL & MPU_CTRL_ENABLE_Msk) ? "on" : "OFF",
	       (SCB->CCR & SCB_CCR_DC_Msk) ? "on" : "OFF",
	       (SCB->CCR & SCB_CCR_IC_Msk) ? "on" : "OFF");
}

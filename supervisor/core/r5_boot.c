/* SPDX-License-Identifier: Apache-2.0
 *
 * Boot the MCU R5F platform firmware from the A53 Supervisor via TISCI
 * (Phase 1: U-Boot has no rproc command on Torizon, so U-Boot only places the
 * blobs in DDR and the Supervisor does what the Linux k3_r5 remoteproc driver
 * does):
 *
 *   U-Boot:  ext4load ... 0x9b900000 r5_ddr.bin   (image, natural addresses)
 *            ext4load ... 0x9b880000 r5_tcm.bin   (springboard for TCM address 0)
 *
 * Sequence (mirrors ti_k3_r5_remoteproc.c for a single-core AM62P R5FSS with
 * loczrama = 0, ATCM disabled, BTCM enabled):
 *   1. power on cluster (dev 7) and core (dev 9)
 *   2. PROC_REQUEST(3), PROC_SET_CONFIG(boot vector 0, BTCM_EN, ~ATCM_EN ~TCM_RSTBASE ~LOCKSTEP)
 *   3. PROC_SET_CONTROL(set CORE_HALT), SET_DEVICE_RESETS(9, 0) -> core out of module
 *      reset but halted, TCMs accessible from the A53
 *   4. copy the TCM blob to BTCM (host address 0x79020000 = R5F address 0)
 *   5. PROC_SET_CONTROL(clear CORE_HALT) -> runs
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/device.h>
#include <zephyr/devicetree.h>
#include <zephyr/drivers/firmware/tisci/tisci.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/kernel/internal/mm.h>
#include <zephyr/arch/arm64/arm_mem.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/cache.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include "supervisor.h"

LOG_MODULE_REGISTER(r5_boot, CONFIG_MCUI_LOG_LEVEL);

#define R5_CLUSTER_DEV 7
#define R5_CORE_DEV    9
#define R5_PROC_ID     3
#define R5_BTCM_PA     0x79020000UL
#define R5_TCM_SIZE    (32 * 1024)

#define PROC_BOOT_CFG_FLAG_R5_TEINIT      0x00000200
#define PROC_BOOT_CFG_FLAG_R5_SINGLE_CORE 0x00008000 /* AM62x R5FSS: single-core cluster */
#define PROC_BOOT_CFG_FLAG_R5_TCM_RSTBASE 0x00000800 /* "loczrama": TCM base at reset */
#define PROC_BOOT_CFG_FLAG_R5_BTCM_EN     0x00001000
#define PROC_BOOT_CFG_FLAG_R5_ATCM_EN     0x00002000
#define PROC_BOOT_CTRL_FLAG_R5_CORE_HALT  0x00000001

static const struct device *tisci = DEVICE_DT_GET(DT_NODELABEL(dmsc));
static bool r5_running;

int r5_boot_start(uintptr_t tcm_blob_pa)
{
	int rc;

	if (!device_is_ready(tisci)) {
		const struct device *sp = DEVICE_DT_GET(DT_NODELABEL(secure_proxy_main));

		LOG_ERR("TISCI not ready (init_res %d, initialized %d; secure proxy ready %d)",
			tisci->state->init_res, tisci->state->initialized, device_is_ready(sp));
		return -ENODEV;
	}
	/* Same order as the Linux k3_r5 driver for an AM62x single-core R5FSS
	 * (configure -> prepare -> start).
	 */
	rc = tisci_cmd_get_device(tisci, R5_CLUSTER_DEV);
	if (rc) {
		LOG_ERR("cluster power on failed (%d)", rc);
		return rc;
	}
	rc = tisci_cmd_proc_request(tisci, R5_PROC_ID);
	if (rc) {
		LOG_WRN("proc request failed (%d): already owned?", rc);
	}
	/* configure: halt, then boot vector 0 + TCM layout (BTCM at 0, ATCM off) */
	rc = tisci_cmd_set_proc_boot_ctrl(tisci, R5_PROC_ID, PROC_BOOT_CTRL_FLAG_R5_CORE_HALT, 0);
	if (rc) {
		LOG_ERR("halt failed (%d)", rc);
		return rc;
	}
	rc = tisci_cmd_set_proc_boot_cfg(tisci, R5_PROC_ID, 0,
					 PROC_BOOT_CFG_FLAG_R5_SINGLE_CORE | PROC_BOOT_CFG_FLAG_R5_BTCM_EN,
					 PROC_BOOT_CFG_FLAG_R5_TEINIT | PROC_BOOT_CFG_FLAG_R5_ATCM_EN |
						 PROC_BOOT_CFG_FLAG_R5_TCM_RSTBASE);
	if (rc) {
		LOG_ERR("set boot cfg failed (%d)", rc);
		return rc;
	}
	/* prepare: module reset deassert (power on core) + local reset deassert */
	rc = tisci_cmd_get_device(tisci, R5_CORE_DEV);
	if (rc) {
		LOG_ERR("core power on failed (%d)", rc);
		return rc;
	}
	rc = tisci_cmd_set_device_resets(tisci, R5_CORE_DEV, 0);
	if (rc) {
		LOG_ERR("local reset release failed (%d)", rc);
		return rc;
	}

	static uint8_t tcm_staged[R5_TCM_SIZE] __aligned(8);
	bool tcm_from_staged = false;

#if CONFIG_MCUI_R5_DDR_STAGE_ADDR != 0
	/* The DDR image was staged in ordinary RAM (kexec cannot write the R5F
	 * carveout): copy it to the addresses it is linked for. */
	{
		uint8_t *src = NULL, *dst = NULL;
		uint32_t w0, w1;

		/* Both windows are non-cacheable and unmapped again after the copy:
		 * the staging pages were written by kexec with the MMU off, so a
		 * cached view could serve the lines Linux left behind for those
		 * addresses (a 10 MiB image read as zeros through the identity map),
		 * and two 10 MiB windows exhaust the kernel's virtual space for the
		 * TCM mapping that follows. */
		k_mem_map_phys_bare(&src, CONFIG_MCUI_R5_DDR_STAGE_ADDR,
				    CONFIG_MCUI_R5_DDR_IMAGE_SIZE, K_MEM_ARM_NORMAL_NC | K_MEM_PERM_RW);
		k_mem_map_phys_bare(&dst, CONFIG_MCUI_R5_DDR_IMAGE_ADDR,
				    CONFIG_MCUI_R5_DDR_IMAGE_SIZE, K_MEM_ARM_NORMAL_NC | K_MEM_PERM_RW);
		if (!src || !dst) {
			LOG_ERR("cannot map the R5F image staging/run areas");
			return -ENOMEM;
		}
		memcpy(dst, src, CONFIG_MCUI_R5_DDR_IMAGE_SIZE);
		barrier_dsync_fence_full();
		w0 = ((uint32_t *)dst)[0];
		w1 = ((uint32_t *)dst)[1];
		/* A TCM springboard staged inside this window is taken from it now:
		 * no third mapping (the kernel's virtual space for mappings is
		 * nearly used up by the GPU carveout and the two windows). */
		if (tcm_blob_pa >= CONFIG_MCUI_R5_DDR_STAGE_ADDR &&
		    tcm_blob_pa + R5_TCM_SIZE <=
			    CONFIG_MCUI_R5_DDR_STAGE_ADDR + CONFIG_MCUI_R5_DDR_IMAGE_SIZE) {
			memcpy(tcm_staged, src + (tcm_blob_pa - CONFIG_MCUI_R5_DDR_STAGE_ADDR),
			       R5_TCM_SIZE);
			tcm_from_staged = true;
		}
		k_mem_unmap_phys_bare(dst, CONFIG_MCUI_R5_DDR_IMAGE_SIZE);
		k_mem_unmap_phys_bare(src, CONFIG_MCUI_R5_DDR_IMAGE_SIZE);
		LOG_INF("DDR image copied 0x%x -> 0x%x (%u bytes, first words %08x %08x)",
			CONFIG_MCUI_R5_DDR_STAGE_ADDR, CONFIG_MCUI_R5_DDR_IMAGE_ADDR,
			CONFIG_MCUI_R5_DDR_IMAGE_SIZE, w0, w1);
	}
#endif

	/* TCM is reachable now: place the springboard at R5F address 0 (BTCM) */
	mm_reg_t tcm, blob = 0;

	device_map(&tcm, R5_BTCM_PA, R5_TCM_SIZE, K_MEM_CACHE_NONE);
	if (!tcm_from_staged) {
		device_map(&blob, tcm_blob_pa, R5_TCM_SIZE, K_MEM_CACHE_NONE);
	}
	for (size_t off = 0; off < R5_TCM_SIZE; off += 4) {
		uint32_t w = tcm_from_staged ? *(uint32_t *)(tcm_staged + off)
					     : sys_read32(blob + off);

		sys_write32(w, tcm + off);
	}
	LOG_INF("TCM loaded from 0x%lx (first words %08x %08x)", (unsigned long)tcm_blob_pa,
		sys_read32(tcm), sys_read32(tcm + 4));

	/* start: boot address, then release the halt */
	rc = tisci_cmd_set_proc_boot_cfg(tisci, R5_PROC_ID, 0, 0, 0);
	if (rc) {
		LOG_ERR("set boot address failed (%d)", rc);
		return rc;
	}
	rc = tisci_cmd_set_proc_boot_ctrl(tisci, R5_PROC_ID, 0, PROC_BOOT_CTRL_FLAG_R5_CORE_HALT);
	if (rc) {
		LOG_ERR("run failed (%d)", rc);
		return rc;
	}
	r5_running = true;
	LOG_INF("MCU R5F released (proc %u, dev %u)", R5_PROC_ID, R5_CORE_DEV);
	return 0;
}

bool r5_boot_is_running(void)
{
	return r5_running;
}

#if defined(CONFIG_MCUI_R5_BOOT_AUTO)
static int r5_boot_auto(void)
{
	return r5_boot_start(CONFIG_MCUI_R5_TCM_BLOB_ADDR);
}
/* POST_KERNEL, after TISCI (45) and before the GPU (YakoGL's PowerVR driver,
 * 90): the R5F and its safety picture do not wait for the GPU's bring-up
 * and its firmware (0.42 s after the kernel started, AM62P 2026-11-08). */
SYS_INIT(r5_boot_auto, POST_KERNEL, 60);
#endif

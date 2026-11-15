/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Start the Cortex-M7 platform firmware from the A53 Supervisor (Verdin
 * iMX8M Plus, "route 3"; CONFIG_MCUI_M7_BOOT). The AM62P's counterpart is
 * r5_boot.c.
 *
 * Nothing before this image starts the M7 on this route (no U-Boot proper,
 * no Linux and its remoteproc). The second-stage loader has placed the M7's
 * image in this image's RAM as one more segment of its payload
 * (sdk/tools/m7split.py's blob at CONFIG_MCUI_M7_BLOB_ADDR); this file copies
 * it to where the M7 runs it and releases the core:
 *
 *   the blob            mapped read-only, cacheable (the loader wrote it
 *                       through its caches and flushed them before the jump),
 *                       its header first, then all of it
 *   the M7's DDR        0x8000_0000 up: each record through a window mapped
 *                       Normal non-cacheable and unmapped again, so the M7
 *                       reads what was written with no flush on either side
 *   the M7's TCMs       through device mappings, in 32-bit stores, read back
 *   the release         TF-A's SiP call 0xC2000005 (IMX_SIP_SRC, Linux's
 *                       IMX_SIP_RPROC), function 0: it clears IOMUXC_GPR22's
 *                       CM7_CPUWAIT. Read from the disassembly of the board's
 *                       own BL31 (NXP lf-6.6.52-2.2.1) for yakogl's loader,
 *                       which made the same call. TF-A touches no clock:
 *                       Linux enables the M7's core clock root before its
 *                       call, so this does too when it finds it off.
 *
 * What is checked, in which order and what each failure leaves behind is
 * m7_boot_core.c, which runs on the host (tests/m7_boot). In every case the
 * Supervisor goes on: without an M7 the link drops its frames and says
 * "no M7".
 *
 * Not here: restarting the A53 under a running M7. An M7 found alive is left
 * alone and nothing is loaded (M7_BOOT_FOREIGN); adopting its ring is the
 * link's missing half (link_ring.c).
 */
#include <zephyr/kernel.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/sys/device_mmio.h>
#include <zephyr/sys/barrier.h>
#include <zephyr/sys/printk.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <stdio.h>
#include <string.h>

#include <m7_mem.h>
#include "supervisor.h"
#include "m7_boot.h"
#include "m7_boot_core.h"
#if defined(CONFIG_MCUI_PANEL_COLD)
#include "panel_imx8mp.h"
#include "spl_stamps.h"
#endif

LOG_MODULE_REGISTER(m7_boot, CONFIG_MCUI_LOG_LEVEL);

/* TF-A's SiP service for the M7 (the board's BL31, disassembled). */
#define IMX_SIP_RPROC 0xC2000005u
#define IMX_SIP_RPROC_START 0x0u   /* clears GPR22 CPUWAIT, returns 0 */
#define IMX_SIP_RPROC_STARTED 0x1u /* returns !(GPR22 & 1) */
#define IMX_SIP_RPROC_STOP 0x2u    /* sets CPUWAIT, resets the core through the SRC */
#define IOMUXC_GPR_BASE 0x30340000u
#define IOMUXC_GPR22 0x58u
#define GPR22_CM7_CPUWAIT BIT(0)
#define CCM_BASE 0x30380000u
#define CCM_TARGET_ROOT_M7 0x8080u /* core slice 1: m7_core */
#define CCM_TARGET_ROOT_EN BIT(28)

BUILD_ASSERT((CONFIG_MCUI_M7_BLOB_ADDR & (CONFIG_MMU_PAGE_SIZE - 1)) == 0,
	     "the M7 image is staged on a page boundary");
BUILD_ASSERT(CONFIG_MCUI_M7_BLOB_ADDR >= CONFIG_SRAM_BASE_ADDRESS &&
		     (uint64_t)CONFIG_MCUI_M7_BLOB_ADDR + CONFIG_MCUI_M7_BLOB_MAX <=
			     (uint64_t)CONFIG_SRAM_BASE_ADDRESS + CONFIG_SRAM_SIZE * 1024ull,
	     "the loader places segments only inside this image's RAM");
/* The M7 puts its layer up without a frame after its own deadline
 * (MCUI_M7_FIRST_FRAME_WAIT_MS, 2 s of its uptime) and reads the LCDIF to do
 * it: by then a panel that is not running must have had the M7 stopped. */
BUILD_ASSERT(CONFIG_MCUI_M7_PANEL_WAIT_MS <= 1500,
	     "the M7 must be stopped before its own first-frame deadline");

static struct m7_boot MB;
static struct m7_boot_tl TL;
static mm_reg_t itcm, dtcm;
static uint32_t load_ms;      /* what the load and the release took */
static uint32_t started_after; /* the SiP "started" query right after the release */
static uint32_t release_rc;

/* What the main loop still has to print (m7_boot_report()). */
static atomic_t report_due;
#define REPORT_FAILED BIT(0)
#define REPORT_UP BIT(1)
#define REPORT_SHOWN BIT(2)
static bool backlight_settled;

/* ---- the timeline ----------------------------------------------------------
 *
 * The clock is the SoC's system counter, which the M7 reads at SYSCNT_RD and
 * this core as CNTPCT_EL0 (the kernel's own cycle counter is the virtual
 * count; the two are the same number here, the offset being zero, but the
 * page is defined by the physical one).
 */
static inline uint64_t cntpct(void)
{
	uint64_t v;

	__asm__ volatile("isb; mrs %0, cntpct_el0" : "=r"(v) : : "memory");
	return v;
}

static inline uint32_t cntfrq(void)
{
	uint64_t v;

	__asm__ volatile("mrs %0, cntfrq_el0" : "=r"(v));
	return (uint32_t)v;
}

void m7_boot_tl_mark(enum cluster_tl_a53 stage)
{
	m7_boot_tl_mark_at(&TL, stage, cntpct());
}

/*
 * The Supervisor's own steps (timeline.c) as stages of the page. The names
 * of the application's stages are yakogl's example's; what is stamped is the
 * same moment of the rich UI:
 *   UI_THREAD  the thread runs, about to set EGL up    APP_WINDOW
 *   EGL        EGL is up: Slint's first frame begins   APP_EGL and APP_FRAME1
 *   BUILT      the component is built, the values set  APP_BUILT
 *   RENDERED   frame 1 recorded by the CPU side        APP_RENDERED
 *   GPU_DONE   the GPU has finished it                 APP_SWAPPED
 *   SENT       handed to the link                      FRAME1_DRAWN
 *   SHOWN      the M7 reports it on the panel          FIRST_SHOWN
 * APP_FRAME1 is the one the M7 firmware acts on: once it is set, the M7 no
 * longer redraws its layer while it waits for frame 1, so that the frame
 * does not arrive in the middle of a render (its main.c). MAIN, APP and
 * VSYNC have no stage in the page.
 */
void m7_boot_tl_sup_mark(int point)
{
	const uint64_t now = cntpct();

	switch (point) {
	case SUP_TL_ENTRY:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_ENTRY, now);
		break;
	case SUP_TL_KERNEL:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_KERNEL_UP, now);
		break;
	case SUP_TL_UI_THREAD:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_WINDOW, now);
		break;
	case SUP_TL_EGL:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_EGL, now);
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_FRAME1, now);
		break;
	case SUP_TL_BUILT:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_BUILT, now);
		break;
	case SUP_TL_RENDERED:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_RENDERED, now);
		break;
	case SUP_TL_GPU_DONE:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_SWAPPED, now);
		break;
	case SUP_TL_SENT:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_FRAME1_DRAWN, now);
		break;
	case SUP_TL_SHOWN:
		m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_FIRST_SHOWN, now);
		break;
	default:
		break;
	}
}

/*
 * The second-stage loader's own stamps (yakogl boot_stage2, src/main.c,
 * BOOT_STAGE2_STAMP_PAGE): a page in the middle of the loader's RAM, dead
 * once this image runs: a magic, a count, then eight counter values. Taken
 * into the timeline, then the magic is cleared so that a later boot by
 * another route does not read this one's.
 */
#define BS2_STAMP_ADDR 0x41000000u
#define BS2_STAMP_MAGIC 0x54325342u /* 'BS2T' */

/* The SPL's stamp table, copied by tl_loader_stamps(); magic 0: none. */
static struct cluster_spl_stamps spl_stamps;

static void spl_stamps_line(const char *line)
{
	printk("%s\n", line);
}

static void tl_loader_stamps(void)
{
	uint8_t *va = NULL;
	volatile uint32_t *w;

	k_mem_map_phys_bare(&va, BS2_STAMP_ADDR, CONFIG_MMU_PAGE_SIZE,
			    K_MEM_ARM_NORMAL_NC | K_MEM_PERM_RW);
	if (va == NULL) {
		return;
	}
	w = (volatile uint32_t *)va;
	if (w[0] == BS2_STAMP_MAGIC && w[1] == M7_BOOT_TL_LOADER_STAMPS) {
		uint64_t t[M7_BOOT_TL_LOADER_STAMPS];

		for (unsigned int i = 0; i < M7_BOOT_TL_LOADER_STAMPS; i++) {
			t[i] = ((volatile uint64_t *)(w + 2))[i];
		}
		m7_boot_tl_loader(&TL, t);
		w[0] = 0u;
	}
	/* The SPL's own table, in the same page (cluster/spl_stamps.h): kept
	 * for tl_report(), its magic cleared for the same reason. */
	w = (volatile uint32_t *)(va + CLUSTER_SPL_STAMPS_OFFSET);
	if (w[0] == CLUSTER_SPL_STAMPS_MAGIC) {
		for (unsigned int i = 0; i < sizeof(spl_stamps) / sizeof(uint32_t); i++) {
			((uint32_t *)&spl_stamps)[i] = w[i];
		}
		w[0] = 0u;
	}
	k_mem_unmap_phys_bare(va, CONFIG_MMU_PAGE_SIZE);
}

static void op_mark(void *ctx, enum cluster_tl_a53 stage)
{
	ARG_UNUSED(ctx);
	m7_boot_tl_mark(stage);
}

/* ---- the hardware ---------------------------------------------------------- */

static uint64_t sip_rproc(uint64_t op)
{
	register uint64_t x0 __asm__("x0") = IMX_SIP_RPROC;
	register uint64_t x1 __asm__("x1") = op;

	__asm__ volatile("smc #0"
			 : "+r"(x0), "+r"(x1)
			 :
			 : "x2", "x3", "x4", "x5", "x6", "x7", "x8", "x9", "x10", "x11", "x12",
			   "x13", "x14", "x15", "x16", "x17", "memory");
	return x0;
}

/*
 * Does an M7 run now? TF-A's answer is one bit of a register (CPUWAIT
 * clear), which says the core was released, not that anything lives on it.
 * So a "started" is believed only with a status block whose heartbeat moves
 * while this watches; a core that is released and silent is put back in
 * reset and loaded like any other.
 */
static bool op_started(void *ctx)
{
	const volatile struct m7_status *st = (const volatile struct m7_status *)MB.lr->status;
	uint32_t beat;

	ARG_UNUSED(ctx);
	if (sip_rproc(IMX_SIP_RPROC_STARTED) == 0u) {
		return false;
	}
	beat = st->heartbeat;
	k_msleep(50);
	if (st->magic == M7_STATUS_MAGIC && st->heartbeat != beat) {
		return true;
	}
	LOG_WRN("the M7 was out of reset and silent: reset, to be loaded");
	(void)sip_rproc(IMX_SIP_RPROC_STOP);
	return false;
}

static int op_ddr_load(void *ctx, uint32_t dest, const uint8_t *src, uint32_t filesz,
		       uint32_t memsz)
{
	const uintptr_t base = ROUND_DOWN(dest, CONFIG_MMU_PAGE_SIZE);
	const size_t len = ROUND_UP((size_t)dest + memsz, CONFIG_MMU_PAGE_SIZE) - base;
	uint8_t *va = NULL;

	ARG_UNUSED(ctx);
	k_mem_map_phys_bare(&va, base, len, K_MEM_ARM_NORMAL_NC | K_MEM_PERM_RW);
	if (va == NULL) {
		return -ENOMEM;
	}
	memcpy(va + (dest - base), src, filesz);
	memset(va + (dest - base) + filesz, 0, memsz - filesz);
	barrier_dsync_fence_full();
	k_mem_unmap_phys_bare(va, len);
	return 0;
}

static mm_reg_t tcm_at(uint32_t m7_addr)
{
	if (m7_addr - M7_ITCM_BASE < M7_TCM_SIZE) {
		return itcm != 0 ? itcm + (m7_addr - M7_ITCM_BASE) : 0;
	}
	return dtcm != 0 ? dtcm + (m7_addr - M7_DTCM_BASE) : 0;
}

static int op_tcm_write(void *ctx, uint32_t m7_addr, uint32_t word)
{
	const mm_reg_t at = tcm_at(m7_addr);

	ARG_UNUSED(ctx);
	if (at == 0) {
		return -ENOMEM;
	}
	sys_write32(word, at);
	return 0;
}

static int op_tcm_read(void *ctx, uint32_t m7_addr, uint32_t *word)
{
	const mm_reg_t at = tcm_at(m7_addr);

	ARG_UNUSED(ctx);
	if (at == 0) {
		return -ENOMEM;
	}
	*word = sys_read32(at);
	return 0;
}

static int op_release(void *ctx)
{
	mm_reg_t ccm = 0;

	ARG_UNUSED(ctx);
	/* Linux enables the m7_core clock before its SMC; TF-A does not touch
	 * it. The M7's own SoC init moves it to SYS_PLL1 800 MHz. */
	device_map(&ccm, CCM_BASE, 0x10000, K_MEM_CACHE_NONE);
	if (ccm != 0) {
		const uint32_t root = sys_read32(ccm + CCM_TARGET_ROOT_M7);

		if ((root & CCM_TARGET_ROOT_EN) == 0u) {
			sys_write32(root | CCM_TARGET_ROOT_EN, ccm + CCM_TARGET_ROOT_M7);
			LOG_WRN("the M7 core clock root was off (0x%08x); enabled", root);
		}
	}
	/* every image byte in DDR and the TCMs before the core runs */
	barrier_dsync_fence_full();
	release_rc = (uint32_t)sip_rproc(IMX_SIP_RPROC_START);
	if (release_rc != 0u) {
		/* What the call does, done by hand (Linux's "-mmio" start). */
		mm_reg_t gpr = 0;

		device_map(&gpr, IOMUXC_GPR_BASE, 0x1000, K_MEM_CACHE_NONE);
		if (gpr == 0) {
			return -EIO;
		}
		sys_write32(sys_read32(gpr + IOMUXC_GPR22) & ~GPR22_CM7_CPUWAIT, gpr + IOMUXC_GPR22);
	}
	started_after = (uint32_t)sip_rproc(IMX_SIP_RPROC_STARTED);
	return started_after != 0u ? 0 : -EIO;
}

static void op_stop(void *ctx)
{
	ARG_UNUSED(ctx);
	(void)sip_rproc(IMX_SIP_RPROC_STOP);
}

#if defined(CONFIG_MCUI_PANEL_COLD)
static enum m7_boot_panel op_panel(void *ctx)
{
	ARG_UNUSED(ctx);
	switch (sup_panel_state()) {
	case SUP_PANEL_RUNNING:
		return M7_BOOT_PANEL_RUNNING;
	case SUP_PANEL_FAILED:
		return M7_BOOT_PANEL_FAILED;
	default:
		return M7_BOOT_PANEL_PENDING;
	}
}
#endif

static const struct m7_boot_ops ops = {
	.started = op_started,
	.ddr_load = op_ddr_load,
	.tcm_write = op_tcm_write,
	.tcm_read = op_tcm_read,
	.release = op_release,
	.stop = op_stop,
	.mark = op_mark,
#if defined(CONFIG_MCUI_PANEL_COLD)
	.panel = op_panel,
#endif
};

static void log_failure(void)
{
	switch (MB.reason) {
	case M7_BOOT_BAD_RECORD:
	case M7_BOOT_DDR_FAILED:
	case M7_BOOT_TCM_FAILED:
		LOG_ERR("NO M7: %s: %s (record %u)", m7_boot_state_str(MB.state),
			m7_boot_reason_str(MB.reason), MB.fail_at);
		break;
	case M7_BOOT_TCM_MISMATCH:
		LOG_ERR("NO M7: %s: %s (M7 address 0x%08x: wrote 0x%08x, read 0x%08x)",
			m7_boot_state_str(MB.state), m7_boot_reason_str(MB.reason), MB.fail_at,
			MB.fail_want, MB.fail_got);
		break;
	case M7_BOOT_RELEASE_FAILED:
		LOG_ERR("NO M7: %s: %s (SiP start returned 0x%x, started=%u)",
			m7_boot_state_str(MB.state), m7_boot_reason_str(MB.reason), release_rc,
			started_after);
		break;
	default:
		LOG_ERR("NO M7: %s: %s (staging address 0x%x)", m7_boot_state_str(MB.state),
			m7_boot_reason_str(MB.reason), CONFIG_MCUI_M7_BLOB_ADDR);
		break;
	}
}

void m7_boot_start(struct link_ring *lr)
{
	const int64_t t0 = k_uptime_get();
	uint8_t *blob = NULL;
	size_t mapped = 0;
	uint32_t total = 0;

	MB.lr = lr; /* op_started() reads the status block before the core has it */
	MB.m7_wait_ms = CONFIG_MCUI_M7_WAIT_MS;
	MB.panel_wait_ms = CONFIG_MCUI_M7_PANEL_WAIT_MS;
	/* The timeline page: the loader's stamps join the ones taken since
	 * this image's entry, and the start sets the page up with them all
	 * before it releases the M7. */
	tl_loader_stamps();
	MB.tl = &TL;
	MB.cntfrq = cntfrq();
	device_map(&itcm, M7_ITCM_A53, M7_TCM_SIZE, K_MEM_CACHE_NONE);
	device_map(&dtcm, M7_DTCM_A53, M7_TCM_SIZE, K_MEM_CACHE_NONE);

	/* The header's page says how much there is; then all of it. */
	k_mem_map_phys_bare(&blob, CONFIG_MCUI_M7_BLOB_ADDR, CONFIG_MMU_PAGE_SIZE, K_MEM_CACHE_WB);
	if (blob != NULL) {
		const bool ok = m7_blob_header_check(blob, CONFIG_MMU_PAGE_SIZE, &total) == M7_BOOT_OK &&
				total <= CONFIG_MCUI_M7_BLOB_MAX;

		mapped = CONFIG_MMU_PAGE_SIZE;
		if (ok && total > CONFIG_MMU_PAGE_SIZE) {
			k_mem_unmap_phys_bare(blob, mapped);
			blob = NULL;
			mapped = ROUND_UP(total, CONFIG_MMU_PAGE_SIZE);
			k_mem_map_phys_bare(&blob, CONFIG_MCUI_M7_BLOB_ADDR, mapped, K_MEM_CACHE_WB);
		}
	}
	(void)m7_boot_core_start(&MB, lr, &ops, NULL, blob, blob != NULL ? mapped : 0,
				 k_uptime_get_32());
	if (blob != NULL) {
		k_mem_unmap_phys_bare(blob, mapped);
	}
	load_ms = (uint32_t)(k_uptime_get() - t0);

	if (MB.state == M7_BOOT_HELD) {
		log_failure();
	} else if (MB.state == M7_BOOT_FOREIGN) {
		LOG_WRN("an M7 was running before this image: left alone, nothing loaded");
	}
}

uint32_t m7_boot_poll_locked(uint32_t now_ms)
{
	if (MB.state == M7_BOOT_OFF) {
		return 0u;
	}
	return m7_boot_core_poll(&MB, now_ms);
}

void m7_boot_poll_unlocked(uint32_t ev)
{
	if ((ev & M7_BOOT_EV_STATE) != 0u) {
		atomic_or(&report_due, MB.state == M7_BOOT_UP ? REPORT_UP : REPORT_FAILED);
	}
	if ((ev & M7_BOOT_EV_FIRST_SHOWN) != 0u) {
		atomic_or(&report_due, REPORT_SHOWN);
	}
#if defined(CONFIG_MCUI_PANEL_COLD)
	/*
	 * The backlight. With a frame of ours on the panel the M7 has lit it
	 * (after that flip latched), and all that is left is the display
	 * driver's timer, which would light the panel by itself five seconds
	 * after the bring-up; cancelled, the A53 never touches PWM3 again.
	 * Without an M7 that will ever light it (not started, or stopped
	 * again because it did not come up) the panel is lit here, on the
	 * black buffer the bring-up left the LCDIF on: lit and black says the
	 * A53 runs and the M7 does not. Not when the panel itself failed
	 * (nothing to light), and not under an M7 that runs another map or
	 * ran before this image: the panel is that M7's.
	 */
	if (!backlight_settled && sup_panel_state() == SUP_PANEL_RUNNING &&
	    (MB.first_shown || MB.state == M7_BOOT_HELD ||
	     (MB.state == M7_BOOT_STOPPED && MB.reason == M7_BOOT_ABSENT))) {
		backlight_settled = true;
		sup_panel_backlight_settled();
	}
#endif
}

bool m7_boot_send_frame_locked(const struct cluster_frame *f)
{
	return m7_boot_core_send_frame(&MB, f);
}

uint32_t m7_boot_seq_shown_locked(void)
{
	return m7_boot_core_seq_shown(&MB);
}

uint32_t m7_boot_panel_drops(void)
{
	return MB.panel_drops;
}

/* A stamp of the page in microseconds of the system counter; 0: not reached. */
static uint32_t tl_us(uint64_t ticks)
{
	const uint32_t hz = cntfrq();

	return hz != 0u ? (uint32_t)(ticks * 1000000u / hz) : 0u;
}

/*
 * The page, once the first frame is on the panel: what the Supervisor's own
 * "[YKTL] a53" lines do not have. The loader's stages before this image, the
 * stages only this route has, and the M7's own stamps, which nobody else can
 * print (the M7 has no console on this carrier). All on one clock, the
 * system counter SPL starts, so "m7 backlight" is the time from SPL's start
 * of the counter to the first lit picture.
 */
static void tl_report(void)
{
	const volatile struct cluster_boot_timeline *p = TL.page;

	(void)spl_stamps_print(&spl_stamps, cntfrq(), spl_stamps_line);
	if (p == NULL || p->magic != CLUSTER_BOOT_TIMELINE_MAGIC) {
		return;
	}
	printk("[YKTL] loader us: entry %u main %u payload %u unpacked %u jump %u; stored-ok %u "
	       "decoded %u zeroed %u\n",
	       tl_us(p->a53[CLUSTER_TL_A53_LOADER_ENTRY]), tl_us(p->a53[CLUSTER_TL_A53_LOADER_MAIN]),
	       tl_us(p->a53[CLUSTER_TL_A53_LOADER_READ]), tl_us(p->a53[CLUSTER_TL_A53_LOADER_UNPACKED]),
	       tl_us(p->a53[CLUSTER_TL_A53_LOADER_JUMP]), tl_us(p->a53[CLUSTER_TL_A53_LOADER_STORED_OK]),
	       tl_us(p->a53[CLUSTER_TL_A53_LOADER_DECODED]), tl_us(p->a53[CLUSTER_TL_A53_LOADER_ZEROED]));
	printk("[YKTL] a53 route 3 us: panel start %u on %u; m7 loaded %u released %u status %u\n",
	       tl_us(p->a53[CLUSTER_TL_A53_PANEL_START]), tl_us(p->a53[CLUSTER_TL_A53_PANEL_ON]),
	       tl_us(p->a53[CLUSTER_TL_A53_WINDOW]), tl_us(p->a53[CLUSTER_TL_A53_M7_RELEASED]),
	       tl_us(p->a53[CLUSTER_TL_A53_M7_UP]));
	printk("[YKTL] m7 us: main %u layer %u loop %u prerendered %u frame %u rendered %u composed %u "
	       "latched %u backlight %u\n",
	       tl_us(p->m7[CLUSTER_TL_M7_MAIN]), tl_us(p->m7[CLUSTER_TL_M7_LAYER_READY]),
	       tl_us(p->m7[CLUSTER_TL_M7_LOOP]), tl_us(p->m7[CLUSTER_TL_M7_PRERENDERED]),
	       tl_us(p->m7[CLUSTER_TL_M7_FIRST_FRAME]), tl_us(p->m7[CLUSTER_TL_M7_FRAME1_RENDERED]),
	       tl_us(p->m7[CLUSTER_TL_M7_FIRST_COMPOSE]), tl_us(p->m7[CLUSTER_TL_M7_FIRST_LATCH]),
	       tl_us(p->m7[CLUSTER_TL_M7_BACKLIGHT]));
}

void m7_boot_report(void)
{
	const uint32_t due = (uint32_t)atomic_clear(&report_due);
	const volatile struct m7_status *st;

	if (due == 0u || MB.lr == NULL) {
		return;
	}
	st = (const volatile struct m7_status *)MB.lr->status;
	if ((due & REPORT_FAILED) != 0u) {
		if (MB.state == M7_BOOT_STOPPED) {
			LOG_ERR("NO M7: %s: %s (%u ms after the release; status block %s, panel %s)",
				m7_boot_state_str(MB.state), m7_boot_reason_str(MB.reason),
				MB.reason == M7_BOOT_ABSENT ? MB.m7_wait_ms : MB.panel_wait_ms,
				MB.status_seen ? "seen" : "never seen",
				MB.panel_running ? "running" : "not running");
		} else {
			LOG_ERR("M7: %s; this image publishes nothing to it", m7_boot_state_str(MB.state));
		}
	}
	if ((due & REPORT_UP) != 0u) {
		printk("[YKM7] image %u bytes, %u records, build 0x%08x: loaded and released in %u ms "
		       "(SiP rc %u, started %u)\n",
		       MB.blob_bytes, MB.blob_records, MB.blob_build_id, load_ms, release_rc,
		       started_after);
		printk("[YKM7] status block +%u ms, up +%u ms after the release: build 0x%08x, "
		       "status v%u, boot_mark 0x%x\n",
		       MB.status_ms, MB.up_ms, st->build_id, st->version, st->boot_mark);
		if (st->build_id != MB.blob_build_id && MB.blob_build_id != 0u) {
			LOG_ERR("the M7 reports build 0x%08x, the image loaded is 0x%08x", st->build_id,
				MB.blob_build_id);
		}
	}
	if ((due & REPORT_SHOWN) != 0u) {
#if defined(CONFIG_MCUI_PANEL_COLD)
		uint32_t panel_ms = 0;
		const int panel_rc = sup_panel_result(&panel_ms);

		printk("[YKM7] panel: cold bring-up %d in %u ms; frames before it: %s, %u dropped\n",
		       panel_rc, panel_ms,
		       MB.panel_kept ? "the newest kept and published as it came up" : "none kept",
		       MB.panel_drops);
#endif
		printk("[YKM7] first frame on the panel +%u ms after the release: lcdif_flags 0x%x, "
		       "ring_verdict %u\n",
		       MB.first_shown_ms, st->lcdif_flags, st->ring_verdict);
		tl_report();
	}
}

void m7_boot_describe(char *buf, size_t len)
{
	snprintf(buf, len,
		 "m7 start: %s%s%s; image %u bytes build 0x%08x; status +%u ms, up +%u ms, first frame "
		 "+%u ms; panel %s, a frame %s for it, frames before it dropped=%u",
		 m7_boot_state_str(MB.state), MB.reason != M7_BOOT_OK ? ": " : "",
		 MB.reason != M7_BOOT_OK ? m7_boot_reason_str(MB.reason) : "", MB.blob_bytes,
		 MB.blob_build_id, MB.status_ms, MB.up_ms, MB.first_shown_ms,
		 MB.panel_running ? "running" : "not running",
		 MB.panel_held ? "kept" : MB.panel_kept ? "was kept and published" : "never kept",
		 MB.panel_drops);
}

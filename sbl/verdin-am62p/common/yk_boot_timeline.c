/* SPDX-License-Identifier: Apache-2.0
 *
 * Writing and printing the boot timeline record (yk_boot_timeline.h).
 */
#include <string.h>
#include <kernel/dpl/DebugP.h>
#include <kernel/dpl/CycleCounterP.h>
#include <kernel/dpl/CacheP.h>
#include <drivers/hw_include/hw_types.h>
#include <drivers/hw_include/cslr_soc.h>
#include <drivers/gtc/v0/cslr_gtc.h>
#include <drivers/soc.h>
#include "yk_boot_timeline.h"
#include "yk_boot_timeline_api.h"

#if defined(YK_TL_NONE)
/* An image whose own code or data covers 0x43C00180 (the UART SBL of board
 * step B2 links its .text from 0x43C00100): no record. */
void yk_tl_stage1_start(void) {}
void yk_tl_stage1_mark(const char tag[4]) { (void)tag; }
void yk_tl_stage1_handoff(void) {}
int32_t yk_tl_valid(void) { return 0; }
void yk_tl_mark(const char tag[4]) { (void)tag; }
uint32_t yk_tl_now(void) { return 0u; }
void yk_tl_print(void) {}
#else

static uint64_t gtc_now(void)
{
	uint32_t hi, lo, hi2;

	do {
		hi = HW_RD_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTCV_HI);
		lo = HW_RD_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTCV_LO);
		hi2 = HW_RD_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTCV_HI);
	} while (hi != hi2);
	return ((uint64_t)hi << 32) | lo;
}

static void add(const char tag[4], uint32_t us)
{
	volatile YkBootTimeline *t = YK_TL;
	uint32_t n = t->n;

	if ((t->magic == YK_TL_MAGIC) && (n < YK_TL_POINTS)) {
		t->p[n].tag[0] = tag[0];
		t->p[n].tag[1] = tag[1];
		t->p[n].tag[2] = tag[2];
		t->p[n].tag[3] = tag[3];
		t->p[n].us = us;
		t->n = n + 1u;
	}
}

static uint32_t pmu_us(void)
{
	uint32_t mhz = (uint32_t)(SOC_getSelfCpuClk() / 1000000u);

	return (mhz != 0u) ? (CycleCounterP_getCount32() / mhz) : 0u;
}

void yk_tl_stage1_start(void)
{
	volatile YkBootTimeline *t = YK_TL;
	uint32_t i;

	/* called right after Bootloader_profileReset() (which resets the PMU) */
	t->magic = YK_TL_MAGIC;
	t->n = 0u;
	t->gtc_hz = 0u;
	t->ref_us = 0u;
	t->ref_gtc = 0u;
	for (i = 0u; i < YK_TL_POINTS; i++) {
		t->p[i].us = 0u;
	}
	add("s1in", 0u);
}

void yk_tl_stage1_mark(const char tag[4])
{
	add(tag, pmu_us());
}

void yk_tl_stage1_handoff(void)
{
	volatile YkBootTimeline *t = YK_TL;

	add("s1go", pmu_us());
	t->ref_us = pmu_us();
	t->ref_gtc = gtc_now();
	t->gtc_hz = HW_RD_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTFID0);
	CacheP_wbInv((void *)YK_TL_ADDR, sizeof(YkBootTimeline), CacheP_TYPE_ALL);
}

int32_t yk_tl_valid(void)
{
	volatile YkBootTimeline *t = YK_TL;

	CacheP_inv((void *)YK_TL_ADDR, sizeof(YkBootTimeline), CacheP_TYPE_ALL);
	return ((t->magic == YK_TL_MAGIC) && (t->ref_gtc != 0u) && (t->gtc_hz >= 1000000u)) ? 1 : 0;
}

uint32_t yk_tl_now(void)
{
	volatile YkBootTimeline *t = YK_TL;

	if (yk_tl_valid() == 0) {
		return 0u;
	}
	return t->ref_us + (uint32_t)((gtc_now() - t->ref_gtc) / (t->gtc_hz / 1000000u));
}

void yk_tl_mark(const char tag[4])
{
	if (yk_tl_valid() != 0) {
		add(tag, yk_tl_now());
		CacheP_wbInv((void *)YK_TL_ADDR, sizeof(YkBootTimeline), CacheP_TYPE_ALL);
	}
}

void yk_tl_print(void)
{
	volatile YkBootTimeline *t = YK_TL;
	uint32_t i, prev = 0u;

	if (t->magic != YK_TL_MAGIC) {
		DebugP_log("[YKTL] no timeline record at 0x%08x\r\n", YK_TL_ADDR);
		return;
	}
	DebugP_log("[YKTL] GTC %u Hz; us since stage1 entry (delta):\r\n", t->gtc_hz);
	for (i = 0u; (i < t->n) && (i < YK_TL_POINTS); i++) {
		DebugP_log("[YKTL] %c%c%c%c %8u (%7u)\r\n", t->p[i].tag[0], t->p[i].tag[1], t->p[i].tag[2],
			t->p[i].tag[3], t->p[i].us, t->p[i].us - prev);
		prev = t->p[i].us;
	}
}
#endif

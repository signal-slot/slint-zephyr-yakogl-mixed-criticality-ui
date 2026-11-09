/* SPDX-License-Identifier: Apache-2.0
 *
 * Stage1 "DDR probe" (board step B1): after DDR, board and driver init,
 * test the 2 GiB at 0x80000000..0xFFFFFFFF from the WKUP R5F and report.
 * Nothing is loaded and nothing is written to the eMMC. The tests:
 *   1. data bus: walking ones and zeros on one word (0x80000000);
 *   2. address bus: a distinct word at base + 2^k for k = 2..30, then
 *      every one of them read back (an address line stuck or shorted shows
 *      as one location overwriting another; 2^30 is the top line of 2 GiB);
 *   3. the plan's spot checks: 0x80000000, 0xC0000000, 0xFFFFFFF0;
 *   4. coverage: one word every 4 KiB over all 2 GiB, address as data,
 *      then its complement (524288 words each way).
 * Each pass writes, cleans and invalidates the R5F data cache
 * (CacheP_wbInvAll), then reads, so reads come from the DDR.
 */
#include <stdint.h>
#include <kernel/dpl/DebugP.h>
#include <kernel/dpl/CacheP.h>
#include <kernel/dpl/CycleCounterP.h>
#include <drivers/soc.h>
#include "ddr_probe.h"

#define DDR_BASE  (0x80000000u)
#define DDR_SIZE  (0x80000000u) /* 2 GiB: sdramIdx 15, Toradex dtsi "8 Gb per channel" x 2 */
#define W(a)      (*(volatile uint32_t *)(uintptr_t)(a))

static uint32_t gErrors;

static void fail(const char *what, uint32_t addr, uint32_t want, uint32_t got)
{
	if (gErrors < 16u) {
		DebugP_log("[DDR] FAIL %s at 0x%08x: wrote 0x%08x read 0x%08x\r\n", what, addr, want, got);
	}
	gErrors++;
}

static void flush(void)
{
	CacheP_wbInvAll(CacheP_TYPE_ALL);
}

static uint32_t ms_since(uint32_t c0)
{
	uint32_t mhz = (uint32_t)(SOC_getSelfCpuClk() / 1000000u);

	return (CycleCounterP_getCount32() - c0) / (mhz * 1000u);
}

uint32_t ddr_probe_run(void)
{
	uint32_t a, k, v, c0;
	uint32_t e0;

	gErrors = 0u;
	DebugP_log("[DDR] probe 0x%08x..0x%08x (%u MiB)\r\n", DDR_BASE, DDR_BASE + (DDR_SIZE - 1u), DDR_SIZE >> 20);

	/* 1. data bus */
	e0 = gErrors;
	for (k = 0u; k < 32u; k++) {
		W(DDR_BASE) = 1u << k;
		flush();
		v = W(DDR_BASE);
		if (v != (1u << k)) {
			fail("walking 1", DDR_BASE, 1u << k, v);
		}
		W(DDR_BASE) = ~(1u << k);
		flush();
		v = W(DDR_BASE);
		if (v != ~(1u << k)) {
			fail("walking 0", DDR_BASE, ~(1u << k), v);
		}
	}
	DebugP_log("[DDR] data bus: %s\r\n", (gErrors == e0) ? "ok" : "FAILED");

	/* 2. address bus */
	e0 = gErrors;
	W(DDR_BASE) = 0xAAAA5555u;
	for (k = 2u; k <= 30u; k++) {
		W(DDR_BASE + (1u << k)) = 0x5A000000u | k;
	}
	flush();
	v = W(DDR_BASE);
	if (v != 0xAAAA5555u) {
		fail("address line (base overwritten)", DDR_BASE, 0xAAAA5555u, v);
	}
	for (k = 2u; k <= 30u; k++) {
		v = W(DDR_BASE + (1u << k));
		if (v != (0x5A000000u | k)) {
			fail("address line", DDR_BASE + (1u << k), 0x5A000000u | k, v);
		}
	}
	DebugP_log("[DDR] address lines 2..30: %s\r\n", (gErrors == e0) ? "ok" : "FAILED");

	/* 3. spot checks */
	e0 = gErrors;
	W(0x80000000u) = 0x12345678u;
	W(0xC0000000u) = 0x9ABCDEF0u;
	W(0xFFFFFFF0u) = 0x0F1E2D3Cu;
	flush();
	if ((v = W(0x80000000u)) != 0x12345678u) { fail("spot", 0x80000000u, 0x12345678u, v); }
	if ((v = W(0xC0000000u)) != 0x9ABCDEF0u) { fail("spot", 0xC0000000u, 0x9ABCDEF0u, v); }
	if ((v = W(0xFFFFFFF0u)) != 0x0F1E2D3Cu) { fail("spot", 0xFFFFFFF0u, 0x0F1E2D3Cu, v); }
	DebugP_log("[DDR] 0x80000000 0xC0000000 0xFFFFFFF0: %s\r\n", (gErrors == e0) ? "ok" : "FAILED");

	/* 4. one word per 4 KiB page, all 2 GiB, two polarities */
	e0 = gErrors;
	c0 = CycleCounterP_getCount32();
	for (k = 0u; k < 2u; k++) {
		for (a = DDR_BASE; a != 0u; a += 0x1000u) { /* 0x80000000 .. 0xFFFFF000, wraps to 0 */
			W(a + 0x7F8u) = (k == 0u) ? a : ~a;
		}
		flush();
		for (a = DDR_BASE; a != 0u; a += 0x1000u) {
			v = W(a + 0x7F8u);
			if (v != ((k == 0u) ? a : ~a)) {
				fail("page word", a + 0x7F8u, (k == 0u) ? a : ~a, v);
			}
		}
	}
	DebugP_log("[DDR] 524288 pages x 2: %s (%u ms)\r\n", (gErrors == e0) ? "ok" : "FAILED", ms_since(c0));

	DebugP_log("[DDR] %s, %u error(s)\r\n", (gErrors == 0u) ? "PASS" : "FAIL", gErrors);
	return gErrors;
}

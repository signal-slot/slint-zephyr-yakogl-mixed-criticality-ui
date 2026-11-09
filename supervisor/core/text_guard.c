/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Lab diagnostic: detect writes to the Supervisor's code and read-only data.
 *
 * Nothing on the A53 can write these regions (the MMU maps them read-only),
 * so a change means a bus master wrote there: the GPU, the R5F, a DMA. The
 * guard takes a CRC of every 4 KiB page at boot and re-checks them from a
 * low-priority thread; the first mismatch is logged with the page address
 * and its first words, which the ELF (objdump) tells apart from the original.
 */
#include "supervisor.h"
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/linker/linker-defs.h>
#include <zephyr/sys/crc.h>
#include <string.h>
#include <zephyr/logging/log.h>

LOG_MODULE_REGISTER(text_guard, CONFIG_MCUI_LOG_LEVEL);

#define PAGE 4096u
#define MAX_PAGES (CONFIG_MCUI_TEXT_GUARD_MAX_KB / 4)

struct region {
	const char *name;
	const uint8_t *start;
	size_t pages;
	uint32_t crc[MAX_PAGES];
	/* A copy of the region: on a change the extent and the new content of
	 * the difference are reported, which names the writer (a frame-sized
	 * pixel write looks different from a stray store). */
	uint8_t *copy;
};

static uint8_t region_copies[2][MAX_PAGES * PAGE] __aligned(64);

static struct region regions[2];
static uint32_t checks, misses;

static void region_init(struct region *r, const char *name, const uint8_t *start,
			const uint8_t *end)
{
	size_t pages = ((size_t)(end - start) + PAGE - 1) / PAGE;

	r->name = name;
	r->start = start;
	r->pages = MIN(pages, MAX_PAGES);
	r->copy = region_copies[r == &regions[0] ? 0 : 1];
	memcpy(r->copy, start, r->pages * PAGE);
	for (size_t i = 0; i < r->pages; i++) {
		r->crc[i] = crc32_ieee(start + i * PAGE, PAGE);
	}
	LOG_INF("%s: %zu pages at %p%s", name, r->pages, start,
		pages > MAX_PAGES ? " (truncated, raise MCUI_TEXT_GUARD_MAX_KB)" : "");
}

static void region_check(struct region *r)
{
	for (size_t i = 0; i < r->pages; i++) {
		const uint8_t *page = r->start + i * PAGE;
		uint32_t crc = crc32_ieee(page, PAGE);

		if (crc == r->crc[i]) {
			continue;
		}
		const uint32_t *w = (const uint32_t *)page;
		const uint32_t *o = (const uint32_t *)(r->copy + i * PAGE);
		int first = -1, last = -1, ndiff = 0;

		for (int k = 0; k < (int)(PAGE / 4); k++) {
			if (w[k] != o[k]) {
				ndiff++;
				last = k;
				if (first < 0) {
					first = k;
				}
			}
		}
		misses++;
		LOG_ERR("%s page %p changed (crc %08x -> %08x) after %u checks: %d words differ, "
			"offset 0x%x..0x%x", r->name, page, r->crc[i], crc, checks, ndiff,
			first < 0 ? 0 : first * 4, last < 0 ? 0 : last * 4 + 3);
		if (first >= 0) {
			int k = MIN(first, (int)(PAGE / 4) - 8);

			LOG_ERR("  new: %08x %08x %08x %08x %08x %08x %08x %08x", w[k], w[k + 1],
				w[k + 2], w[k + 3], w[k + 4], w[k + 5], w[k + 6], w[k + 7]);
			LOG_ERR("  old: %08x %08x %08x %08x %08x %08x %08x %08x", o[k], o[k + 1],
				o[k + 2], o[k + 3], o[k + 4], o[k + 5], o[k + 6], o[k + 7]);
		}
		memcpy(r->copy + i * PAGE, page, PAGE);
		r->crc[i] = crc; /* report each change once */
	}
}

static void guard_thread(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	region_init(&regions[0], "text", __text_region_start, __text_region_end);
	region_init(&regions[1], "rodata", __rodata_region_start, __rodata_region_end);
	for (;;) {
		k_msleep(CONFIG_MCUI_TEXT_GUARD_PERIOD_MS);
		checks++;
		region_check(&regions[0]);
		region_check(&regions[1]);
	}
}

K_THREAD_DEFINE(text_guard, 2048, guard_thread, NULL, NULL, NULL, K_LOWEST_APPLICATION_THREAD_PRIO,
		0, 0);

void text_guard_status(uint32_t *out_checks, uint32_t *out_misses)
{
	*out_checks = checks;
	*out_misses = misses;
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The SPL's stamp table (cluster/spl_stamps.h) as console lines. No Zephyr
 * here: the Supervisor's m7_boot.c copies the table out of DDR and calls
 * this with printk, tests/spl_stamps calls it on the host.
 *
 *   [YKTL] spl: 46 of 46 stamps, counter 8000000 Hz; ROM left: CNTFRQ 8000000 CCGR 0x3 CNTCR 0x103
 *          CNTCV 123 us, at entry 130 us; boot dev 0x20201 stage 0x6 page 512, FIT after 188 KiB; flags 0x0
 *   [YKTL] spl us: f=140 timer:103=145 early=2100 console=2460 pmic<=2470 pmic>=4800 ddr<:2=4810 fw<:0/0=4900
 *   [YKTL] spl us: ...
 *
 * As many tokens as fit a line of 127 characters. One token per stamp, in the order taken: name, ":" and the argument where
 * the stage has one, "=" and the microseconds of the system counter. "<" and
 * ">" mark the beginning and the end of a stage.
 */
#ifndef SUPERVISOR_SPL_STAMPS_H_
#define SUPERVISOR_SPL_STAMPS_H_

#include <stdint.h>
#include <stdio.h>
#include <string.h>

#include <cluster/spl_stamps.h>

#define SPL_STAMPS_LINE 128u /* a line, with its terminator */
#define SPL_STAMPS_TOKEN 48u /* the longest token is 37 characters */

static inline uint32_t spl_stamps_us(uint64_t ticks, uint32_t hz)
{
	return hz != 0u ? (uint32_t)(ticks * 1000000u / hz) : 0u;
}

/* Is this a table this code can read? */
static inline int spl_stamps_valid(const struct cluster_spl_stamps *s)
{
	return s->magic == CLUSTER_SPL_STAMPS_MAGIC && s->version == CLUSTER_SPL_STAMPS_VERSION &&
	       s->slots == CLUSTER_SPL_STAMPS_SLOTS;
}

static inline int spl_stamps_token(char *buf, size_t len, const struct cluster_spl_rec *r, uint32_t hz)
{
	static const char *const name[CLUSTER_SPL_STAGES] = {
		[CLUSTER_SPL_BOARD_INIT_F] = "f",
		[CLUSTER_SPL_TIMER_INIT] = "timer",
		[CLUSTER_SPL_EARLY_INIT_DONE] = "early",
		[CLUSTER_SPL_CONSOLE_DONE] = "console",
		[CLUSTER_SPL_PMIC_BEGIN] = "pmic<",
		[CLUSTER_SPL_PMIC_END] = "pmic>",
		[CLUSTER_SPL_DDR_BEGIN] = "ddr<",
		[CLUSTER_SPL_DDR_FW_BEGIN] = "fw<",
		[CLUSTER_SPL_DDR_FW_END] = "fw>",
		[CLUSTER_SPL_DDR_TRAIN_BEGIN] = "train<",
		[CLUSTER_SPL_DDR_TRAIN_END] = "train>",
		[CLUSTER_SPL_DDR_END] = "ddr>",
		[CLUSTER_SPL_DDR_DONE] = "ranks",
		[CLUSTER_SPL_BOARD_INIT_R] = "r",
		[CLUSTER_SPL_CAAM_BEGIN] = "caam<",
		[CLUSTER_SPL_CAAM_END] = "caam>",
		[CLUSTER_SPL_BOARD_INIT_DONE] = "board",
		[CLUSTER_SPL_LOAD_BEGIN] = "load<",
		[CLUSTER_SPL_FIT_FOUND] = "fit@",
		[CLUSTER_SPL_FIT_HEADER] = "fithdr",
		[CLUSTER_SPL_IMG_BEGIN] = "img<",
		[CLUSTER_SPL_ROM_DL_BEGIN] = "rom<",
		[CLUSTER_SPL_ROM_DL_END] = "rom>",
		[CLUSTER_SPL_IMG_END] = "img>",
		[CLUSTER_SPL_DIRECT] = "direct",
		[CLUSTER_SPL_JUMP] = "jump",
	};
	const uint32_t us = spl_stamps_us(r->t, hz);
	const char *n = r->id < CLUSTER_SPL_STAGES ? name[r->id] : NULL;

	if (n == NULL) {
		return snprintf(buf, len, " ?%u:%x=%u", r->id, r->arg, us);
	}
	switch (r->id) {
	case CLUSTER_SPL_DDR_FW_BEGIN:
	case CLUSTER_SPL_DDR_TRAIN_BEGIN:
	case CLUSTER_SPL_DDR_TRAIN_END:
		/* setpoint / firmware type, Mbps, or 1 for a failed pass */
		return snprintf(buf, len, " %s:%u/%u=%u", n, r->arg & 0xffu, r->arg >> 8, us);
	case CLUSTER_SPL_DDR_BEGIN:
	case CLUSTER_SPL_DDR_END:
	case CLUSTER_SPL_DDR_DONE:
	case CLUSTER_SPL_CAAM_END:
	case CLUSTER_SPL_DIRECT:
	case CLUSTER_SPL_FIT_HEADER:
	case CLUSTER_SPL_ROM_DL_BEGIN:
	case CLUSTER_SPL_IMG_END:
		return snprintf(buf, len, " %s:%u=%u", n, r->arg, us);
	case CLUSTER_SPL_TIMER_INIT:
	case CLUSTER_SPL_LOAD_BEGIN:
	case CLUSTER_SPL_FIT_FOUND:
	case CLUSTER_SPL_IMG_BEGIN:
	case CLUSTER_SPL_JUMP:
		return snprintf(buf, len, " %s:%x=%u", n, r->arg, us);
	default:
		return snprintf(buf, len, " %s=%u", n, us);
	}
}

/*
 * Print the table: `emit` gets one line at a time, without the newline.
 * `hz` is the counter's frequency as the reader knows it (CNTFRQ_EL0 after
 * the SPL set it); the header's own cntfrq is what the ROM left and may be 0.
 * Returns the number of lines, 0 for a table that is not valid.
 */
static inline unsigned int spl_stamps_print(const struct cluster_spl_stamps *s, uint32_t hz,
					    void (*emit)(const char *line))
{
	char line[SPL_STAMPS_LINE];
	const uint32_t n = s->count < s->slots ? s->count : s->slots;
	unsigned int lines = 0;
	size_t at = 0;

	if (!spl_stamps_valid(s)) {
		return 0;
	}
	snprintf(line, sizeof(line),
		 "[YKTL] spl: %u of %u stamps, counter %u Hz; ROM left: CNTFRQ %u CCGR 0x%x CNTCR 0x%x",
		 n, s->count, hz, s->cntfrq, s->ccgr_sctr, s->cntcr);
	emit(line);
	snprintf(line, sizeof(line),
		 "[YKTL] spl: CNTCV %u us, at entry %u us; boot dev 0x%x stage 0x%x page %u, FIT after "
		 "%u KiB; flags 0x%x",
		 spl_stamps_us(s->cntcv, hz), spl_stamps_us(s->entry_cntpct, hz), s->boot_dev,
		 s->boot_stage, s->pagesize, s->searched, s->flags);
	emit(line);
	lines = 2;
	for (uint32_t i = 0; i < n; i++) {
		char tok[SPL_STAMPS_TOKEN];
		int w = spl_stamps_token(tok, sizeof(tok), &s->rec[i], hz);

		w = w < 0 ? 0 : (w >= (int)sizeof(tok) ? (int)sizeof(tok) - 1 : w);
		if (at != 0u && at + (size_t)w >= sizeof(line)) {
			emit(line);
			lines++;
			at = 0;
		}
		if (at == 0u) {
			at = (size_t)snprintf(line, sizeof(line), "[YKTL] spl us:");
		}
		memcpy(line + at, tok, (size_t)w + 1u);
		at += (size_t)w;
	}
	if (at != 0u) {
		emit(line);
		lines++;
	}
	return lines;
}

#endif /* SUPERVISOR_SPL_STAMPS_H_ */

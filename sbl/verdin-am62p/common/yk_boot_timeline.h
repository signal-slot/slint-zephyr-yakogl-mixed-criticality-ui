/* SPDX-License-Identifier: Apache-2.0
 *
 * The boot timeline the SBL stages hand on: one 128-byte record in the WKUP
 * R5F's view of HSM RAM, 0x43C00180..0x43C001FF. Stage1's linker.cmd reserves
 * 0x43C00100..0x43C001FF (SBL_BOOT_MAGIC_NUM) and only its first word is used
 * (the "BSBL" magic, bootloader_soc.c Bootloader_socWriteSBLBootMagicNum);
 * stage2 runs from DDR and TCM and leaves HSM RAM alone. Neither stage prints
 * on the critical path: stage2 prints the whole record after the MCU R5F
 * has been released (yk_tl_print), or not at all in a quiet build.
 *
 * Times are microseconds since stage1's first instruction:
 *   stage1: the R5F PMU cycle counter (reset in Bootloader_profileReset) at
 *           the WKUP R5F clock;
 *   stage2: the GTC, related to stage1's time by the pair (ref_us, ref_gtc)
 *           stage1 stores just before it jumps.
 * Later stages (the MCU R5F, the A53) can stamp the GTC the same way.
 */
#ifndef YK_BOOT_TIMELINE_H_
#define YK_BOOT_TIMELINE_H_

#include <stdint.h>

#define YK_TL_ADDR    (0x43C00180u)
#define YK_TL_MAGIC   (0x31544B59u) /* "YKT1" */
#define YK_TL_POINTS  (13u)

typedef struct {
	char     tag[4];  /* not NUL-terminated */
	uint32_t us;
} YkTlPoint;

typedef struct {
	uint32_t  magic;
	uint32_t  n;
	uint32_t  gtc_hz;  /* GTC CNTFID0 when ref_gtc was taken */
	uint32_t  ref_us;  /* stage1 time at ref_gtc */
	uint64_t  ref_gtc; /* GTC count at ref_us; 0 = not yet */
	YkTlPoint p[YK_TL_POINTS];
} YkBootTimeline;

_Static_assert(sizeof(YkBootTimeline) == 128, "the record must fit 0x43C00180..0x43C001FF");

#define YK_TL ((volatile YkBootTimeline *)YK_TL_ADDR)

#endif

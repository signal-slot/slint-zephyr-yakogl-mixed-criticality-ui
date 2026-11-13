/* SPDX-License-Identifier: Apache-2.0
 *
 * The SBL stages' calls on the boot timeline record (yk_boot_timeline.h).
 * Tags are four characters, not NUL-terminated:
 *   stage1: s1in sinit board drv mmc i2c pbist s1ld s1go
 *   stage2: s2in mcu  lnx  ...
 */
#ifndef YK_BOOT_TIMELINE_API_H_
#define YK_BOOT_TIMELINE_API_H_

#include <stdint.h>

/* stage1 (PMU based) */
void yk_tl_stage1_start(void);
void yk_tl_stage1_mark(const char tag[4]);
void yk_tl_stage1_handoff(void);   /* last thing before the jump to stage2 */

/* stage2 and later (GTC based; ignored without a stage1 record) */
int32_t yk_tl_valid(void);
void yk_tl_mark(const char tag[4]);
uint32_t yk_tl_now(void);          /* microseconds since stage1 entry; 0 without a record */
void yk_tl_print(void);

#endif

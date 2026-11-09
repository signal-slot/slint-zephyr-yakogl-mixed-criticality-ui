/* SPDX-License-Identifier: Apache-2.0
 *
 * AM62Px MCU R5F springboard (runs from ATCM at 0x0).
 *
 * The R5F comes out of reset with DDR execute-never in the default memory
 * map, so the MPU must be programmed before jumping to the Zephyr image in
 * DDR.  Zephyr's own z_arm_mpu_init() cannot re-program it later: it first
 * disables the MPU, which makes DDR non-executable again while running from
 * DDR.  Therefore the complete static map is set up here and Zephyr is built
 * with CONFIG_ARM_MPU_SKIP_ARCH_INIT (it keeps this map; the C table in
 * arm_mpu_regions_r5.c documents the same regions).
 *
 *  0 Device       0x00000000 2G    strongly-ordered, shareable, XN
 *  1 DDR_A        0x9ba00000 2M    normal WB-WA (Zephyr image start)
 *  2 DDR_B        0x9bc00000 4M    normal WB-WA
 *  3 DDR_C        0x9c000000 8M    normal WB-WA (incl. link shm at 0x9c600000)
 *  4 RAM_CONSOLE  0x9b910000 64K   normal non-cacheable, XN (remoteproc trace)
 *  5 LINK_SHM     0x9c600000 2M    normal non-cacheable (A53 <-> R5F rings)
 *  6 ATCM         0x00000000 32K   normal, executable: this springboard keeps
 *                                  running from ATCM after the MPU is enabled
 */
#include <zephyr/linker/sections.h>
#include <zephyr/arch/cpu.h>

#define DRSR(size_bits) (((size_bits) << 1) | 1)
#define SIZE_2G   0x1e
#define SIZE_8M   0x16
#define SIZE_4M   0x15
#define SIZE_2M   0x14
#define SIZE_64K  0x0f
#define SIZE_32K  0x0e
/* DRACR: XN[12] AP[10:8] TEX[5:3] S[2] C[1] B[0] */
#define ACR_DEVICE_XN   0x1304  /* AP=011, S=1, strongly-ordered, XN */
#define ACR_DDR_WBWA    0x030b  /* AP=011, TEX=001 C=1 B=1: WB write-allocate */
#define ACR_NOCACHE_XN  0x1308  /* AP=011, TEX=001 C=0 B=0: normal non-cacheable, XN */
#define ACR_NOCACHE     0x0308

_ASM_FILE_PROLOGUE

/* r0 = region, r1 = base, r2 = DRSR, r3 = DRACR */
.macro mpu_region num, base, drsr, dracr
	mov r0, #\num
	mcr p15, 0, r0, c6, c2, 0      /* RGNR */
	ldr r1, =\base
	mcr p15, 0, r1, c6, c1, 0      /* DRBAR */
	ldr r3, =\dracr
	mcr p15, 0, r3, c6, c1, 4      /* DRACR */
	ldr r2, =\drsr
	mcr p15, 0, r2, c6, c1, 2      /* DRSR (enable last) */
.endm

GTEXT(__boot_spring)
SECTION_SUBSEC_FUNC(boot_section,_start,__boot_spring)
	mpu_region 0, 0x00000000, DRSR(SIZE_2G),  ACR_DEVICE_XN
	mpu_region 1, 0x9ba00000, DRSR(SIZE_2M),  ACR_DDR_WBWA
	mpu_region 2, 0x9bc00000, DRSR(SIZE_4M),  ACR_DDR_WBWA
	mpu_region 3, 0x9c000000, DRSR(SIZE_8M),  ACR_DDR_WBWA
	mpu_region 4, 0x9b910000, DRSR(SIZE_64K), ACR_NOCACHE_XN
	mpu_region 5, 0x9c600000, DRSR(SIZE_2M),  ACR_NOCACHE
	mpu_region 6, 0x00000000, DRSR(SIZE_32K), ACR_DDR_WBWA

	mrc p15, 0, r0, c1, c0, 0      /* SCTLR */
	orr r0, #(1 << 17)             /* BR: background region for the rest */
	orr r0, #1                     /* M: MPU enable */
	dsb
	mcr p15, 0, r0, c1, c0, 0
	isb
	b __start

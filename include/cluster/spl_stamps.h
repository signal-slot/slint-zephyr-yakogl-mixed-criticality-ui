/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The U-Boot SPL's own timeline on the Verdin iMX8M Plus, for the image that
 * runs last to print.
 *
 * What it is for: the loader's first stamp reads about 426 ms on the system
 * counter, and what the stages before the loader spend those on (the LPDDR4
 * training, the copy of the loader's payload with the data cache off, the
 * eMMC stream, the CAAM, TF-A, the console) was only ever estimated. An SPL
 * built with SPL_YK_STAMPS (spl-imx8mp/ in this repository) stamps the
 * counter at its stages and leaves the table in DDR.
 *
 * Where it is: physical 0x4100_0800, the second half of the page whose first
 * 72 bytes are the second-stage loader's record ('BS2T' at 0x4100_0000). The
 * SPL writes it just before it jumps to TF-A; neither TF-A nor the loader
 * writes there (the loader maps the page and stores its own 72 bytes), so the
 * image that reads the loader's record reads this one through the same
 * mapping.
 *
 * The clock is CNTPCT_EL0, the same counter as cluster/boot_timeline.h. The
 * SPL enables the counter in timer_init(); what the Boot ROM left in it
 * (clock gate, control register, count) is in the header, because whether
 * "counter 0" is the SPL's start or earlier is one of the things to learn.
 *
 * The layout and the ids are typed a second time in the SPL patch
 * (spl-imx8mp/patches/u-boot/, include/yk_spl.h): change both in the same
 * step, and raise the version.
 */
#ifndef CLUSTER_SPL_STAMPS_H_
#define CLUSTER_SPL_STAMPS_H_

#include <stdint.h>

#define CLUSTER_SPL_STAMPS_PAGE 0x41000000u /* the page (the loader's record is at its start) */
#define CLUSTER_SPL_STAMPS_OFFSET 0x800u
#define CLUSTER_SPL_STAMPS_MAGIC 0x544c5053u /* 'SPLT' */
#define CLUSTER_SPL_STAMPS_VERSION 1u
#define CLUSTER_SPL_STAMPS_SLOTS 96u

/* cluster_spl_stamps.flags: the switches the SPL was built with */
#define CLUSTER_SPL_F_DIRECT_LOAD 0x01u
#define CLUSTER_SPL_F_QUIET 0x02u
#define CLUSTER_SPL_F_NO_CAAM 0x04u
#define CLUSTER_SPL_F_FIT_PAGE_SCAN 0x08u
#define CLUSTER_SPL_F_SINGLE_RANK_FIRST 0x10u
#define CLUSTER_SPL_F_ENTRY_MARK 0x20u

/* The stages; "arg" is what the comment says, 0 otherwise. */
enum cluster_spl_stage {
	CLUSTER_SPL_BOARD_INIT_F = 1, /* board_init_f(): the first C code */
	CLUSTER_SPL_TIMER_INIT,       /* timer_init() is about to enable the counter; arg: CNTCR */
	CLUSTER_SPL_EARLY_INIT_DONE,  /* clocks, pins, the driver model are up */
	CLUSTER_SPL_CONSOLE_DONE,     /* the UART is up, the banner printed */
	CLUSTER_SPL_PMIC_BEGIN,       /* power_init_board() */
	CLUSTER_SPL_PMIC_END,
	CLUSTER_SPL_DDR_BEGIN,        /* ddr_init(); arg: 2 dual rank, 1 single rank */
	CLUSTER_SPL_DDR_FW_BEGIN,     /* training firmware load; arg: setpoint | fw type << 8 */
	CLUSTER_SPL_DDR_FW_END,
	CLUSTER_SPL_DDR_TRAIN_BEGIN,  /* the PHY's firmware starts; arg: setpoint | Mbps << 8 */
	CLUSTER_SPL_DDR_TRAIN_END,    /* arg: setpoint | (1 if it failed) << 8 */
	CLUSTER_SPL_DDR_END,          /* ddr_init() returned; arg: 0 ok, 1 failed */
	CLUSTER_SPL_DDR_DONE,         /* spl_dram_init() done; arg: 2 dual, 1 single, 0 none */
	CLUSTER_SPL_BOARD_INIT_R,     /* board_init_r() */
	CLUSTER_SPL_CAAM_BEGIN,       /* the caam_jr probe (RNG instantiation) */
	CLUSTER_SPL_CAAM_END,         /* arg: 0 ok, 1 failed, 2 left out */
	CLUSTER_SPL_BOARD_INIT_DONE,  /* spl_board_init() done */
	CLUSTER_SPL_LOAD_BEGIN,       /* the ROM API loader starts; arg: the ROM's boot device word */
	CLUSTER_SPL_FIT_FOUND,        /* FIT header seen; arg: its offset in the stream buffer */
	CLUSTER_SPL_FIT_HEADER,       /* the whole FIT header is in memory; arg: its size */
	CLUSTER_SPL_IMG_BEGIN,        /* a FIT image is asked for; arg: destination address */
	CLUSTER_SPL_ROM_DL_BEGIN,     /* a ROM download for it; arg: bytes */
	CLUSTER_SPL_ROM_DL_END,
	CLUSTER_SPL_IMG_END,          /* the image is at its destination; arg: bytes */
	CLUSTER_SPL_DIRECT,           /* direct load; arg: 1 taken, 2 head differs (copied),
				       * 3 not applicable (copied) */
	CLUSTER_SPL_JUMP,             /* about to jump; arg: entry point */
	CLUSTER_SPL_STAGES
};

struct cluster_spl_rec {
	uint32_t id; /* enum cluster_spl_stage */
	uint32_t arg;
	uint64_t t; /* CNTPCT_EL0 */
};

struct cluster_spl_stamps {
	uint32_t magic;
	uint32_t version;
	uint32_t count; /* stamps taken; those past `slots` are lost */
	uint32_t slots;
	uint32_t cntfrq;    /* CNTFRQ_EL0 as the ROM left it */
	uint32_t flags;     /* CLUSTER_SPL_F_* */
	uint32_t ccgr_sctr; /* CCM CCGR57 (the counter's clock gate) as the ROM left it */
	uint32_t cntcr;     /* SYS_CTR CNTCR before timer_init() wrote it */
	uint64_t entry_cntpct; /* CNTPCT_EL0 at the SPL's first instructions */
	uint64_t cntcv;        /* SYS_CTR CNTCV before timer_init() */
	uint32_t boot_dev;     /* ROM API: QUERY_BT_DEV */
	uint32_t boot_stage;   /* ROM API: QUERY_BT_STAGE */
	uint32_t pagesize;     /* ROM API: QUERY_PAGE_SZ */
	uint32_t searched;     /* kilobytes downloaded until the FIT header showed */
	struct cluster_spl_rec rec[CLUSTER_SPL_STAMPS_SLOTS];
};

_Static_assert(sizeof(struct cluster_spl_stamps) == 64u + 16u * CLUSTER_SPL_STAMPS_SLOTS,
	       "the SPL writes this layout");
_Static_assert(CLUSTER_SPL_STAMPS_OFFSET + sizeof(struct cluster_spl_stamps) <= 4096u,
	       "the table ends inside the page");

#endif /* CLUSTER_SPL_STAMPS_H_ */

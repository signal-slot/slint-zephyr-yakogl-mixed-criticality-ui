/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * supervisor/core/spl_stamps.h on the host: a table as the SPL writes it
 * becomes the lines the Supervisor prints; a table that is not one prints
 * nothing; a line never overruns its buffer.
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>

#include "spl_stamps.h"

static char lines[32][SPL_STAMPS_LINE + 8];
static unsigned int nlines;

static void emit(const char *line)
{
	assert(nlines < 32u);
	assert(strlen(line) < SPL_STAMPS_LINE);
	strcpy(lines[nlines++], line);
}

static void put(struct cluster_spl_stamps *s, uint32_t id, uint32_t arg, uint64_t us)
{
	if (s->count < s->slots) {
		s->rec[s->count].id = id;
		s->rec[s->count].arg = arg;
		s->rec[s->count].t = us * 8u; /* 8 MHz */
	}
	s->count++;
}

static struct cluster_spl_stamps table(void)
{
	struct cluster_spl_stamps s;

	memset(&s, 0, sizeof(s));
	s.magic = CLUSTER_SPL_STAMPS_MAGIC;
	s.version = CLUSTER_SPL_STAMPS_VERSION;
	s.slots = CLUSTER_SPL_STAMPS_SLOTS;
	s.cntfrq = 8000000u;
	s.ccgr_sctr = 3u;
	s.cntcr = 0x103u;
	s.cntcv = 1000u * 8u;
	s.entry_cntpct = 1010u * 8u;
	s.boot_dev = 0x20201u;
	s.boot_stage = 6u;
	s.pagesize = 512u;
	s.searched = 189u;
	return s;
}

int main(void)
{
	struct cluster_spl_stamps s = table();
	unsigned int n;

	/* a short table: every kind of token */
	put(&s, CLUSTER_SPL_BOARD_INIT_F, 0, 1020);
	put(&s, CLUSTER_SPL_TIMER_INIT, 0x103, 1030);
	put(&s, CLUSTER_SPL_DDR_BEGIN, 2, 5000);
	put(&s, CLUSTER_SPL_DDR_FW_BEGIN, 0 | (0u << 8), 5100);
	put(&s, CLUSTER_SPL_DDR_TRAIN_BEGIN, 0 | (4000u << 8), 9000);
	put(&s, CLUSTER_SPL_DDR_TRAIN_END, 0 | (1u << 8), 20000);
	put(&s, CLUSTER_SPL_DDR_END, 1, 20010);
	put(&s, CLUSTER_SPL_IMG_BEGIN, 0x40200000u, 300000);
	put(&s, CLUSTER_SPL_ROM_DL_BEGIN, 3244032, 300010);
	put(&s, CLUSTER_SPL_IMG_END, 3244128, 400000);
	put(&s, CLUSTER_SPL_JUMP, 0x970000, 410000);
	put(&s, 99, 0xabc, 410001); /* an id this reader does not know */
	n = spl_stamps_print(&s, 8000000u, emit);
	assert(n == 4u && nlines == 4u);
	assert(strcmp(lines[0], "[YKTL] spl: 12 of 12 stamps, counter 8000000 Hz; ROM left: CNTFRQ 8000000 "
				"CCGR 0x3 CNTCR 0x103") == 0);
	assert(strcmp(lines[1], "[YKTL] spl: CNTCV 1000 us, at entry 1010 us; boot dev 0x20201 stage 0x6 "
				"page 512, FIT after 189 KiB; flags 0x0") == 0);
	assert(strcmp(lines[2], "[YKTL] spl us: f=1020 timer:103=1030 ddr<:2=5000 fw<:0/0=5100 "
				"train<:0/4000=9000 train>:0/1=20000 ddr>:1=20010") == 0);
	assert(strcmp(lines[3], "[YKTL] spl us: img<:40200000=300000 rom<:3244032=300010 "
				"img>:3244128=400000 jump:970000=410000 ?99:abc=410001") == 0);

	/* a table that overflowed: its 96 tokens, each whole, on lines that fit */
	s = table();
	for (unsigned int i = 0; i < 100u; i++) {
		put(&s, CLUSTER_SPL_DDR_TRAIN_BEGIN, 3u | (4000u << 8), 4000000000u + i);
	}
	nlines = 0;
	n = spl_stamps_print(&s, 8000000u, emit);
	assert(n == nlines && strncmp(lines[0], "[YKTL] spl: 96 of 100 stamps", 28) == 0);
	{
		unsigned int tokens = 0;

		for (unsigned int i = 2; i < nlines; i++) {
			const char *p = lines[i];

			while ((p = strstr(p, " train<:3/4000=40000000")) != NULL) {
				assert(p[25] == ' ' || p[25] == '\0'); /* two more digits, then the end */
				tokens++;
				p++;
			}
		}
		assert(tokens == 96u);
	}

	/* no stamps: the two header lines */
	s = table();
	nlines = 0;
	assert(spl_stamps_print(&s, 8000000u, emit) == 2u);

	/* not a table, another version, another size: nothing */
	nlines = 0;
	s = table();
	s.magic = 0;
	assert(spl_stamps_print(&s, 8000000u, emit) == 0u);
	s = table();
	s.version = 2;
	assert(spl_stamps_print(&s, 8000000u, emit) == 0u);
	s = table();
	s.slots = 97;
	assert(spl_stamps_print(&s, 8000000u, emit) == 0u);
	assert(nlines == 0u);

	/* a counter frequency of 0 must not divide */
	s = table();
	put(&s, CLUSTER_SPL_JUMP, 1, 1);
	nlines = 0;
	assert(spl_stamps_print(&s, 0u, emit) == 3u);
	assert(strstr(lines[2], "jump:1=0") != NULL);

	printf("spl_stamps: ok\n");
	return 0;
}

/* SPDX-License-Identifier: Apache-2.0 */
/*
 * Host test of src/a53_power_m7.c, the M7's DOWN / UP state machine: the MU,
 * the GPC PSR flag and SRC_GPR10 are modelled here; the power page is mapped
 * at its real address, CLUSTER_A53_POWER_ADDR, so the code runs unchanged.
 * Build and run: tests/a53_power/run.sh
 */
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <sys/mman.h>
#include <cluster/a53_power.h>
#include "a53_power_m7.h"
#include "touch_m7.h"

static uint32_t mu_b_cr, gpc_psr, gpr10, mu_raises;
static uint32_t gpc_cfg = 0x00001000u; /* L2RSTDIS_DEASSERT_CNT reset 0x10 */
static bool touched;
static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

uint32_t sys_read32(uintptr_t a)
{
	if (a == CLUSTER_MU1_B_BASE + CLUSTER_MU_CR) return mu_b_cr;
	if (a == CLUSTER_GPC_A53SCU_SR) return gpc_cfg | gpc_psr;
	if (a == CLUSTER_SRC_GPR10) return gpr10;
	printf("unexpected read 0x%lx\n", (unsigned long)a); fails++; return 0;
}
void sys_write32(uint32_t v, uintptr_t a)
{
	if (a == CLUSTER_MU1_B_BASE + CLUSTER_MU_CR) {
		if ((v & CLUSTER_MU_GI1_REQ) && !(mu_b_cr & CLUSTER_MU_GI1_REQ)) mu_raises++;
		mu_b_cr = v; return;
	}
	if (a == CLUSTER_GPC_A53SCU_SR) { gpc_psr &= ~(v & CLUSTER_GPC_PSR); gpc_cfg = v & ~CLUSTER_GPC_PSR; return; } /* PSR W1C, rest RW */
	if (a == CLUSTER_SRC_GPR10) { gpr10 = v; return; }
	if (a >= 0x30380800u && a < 0x30380800u + 16u * 39u && (a & 0xFu) == 4u && v == 0x30u) return; /* PLL_CTRL SET */
	printf("unexpected write 0x%lx\n", (unsigned long)a); fails++;
}
bool touch_m7_pressed(void) { return touched; }
int touch_m7_start_result(void) { return 0; }
uint64_t m7_sysctr_now(void) { static uint64_t t; return t += 8000; }

/* The A53 side taking the request: clears GIP (here: the B side's GIR). */
static void a53_takes_mu(void) { mu_b_cr &= ~CLUSTER_MU_GI1_REQ; }

int main(void)
{
	void *pg = mmap((void *)(uintptr_t)(CLUSTER_A53_POWER_ADDR & ~0xFFFu), 0x1000,
			PROT_READ | PROT_WRITE, MAP_FIXED | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
	assert(pg != MAP_FAILED);
	volatile struct cluster_a53_power *P = (void *)(uintptr_t)CLUSTER_A53_POWER_ADDR;
	uint64_t ms = 0;

	P->a53_state = CLUSTER_A53_ST_RUN_COLD;           /* the A53 wrote it first */
	a53_power_m7_init();
	CHECK(gpr10 == 0x5555u);
	CHECK(P->magic == CLUSTER_A53_POWER_MAGIC);
	CHECK(P->a53_state == CLUSTER_A53_ST_RUN_COLD);    /* not the M7's to clear */
	CHECK(!a53_power_m7_a53_down());

	/* no touch: nothing happens */
	for (int i = 0; i < 10; i++) a53_power_m7_poll(ms += 16);
	CHECK(mu_raises == 0 && P->cmd == CLUSTER_A53_CMD_NONE);

	/* touch: DOWN raised, frames dropped at once. (PSR is cleared at init
	 * and on every return to UP, so PSR set in UP means the cluster is off:
	 * that case is below, "given up at 3 s ... goes down late".) */
	touched = true;
	a53_power_m7_poll(ms += 16);
	CHECK(P->cmd == CLUSTER_A53_CMD_DOWN && P->cmd_seq == 1u && mu_raises == 1u);
	CHECK(a53_power_m7_a53_down());
	CHECK(P->m7_down_req != 0u);
	a53_takes_mu();
	a53_power_m7_poll(ms += 16);                      /* not off yet */
	CHECK(P->m7_scu_off == 0u);
	gpc_psr = CLUSTER_GPC_PSR;                         /* TF-A took the cluster down */
	a53_power_m7_poll(ms += 16);
	CHECK(P->m7_scu_off != 0u);
	/* still touched: stays down, no second request */
	for (int i = 0; i < 50; i++) a53_power_m7_poll(ms += 16);
	CHECK(mu_raises == 1u && a53_power_m7_a53_down());

	/* release: UP raised */
	touched = false;
	a53_power_m7_poll(ms += 16);
	CHECK(P->cmd == CLUSTER_A53_CMD_UP && P->cmd_seq == 2u && mu_raises == 2u);
	CHECK(P->m7_up_req != 0u && a53_power_m7_a53_down());
	a53_takes_mu();
	/* a touch while it boots again is ignored */
	touched = true;
	for (int i = 0; i < 20; i++) a53_power_m7_poll(ms += 16);
	CHECK(mu_raises == 2u);
	P->a53_state = CLUSTER_A53_ST_RUN_RESTART;
	a53_power_m7_poll(ms += 16);
	CHECK(a53_power_m7_a53_down());           /* D1: no frame of this boot yet */
	P->a53_first_frame = P->m7_up_req + 1u;
	a53_power_m7_poll(ms += 16);
	CHECK(!a53_power_m7_a53_down());
	CHECK(gpc_cfg == 0x00001000u);            /* D2: config kept through every clear */

	/* a finger left on the screen after the restart asks for nothing */
	for (int i = 0; i < 20; i++) a53_power_m7_poll(ms += 16);
	CHECK(mu_raises == 2u);

	/* a DOWN the A53 never acts on: back to UP after 3 s, A53 left alone,
	 * and no new DOWN while the same finger stays */
	touched = false; a53_power_m7_poll(ms += 16);
	touched = true;
	a53_power_m7_poll(ms += 16);
	CHECK(mu_raises == 3u && a53_power_m7_a53_down());
	for (int i = 0; i < 200; i++) a53_power_m7_poll(ms += 16);  /* 3.2 s, no PSR */
	CHECK(!a53_power_m7_a53_down());
	CHECK(P->cmd_seq == 3u);
	/* the request the A53 never took is still pending: the next one does not
	 * raise a second interrupt, it only rewrites the word */
	touched = false; a53_power_m7_poll(ms += 16);
	touched = true;  a53_power_m7_poll(ms += 16);
	CHECK(mu_raises == 3u && P->cmd == CLUSTER_A53_CMD_DOWN && P->cmd_seq == 4u);

	/* finish that DOWN (seq 4): off, release, up, running */
	a53_takes_mu();
	gpc_psr = CLUSTER_GPC_PSR; a53_power_m7_poll(ms += 16);
	touched = false; a53_power_m7_poll(ms += 16);
	CHECK(P->cmd == CLUSTER_A53_CMD_UP);
	a53_takes_mu();
	P->a53_state = CLUSTER_A53_ST_RUN_RESTART;
	P->a53_first_frame = P->m7_up_req + 1u; a53_power_m7_poll(ms += 16);
	CHECK(!a53_power_m7_a53_down());

	/* a touch held past the WDOG1 bound: the A53 comes back anyway */
	{
		uint32_t r0 = mu_raises;

		touched = true; a53_power_m7_poll(ms += 16);       /* DOWN */
		CHECK(mu_raises == r0 + 1u);
		a53_takes_mu();
		gpc_psr = CLUSTER_GPC_PSR; a53_power_m7_poll(ms += 16); /* OFF */
		for (int i = 0; i < 6000; i++) a53_power_m7_poll(ms += 16); /* 96 s */
		CHECK(mu_raises == r0 + 1u && P->cmd == CLUSTER_A53_CMD_DOWN);
		for (int i = 0; i < 1000; i++) a53_power_m7_poll(ms += 16); /* +16 s */
		CHECK(mu_raises == r0 + 2u && P->cmd == CLUSTER_A53_CMD_UP);
		a53_takes_mu();
		P->a53_state = CLUSTER_A53_ST_RUN_RESTART;
		P->a53_first_frame = P->m7_up_req + 1u;
		touched = false; a53_power_m7_poll(ms += 16);
		CHECK(!a53_power_m7_a53_down());
	}

	/* D3: DOWN taken slowly -- the A53 says GOING_DOWN, the cluster is off
	 * after 5 s: waited for, not given up at 3 s */
	{
		uint32_t r0 = mu_raises;

		touched = true; a53_power_m7_poll(ms += 16);
		CHECK(mu_raises == r0 + 1u);
		a53_takes_mu();
		P->a53_state = CLUSTER_A53_ST_GOING_DOWN;
		for (int i = 0; i < 312; i++) a53_power_m7_poll(ms += 16); /* 5 s */
		CHECK(a53_power_m7_a53_down());
		gpc_psr = CLUSTER_GPC_PSR; a53_power_m7_poll(ms += 16);
		CHECK(P->m7_scu_off != 0u);
		touched = false; a53_power_m7_poll(ms += 16);
		CHECK(mu_raises == r0 + 2u && P->cmd == CLUSTER_A53_CMD_UP);
		a53_takes_mu();
		P->a53_state = CLUSTER_A53_ST_RUN_RESTART;
		P->a53_first_frame = P->m7_up_req + 1u; a53_power_m7_poll(ms += 16);
		CHECK(!a53_power_m7_a53_down());
	}

	/* D3: given up at 3 s (DOWN not taken), then the A53 goes down late:
	 * PW_UP sees PSR and wakes it on the next release */
	{
		uint32_t r0 = mu_raises;

		P->a53_state = CLUSTER_A53_ST_RUN_RESTART;   /* not taken yet */
		touched = true; a53_power_m7_poll(ms += 16);
		a53_takes_mu();
		for (int i = 0; i < 200; i++) a53_power_m7_poll(ms += 16); /* 3.2 s */
		CHECK(!a53_power_m7_a53_down());
		gpc_psr = CLUSTER_GPC_PSR;                    /* late suspend */
		a53_power_m7_poll(ms += 16);
		CHECK(a53_power_m7_a53_down());
		touched = false; a53_power_m7_poll(ms += 16);
		CHECK(mu_raises == r0 + 2u && P->cmd == CLUSTER_A53_CMD_UP);
	}

	/* D6: an M7 start after a warm reset goes on from the A53's ack */
	P->ack_seq = 41u;
	a53_power_m7_init();
	CHECK(P->cmd_seq == 41u);

	printf("%s: %d failure(s)\n", fails ? "a53_power FAILED" : "a53_power ok", fails);
	return fails != 0;
}

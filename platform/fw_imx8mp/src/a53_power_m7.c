/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The M7's side of include/cluster/a53_power.h (MCUI_M7_A53_RESTART): while
 * the screen is touched the A53 side is down, and when the touch is released
 * it boots again (owner, 2026-11-03).
 *
 *   UP --touch--> DOWN_REQ : cmd = DOWN, MU_1 GI1 raised. From this moment
 *                            the A53's frames are not used (the safety layer
 *                            goes up over black, as after any A53 loss).
 *   DOWN_REQ --PSR--> OFF  : GPC_PGC_A53SCU_SR PSR set, the cluster is off
 *                            (TF-A's SYSTEM_SUSPEND took it down).
 *   OFF --release--> UP_REQ: cmd = UP, MU_1 GI1 raised: the GPC wakes core 0,
 *                            TF-A enters the loader, the image boots again.
 *   UP_REQ --RUN_RESTART--> UP: the image says it is running; its frames are
 *                            taken again through the ring's own reattach.
 *
 * DOWN is taken on the press (the finger landing), not while it stays: a DOWN
 * that never reaches PSR (the A53 refused or is hung) returns to UP after 3 s
 * and leaves the A53 as it is, and the next attempt needs a new press. UP that
 * never brings RUN_RESTART stays in UP_REQ, safety layer only, which is the
 * right picture for a lost A53.
 *
 * Clocks: TF-A sets every CCGR to 0x3 at boot (imx-atf gpc.c:442-445, domain
 * 0 needed all the time), and the board's BL31 is the standard build (no LPA
 * suspend path, which is the one that gates CCGRs), so I2C2, GPIO4/5, MU_1,
 * PWM3 and MEDIAMIX keep their clocks while the A53 is down.
 */
#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/logging/log.h>
#include <cmsis_core.h>
#include <cluster/a53_power.h>
#include "touch_m7.h"
#include "a53_power_m7.h"

LOG_MODULE_REGISTER(a53_power, LOG_LEVEL_INF);

BUILD_ASSERT(sizeof(struct cluster_a53_power) <= 0x200u, "the power page is the last 512 B of the timeline page");

#define P ((volatile struct cluster_a53_power *)(uintptr_t)CLUSTER_A53_POWER_ADDR)

enum a53_pw_state { PW_UP, PW_DOWN_REQ, PW_OFF, PW_UP_REQ };

/* Well inside the 128 s WDOG1 timeout the A53 sets before it goes down. */
#define A53_OFF_MAX_MS 110000u

static enum a53_pw_state state = PW_UP;
static uint64_t state_ms;
static bool was_touched;

/*
 * The word first, then the interrupt (desk audit D9): the A side clears GIP1
 * and then reads the page, so a request raised after the word is written is
 * never read with the old word. A request still pending (GIR1 set: the A side
 * has not taken the last one) stands for the new word too.
 */
static void mu_raise(uint32_t cmd)
{
	uint32_t cr;

	P->cmd = cmd;
	P->cmd_seq = P->cmd_seq + 1u;
	__DSB();
	cr = sys_read32(CLUSTER_MU1_B_BASE + CLUSTER_MU_CR);
	if (cr & CLUSTER_MU_GI1_REQ) {
		LOG_WRN("MU GI1 still pending when raising cmd %u", (unsigned)cmd);
	} else {
		sys_write32(cr | CLUSTER_MU_GI1_REQ, CLUSTER_MU1_B_BASE + CLUSTER_MU_CR);
	}
}

/*
 * GPC_PGC_A53SCU_SR (IMX8MPRM Rev. 3 §5.2.11.4): PSR (bit 0) is
 * write-1-to-clear, but the register also holds L2RSTDIS_DEASSERT_CNT
 * (17:8, reset 0x10, "can't be programmed to zero") and PUP_CLK_DIV_SEL; a
 * plain write of 1 zeroed them (desk audit D2). Read, keep, write.
 */
static void psr_clear(void)
{
	sys_write32(sys_read32(CLUSTER_GPC_A53SCU_SR) | CLUSTER_GPC_PSR, CLUSTER_GPC_A53SCU_SR);
}

static bool psr_set(void)
{
	return (sys_read32(CLUSTER_GPC_A53SCU_SR) & CLUSTER_GPC_PSR) != 0u;
}

/*
 * The PLL outputs this core can be clocked from, needed by domain 1 too
 * (desk audit R2). CCM_PLL_CTRLn reset 0x2: domain 0 (the A53) RUN and WAIT,
 * other domains 0 (IMX8MPRM Rev. 3 §5.1.7.2; n per Table 5-2: 15 DRAM_PLL1,
 * 16-24 SYSTEM_PLL1 and its dividers, 25-34 SYSTEM_PLL2 and its dividers).
 * The SoC init sets 16, 25, 34 and 37 for this domain; the dividers (its AHB
 * root is SYSTEM_PLL1_DIV6) and the DRAM PLL are left on domain 0's word,
 * which goes to STOP while the cluster is off. SETTING1 (bits 5:4) = 11
 * "needed all the time", through the SET alias (+4): all of them are on
 * already, so this changes nothing but the dependency.
 */
static void pll_ctrl_need_for_m7(void)
{
	static const uint8_t n[] = {15, 17, 18, 19, 20, 21, 22, 23, 24,
				    26, 27, 28, 29, 30, 31, 32, 33};

	for (size_t i = 0; i < ARRAY_SIZE(n); i++) {
		sys_write32(0x30u, 0x30380800u + 16u * n[i] + 4u);
	}
}

void a53_power_m7_init(void)
{
	pll_ctrl_need_for_m7();
	/* TF-A keeps the DDR out of retention on SYSTEM_SUSPEND while this
	 * word is exactly 0x5555 (bit 17, the ROM's exception flag, is 0). */
	sys_write32(CLUSTER_LPA_M_CORE_ACTIVE, CLUSTER_SRC_GPR10);
	P->cmd = CLUSTER_A53_CMD_NONE;
	/* Go on from what the A53 last acted on: after a warm reset the DDR (and
	 * its ack_seq) may survive, and a DOWN numbered like it would be taken
	 * as already done (desk audit D6). On a cold boot it has acked nothing. */
	P->cmd_seq = P->ack_seq;
	psr_clear();
	P->m7_down_req = 0u;
	P->m7_scu_off = 0u;
	P->m7_up_req = 0u;
	/* The a53_* fields are the A53's: it may already have written them. */
	__DSB();
	P->magic = CLUSTER_A53_POWER_MAGIC;
}

bool a53_power_m7_a53_down(void)
{
	return state != PW_UP;
}

void a53_power_m7_poll(uint64_t now_ms)
{
	const bool touched = touch_m7_pressed();
	/* DOWN on the press itself: a finger still on the screen after a DOWN
	 * that failed, or after the A53 came back, asks for nothing more. */
	const bool pressed = touched && !was_touched;

	was_touched = touched;
	switch (state) {
	case PW_UP:
		/* The cluster went off although this side had given up waiting
		 * (a DOWN taken late, desk audit D3): it is off, and it is
		 * this side's to wake. */
		if (psr_set()) {
			P->m7_scu_off = m7_sysctr_now();
			LOG_WRN("A53 cluster found off (late DOWN, state %u)", (unsigned)P->a53_state);
			state = PW_OFF;
			state_ms = now_ms;
			break;
		}
		if (pressed && touch_m7_start_result() == 0) {
			psr_clear();
			P->m7_down_req = m7_sysctr_now();
			mu_raise(CLUSTER_A53_CMD_DOWN);
			state = PW_DOWN_REQ;
			state_ms = now_ms;
			LOG_INF("touch: A53 down requested (seq %u)", (unsigned)P->cmd_seq);
		}
		break;
	case PW_DOWN_REQ:
		if (sys_read32(CLUSTER_GPC_A53SCU_SR) & CLUSTER_GPC_PSR) {
			P->m7_scu_off = m7_sysctr_now();
			LOG_INF("A53 cluster off after %u ms", (unsigned)(now_ms - state_ms));
			state = PW_OFF;
			state_ms = now_ms;
		} else if (now_ms - state_ms >
			   ((P->a53_state == CLUSTER_A53_ST_GOING_DOWN ||
			     P->a53_state == CLUSTER_A53_ST_SUSPENDING) ? 10000u : 3000u)) {
			/* 3 s for a DOWN not taken at all; 10 s once the A53 says it
			 * is on its way (its GPU quiesce and CPU_OFF take up to 2.5 s,
			 * desk audit D3). PW_UP still watches PSR. */
			LOG_ERR("A53 did not go down in 3 s (state %u, rc %d)",
				(unsigned)P->a53_state, (int)P->suspend_rc);
			state = PW_UP;
		}
		break;
	case PW_OFF:
		/*
		 * Also after A53_OFF_MAX_MS whatever the touch: WDOG1 keeps
		 * counting while the cluster is off, and the A53 left it at its
		 * longest, 128 s, before going down; its timeout is WDOG_B, a
		 * board reset (yakogl gc_wdog_arm_stretch_max()).
		 */
		if (!touched || now_ms - state_ms > A53_OFF_MAX_MS) {
			P->m7_up_req = m7_sysctr_now();
			mu_raise(CLUSTER_A53_CMD_UP);
			LOG_INF("%s: A53 wake requested after %u ms off",
				touched ? "still touched, WDOG1 bound" : "release",
				(unsigned)(now_ms - state_ms));
			state = PW_UP_REQ;
			state_ms = now_ms;
		}
		break;
	case PW_UP_REQ:
		/* Running again AND its first frame of this boot published: until
		 * then the ring's newest frame is the previous boot's, and the
		 * ring's heartbeat check alone would take it (desk audit D1).
		 * Both stamps are on the system counter. */
		if (P->a53_state == CLUSTER_A53_ST_RUN_RESTART &&
		    P->a53_first_frame > P->m7_up_req) {
			psr_clear();
			state = PW_UP;
			LOG_INF("A53 running again after %u ms (restarts %u)",
				(unsigned)(now_ms - state_ms), (unsigned)P->restarts);
		}
		break;
	}
}

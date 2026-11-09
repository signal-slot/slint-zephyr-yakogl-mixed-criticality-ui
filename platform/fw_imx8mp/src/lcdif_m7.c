/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The M7's half of the LCDIFv3 (0x32e8_0000) and the panel backlight (PWM3,
 * 0x3068_0000): adopt a chain somebody else brought up, and flip its
 * scan-out address at a frame boundary.
 *
 * This is deliberately *not* a display driver. The clocks, the MEDIAMIX power
 * domain, the DSIM, the D-PHY and the SN65DSI84 bridge belong to whoever
 * lit the panel -- U-Boot, then Linux -- and the M7 must never cold-start
 * them: it has no way to put them back. Everything here either reads a
 * register or writes one of exactly three:
 *
 *   CTRLDESCL_LOW0_4  / CTRLDESCL_HIGH0_4   the scan-out address
 *   CTRLDESCL0_5.SHADOW_LOAD_EN             latch it at the next vblank
 *   PWM3 PWMCR/PWMSAR/PWMPR (+ its CCM root and gate)  only if it is off
 *
 * The full bring-up for this chain exists and is proven on this silicon: it
 * is the A53 Zephyr display driver of yakogl
 * (https://github.com/signal-slot/yakogl: `driver/src/display/imx8mp_lcdif.c`,
 * and `driver/src/display/NOTES.md` for the whole chain). The register names, offsets, fields and the PWM
 * arithmetic below are that driver's, which in turn takes them from mainline
 * Linux `drivers/gpu/drm/mxsfb/lcdif_regs.h` and `drivers/pwm/pwm-imx27.c`.
 * What is new here is only that the M7 has an MPU instead of an MMU, so
 * these addresses need no mapping: the SoC's static MPU table
 * (zephyr/soc/nxp/imx/imx8m/m7/mpu_regions.c, region 0 "MASK") already
 * covers 0x0000_0000..0x3FFF_FFFF as Device memory, execute-never.
 *
 * Reserved offsets in this block bus-error rather than read as zero -- on
 * the A53 `mmio_rd 0x32e8002c` dumped core, and on the M7 the same access is
 * an imprecise BusFault that would take the safety core down. So this file
 * touches only offsets the A53 driver has already used on this board.
 */

#include <zephyr/kernel.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <errno.h>

#include "lcdif_m7.h"

#define LCDIF_BASE 0x32e80000u

#define LCDC_V8_CTRL              0x000
#define LCDC_V8_DISP_PARA         0x010
#define LCDC_V8_CTRLDESCL0_1      0x200
#define LCDC_V8_CTRLDESCL0_3      0x208
#define LCDC_V8_CTRLDESCL_LOW0_4  0x20c
#define LCDC_V8_CTRLDESCL_HIGH0_4 0x210
#define LCDC_V8_CTRLDESCL0_5      0x214

#define DISP_PARA_DISP_ON BIT(31)

#define CTRLDESCL0_1_GET_HEIGHT(r) (((r) >> 16) & 0xffffu)
#define CTRLDESCL0_1_GET_WIDTH(r)  ((r) & 0xffffu)
#define CTRLDESCL0_3_GET_PITCH(r)  ((r) & 0xffffu)

#define CTRLDESCL0_5_EN             BIT(31)
#define CTRLDESCL0_5_SHADOW_LOAD_EN BIT(30)
#define CTRLDESCL0_5_BPP_MASK       GENMASK(27, 24)
#define CTRLDESCL0_5_BPP_16_RGB565   (0x4u << 24)
#define CTRLDESCL0_5_BPP_32_ARGB8888 (0x9u << 24)
#define CTRLDESCL0_5_BPP_32_ABGR8888 (0xau << 24)

#define CTRLDESCL_HIGH0_4_ADDR_HIGH_MASK 0xfu

/*
 * lcdif_disable_controller() in mainline waits 36 ms, about two frames at
 * this panel's 60.6 Hz, and so does the A53 driver. A flip that takes longer
 * than that means the LCDIF is not vblanking, which is the one failure this
 * poll exists to report.
 */
#define SHADOW_LOAD_TIMEOUT_US 36000u
#define SHADOW_LOAD_STEP_US    50u

/* PWM3: the panel backlight, 150 Hz on GPIO1_IO14 (backlight-verdin-dsi). */
/* The names carry a MCUI_ prefix because hal_nxp's MIMX8ML8_cm7_COMMON.h
 * already defines PWM3_BASE and CCM_BASE, with the same values. Using its
 * names would bind this file to that header being included first.
 */
#define MCUI_PWM3_BASE 0x30680000u
#define MX3_PWMCR  0x00
#define MX3_PWMSAR 0x0c
#define MX3_PWMPR  0x10

#define MX3_PWMCR_STOPEN      BIT(25)
#define MX3_PWMCR_DOZEN       BIT(24)
#define MX3_PWMCR_WAITEN      BIT(23)
#define MX3_PWMCR_DBGEN       BIT(22)
#define MX3_PWMCR_CLKSRC_MASK GENMASK(17, 16)
#define MX3_PWMCR_CLKSRC_IPG_HIGH 2u
#define MX3_PWMCR_PRESCALER_MASK  GENMASK(15, 4)
#define MX3_PWMCR_SWR BIT(3)
#define MX3_PWMCR_EN  BIT(0)

/* clk-imx8mp.c: pwm3 root at ccm + 0xb480 (imx8mp_pwm3_sels[0] = osc_24m),
 * pwm3_root_clk gate at ccm + 0x42a0; 0x42a4 is its SET alias, so enabling
 * domain 0 leaves every other domain's bits alone.
 */
#define MCUI_CCM_BASE   0x30380000u
#define CCM_ROOT_PWM3     0xb480
#define CCM_CCGR_PWM3_SET 0x42a4
#define CCM_ROOT_ENABLE   BIT(28)
#define CCM_CCGR_DOMAIN0_ON 0x3u

#define PWM_CLOCK_HZ    24000000u
#define PWM_PERIOD_NS   6667179u /* pwms = <&pwm3 0 6667179 0>: 150 Hz */
#define PWM_SWR_POLLS   5

static inline uint32_t rd(uint32_t base, uint32_t off)
{
	return sys_read32((mem_addr_t)(base + off));
}

static inline void wr(uint32_t base, uint32_t off, uint32_t val)
{
	sys_write32(val, (mem_addr_t)(base + off));
}

static uint32_t bpp_of(uint32_t desc5)
{
	switch (desc5 & CTRLDESCL0_5_BPP_MASK) {
	case CTRLDESCL0_5_BPP_32_ARGB8888:
	case CTRLDESCL0_5_BPP_32_ABGR8888:
		return 4u;
	case CTRLDESCL0_5_BPP_16_RGB565:
		return 2u;
	default:
		return 0u;
	}
}

void lcdif_m7_read(struct lcdif_m7_state *s)
{
	uint32_t desc1, desc3;

	s->ctrl = rd(LCDIF_BASE, LCDC_V8_CTRL);
	s->disp_para = rd(LCDIF_BASE, LCDC_V8_DISP_PARA);
	s->desc5 = rd(LCDIF_BASE, LCDC_V8_CTRLDESCL0_5);
	desc1 = rd(LCDIF_BASE, LCDC_V8_CTRLDESCL0_1);
	desc3 = rd(LCDIF_BASE, LCDC_V8_CTRLDESCL0_3);

	/* The same two bits the A53 driver decides on, and for the same
	 * reason: they are the hardware's own answer, not a build option.
	 */
	s->running = (s->desc5 & CTRLDESCL0_5_EN) != 0u &&
		     (s->disp_para & DISP_PARA_DISP_ON) != 0u;
	s->width = CTRLDESCL0_1_GET_WIDTH(desc1);
	s->height = CTRLDESCL0_1_GET_HEIGHT(desc1);
	s->pitch = CTRLDESCL0_3_GET_PITCH(desc3);
	s->bytes_pp = bpp_of(s->desc5);
	s->fb = rd(LCDIF_BASE, LCDC_V8_CTRLDESCL_LOW0_4);
	s->fb_high = rd(LCDIF_BASE, LCDC_V8_CTRLDESCL_HIGH0_4) &
		     CTRLDESCL_HIGH0_4_ADDR_HIGH_MASK;
}

int lcdif_m7_set_fb(uint32_t phys, uint32_t *wait_us)
{
	uint32_t waited = 0u;

	wr(LCDIF_BASE, LCDC_V8_CTRLDESCL_LOW0_4, phys);
	/* The M7's carveout is under 4 GiB, so the high nibble is always 0 --
	 * written anyway, because whatever Linux left there is not ours.
	 */
	wr(LCDIF_BASE, LCDC_V8_CTRLDESCL_HIGH0_4, 0u);

	/* Read-modify-write, not a SET alias: only CTRL has one (+4/+8). */
	wr(LCDIF_BASE, LCDC_V8_CTRLDESCL0_5,
	   rd(LCDIF_BASE, LCDC_V8_CTRLDESCL0_5) | CTRLDESCL0_5_SHADOW_LOAD_EN);

	/*
	 * Asleep between polls, not k_busy_wait: the wait is most of a panel
	 * period, and a thread of lower priority than the caller (Zephyr's
	 * input thread, which delivers the touch; the UART reports) gets no CPU
	 * while it spins. With the M7 drawing alone every tick ends here, and
	 * on 2026-11-04 (x17) the touch release was never delivered. A sleep
	 * is at least a tick (1 ms), so the latch is seen up to 1 ms late; it
	 * happens at the vblank in hardware all the same. `waited` is measured.
	 */
	const uint32_t t0 = k_cycle_get_32();

	while (waited < SHADOW_LOAD_TIMEOUT_US) {
		if ((rd(LCDIF_BASE, LCDC_V8_CTRLDESCL0_5) &
		     CTRLDESCL0_5_SHADOW_LOAD_EN) == 0u) {
			if (wait_us != NULL) {
				*wait_us = waited;
			}
			return 0;
		}
		k_usleep(SHADOW_LOAD_STEP_US);
		waited = k_cyc_to_us_floor32(k_cycle_get_32() - t0);
	}
	if (wait_us != NULL) {
		*wait_us = waited;
	}
	return -ETIMEDOUT;
}

uint32_t lcdif_m7_backlight_cr(void)
{
	return rd(MCUI_PWM3_BASE, MX3_PWMCR);
}

bool lcdif_m7_backlight_on(void)
{
	return (lcdif_m7_backlight_cr() & MX3_PWMCR_EN) != 0u;
}

void lcdif_m7_backlight_ensure_on(void)
{
	uint32_t period, duty, prescale, cr;

	if (lcdif_m7_backlight_on()) {
		return; /* Linux's pwm_bl has it; leave the duty cycle alone. */
	}

	/* pwm_bl's shutdown only clears PWMCR.EN, but a kexec'd or crashed
	 * owner can have left the root clock gated too, so both are set.
	 */
	wr(MCUI_CCM_BASE, CCM_ROOT_PWM3, CCM_ROOT_ENABLE);
	wr(MCUI_CCM_BASE, CCM_CCGR_PWM3_SET, CCM_CCGR_DOMAIN0_ON);

	/* pwm_imx27_apply(): PWMPR holds the period minus two, PWMSAR the
	 * duty, both in prescaled clocks. 24 MHz * 6667179 ns = 160012
	 * cycles, prescale 3, period 53337, so PWMPR = 53335 -- the values
	 * the board's own Linux leaves behind (PWMCR 0x03c20021).
	 */
	period = (uint32_t)(((uint64_t)PWM_CLOCK_HZ * PWM_PERIOD_NS) / 1000000000ull);
	prescale = period / 0x10000u + 1u;
	period /= prescale;
	duty = period; /* full brightness: the safety layer must be readable */

	wr(MCUI_PWM3_BASE, MX3_PWMCR, MX3_PWMCR_SWR);
	for (int i = 0; i < PWM_SWR_POLLS; i++) {
		k_busy_wait(5);
		if ((rd(MCUI_PWM3_BASE, MX3_PWMCR) & MX3_PWMCR_SWR) == 0u) {
			break;
		}
	}
	wr(MCUI_PWM3_BASE, MX3_PWMSAR, duty);
	wr(MCUI_PWM3_BASE, MX3_PWMPR, period > 2u ? period - 2u : 0u);

	cr = FIELD_PREP(MX3_PWMCR_PRESCALER_MASK, prescale - 1u) |
	     FIELD_PREP(MX3_PWMCR_CLKSRC_MASK, MX3_PWMCR_CLKSRC_IPG_HIGH) |
	     MX3_PWMCR_STOPEN | MX3_PWMCR_DOZEN | MX3_PWMCR_WAITEN | MX3_PWMCR_DBGEN |
	     MX3_PWMCR_EN;
	wr(MCUI_PWM3_BASE, MX3_PWMCR, cr);
}

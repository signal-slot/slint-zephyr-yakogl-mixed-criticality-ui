/* SPDX-License-Identifier: Apache-2.0
 *
 * Verdin AM62P board duties of the SBL (verdin_board.h says which and where
 * each comes from). Register writes mirror U-Boot's, value for value.
 */
#include <string.h>
#include <kernel/dpl/DebugP.h>
#include <kernel/dpl/SystemP.h>
#include <kernel/dpl/ClockP.h>
#include <drivers/hw_include/hw_types.h>
#include <drivers/hw_include/cslr_soc.h>
#include <drivers/gtc/v0/cslr_gtc.h>
#include <drivers/soc.h>
#include <drivers/device_manager/sciclient.h>
#include "ti_drivers_config.h"
#include "ti_drivers_open_close.h"
#include "verdin_board.h"

VerdinBoardReport gVerdinBoard;

/* --- addresses (U-Boot arch/arm/mach-k3/include/mach/am62p_hardware.h) --- */
#define MCU_CTRL_MMR0_BASE               (0x04500000u)
#define MCU_CTRL_LFXOSC_CTRL             (MCU_CTRL_MMR0_BASE + 0x8038u) /* partition 2 */
#define MCU_CTRL_LFXOSC_32K_DISABLE_VAL  (1u << 7)
#define MCU_CTRL_LFXOSC_32K_BYPASS_VAL   (1u << 4) /* verdin-am62p.c:125 */
#define MCU_CTRL_DEVICE_CLKOUT_32K_CTRL  (MCU_CTRL_MMR0_BASE + 0x8058u) /* partition 2 */
#define MCU_CTRL_DEVICE_CLKOUT_LFOSC_SELECT_VAL (0x3u)
#define CTRLMMR_MCU_RST_CTRL             (0x04518170u) /* partition 6, am62p5_init.c:19 */
#define RST_CTRL_ESM_ERROR_RST_EN_Z_MASK (0xFFFDFFFFu) /* am62p5_init.c:20 */
#define CTRLMMR_WKUP_JTAG_DEVICE_ID      (0x43000018u)
#define JTAG_DEV_SPEED_MASK              (0x7C0u)       /* GENMASK(10, 6) */
#define JTAG_DEV_SPEED_SHIFT             (6u)

/* --- ESM (U-Boot drivers/misc/k3_esm.c) --- */
#define MAIN_ESM0_BASE                   (0x00420000u) /* k3-am62p-main.dtsi:271 */
#define MCU_ESM0_BASE                    (0x04100000u) /* k3-am62p-mcu.dtsi:19 */
#define ESM_EN                           (0x08u)
#define ESM_EN_KEY                       (0x0Fu)
#define ESM_SFT_RST                      (0x0Cu)
#define ESM_SFT_RST_KEY                  (0x0Fu)
#define ESM_STS(i)                       (0x404u + ((i) / 32u) * 0x20u)
#define ESM_INTR_EN_SET(i)               (0x408u + ((i) / 32u) * 0x20u)
#define ESM_INTR_PRIO_SET(i)             (0x410u + ((i) / 32u) * 0x20u)
#define ESM_PIN_EN_SET(i)                (0x414u + ((i) / 32u) * 0x20u)
#define ESM_BIT(i)                       (1u << ((i) % 32u))

static const uint32_t gMainEsmPins[] = { 224u, 225u, 227u, 241u, 242u, 248u };
static const uint32_t gMcuEsmPins[]  = { 0u, 1u, 2u, 85u };

/* --- DSS QoS (U-Boot arch/arm/mach-k3/r5/am62px/am62p_qos.h:35-36,
 *     am62p_qos_uboot.c; K3_QOS_REG/K3_QOS_VAL, mach/k3-qos.h) --- */
#define K3_DSS_UL_MAIN_0_VBUSM_DMA       (0x45D30000u)
#define K3_DSS_UL_MAIN_1_VBUSM_DMA       (0x45D30400u)
#define K3_QOS_REG(base, i)              ((base) + 0x100u + (i) * 4u)
#define DSS_QOS_VAL                      (15u << 4)    /* K3_QOS_VAL(0, 15, 0, 0, 0, 0) */

/* --- PCAL6408 (U-Boot drivers/gpio/pca953x_gpio.c:33-36) --- */
#define PCAL6408_ADDR                    (0x21u)       /* k3-am62p-verdin.dtsi:1267 */
#define PCA953X_INPUT                    (0u)
#define PCA953X_OUTPUT                   (1u)
#define PCA953X_DIRECTION                (3u)          /* 1 = input, 0 = output */
#define MOCI_PIN                         (1u << 0)     /* gpios = <0 ...> */

static void esm_enable(uint32_t base, const uint32_t *pins, uint32_t n)
{
	uint32_t i;

	/* the order of k3_esm_probe(): clear pending, then per pin priority,
	 * raw status clear, pin enable, interrupt enable; then the module */
	HW_WR_REG32(base + ESM_SFT_RST, ESM_SFT_RST_KEY);
	for (i = 0u; i < n; i++) {
		uint32_t p = pins[i];

		HW_WR_REG32(base + ESM_INTR_PRIO_SET(p), HW_RD_REG32(base + ESM_INTR_PRIO_SET(p)) | ESM_BIT(p));
		HW_WR_REG32(base + ESM_STS(p), HW_RD_REG32(base + ESM_STS(p)) | ESM_BIT(p));
		HW_WR_REG32(base + ESM_PIN_EN_SET(p), HW_RD_REG32(base + ESM_PIN_EN_SET(p)) | ESM_BIT(p));
		HW_WR_REG32(base + ESM_INTR_EN_SET(p), HW_RD_REG32(base + ESM_INTR_EN_SET(p)) | ESM_BIT(p));
	}
	HW_WR_REG32(base + ESM_EN, ESM_EN_KEY);
}

char verdin_speed_grade(void)
{
	uint32_t id = HW_RD_REG32(CTRLMMR_WKUP_JTAG_DEVICE_ID);

	return (char)('A' - 1 + (int)((id & JTAG_DEV_SPEED_MASK) >> JTAG_DEV_SPEED_SHIFT));
}

uint32_t verdin_a53_clock_hz(void)
{
	return (verdin_speed_grade() == 'O') ? 1000000000u : 1250000000u;
}

int32_t verdin_board_init_early(void)
{
	VerdinBoardReport *r = &gVerdinBoard;
	int32_t status = SystemP_SUCCESS;
	uint32_t v, i;

	memset(r, 0, sizeof(*r));
	r->gtc_status = SystemP_FAILURE;
	r->clkout0_status = SystemP_FAILURE;
	r->moci_status = SystemP_FAILURE;
	r->jtag_devid = HW_RD_REG32(CTRLMMR_WKUP_JTAG_DEVICE_ID);
	r->speed_grade = verdin_speed_grade();

	/* U-Boot's ctrl_mmr_unlock() unlocks MCU_CTRL_MMR0 partitions 0-4 and 6
	 * (am62p5_init.c:64-70); the two written here: */
	SOC_controlModuleUnlockMMR(SOC_DOMAIN_ID_MCU, 2u);
	SOC_controlModuleUnlockMMR(SOC_DOMAIN_ID_MCU, 6u);

	/* 1. LFXOSC bypass, SoC 32 kHz from the LFOSC input (verdin-am62p.c:131-142) */
	v = HW_RD_REG32(MCU_CTRL_LFXOSC_CTRL);
	r->lfxosc_before = v;
	v &= ~MCU_CTRL_LFXOSC_32K_DISABLE_VAL;
	v |= MCU_CTRL_LFXOSC_32K_BYPASS_VAL;
	HW_WR_REG32(MCU_CTRL_LFXOSC_CTRL, v);
	HW_WR_REG32(MCU_CTRL_DEVICE_CLKOUT_32K_CTRL, MCU_CTRL_DEVICE_CLKOUT_LFOSC_SELECT_VAL);
	r->lfxosc_after = HW_RD_REG32(MCU_CTRL_LFXOSC_CTRL);
	r->clk32k_after = HW_RD_REG32(MCU_CTRL_DEVICE_CLKOUT_32K_CTRL);
	if ((r->lfxosc_after & (MCU_CTRL_LFXOSC_32K_DISABLE_VAL | MCU_CTRL_LFXOSC_32K_BYPASS_VAL)) !=
	    MCU_CTRL_LFXOSC_32K_BYPASS_VAL) {
		status = SystemP_FAILURE;
	}

	/* 2. ESM: MAIN, then MCU, then the reset routing (am62p5_init.c:235-246) */
	esm_enable(MAIN_ESM0_BASE, gMainEsmPins, sizeof(gMainEsmPins) / sizeof(gMainEsmPins[0]));
	esm_enable(MCU_ESM0_BASE, gMcuEsmPins, sizeof(gMcuEsmPins) / sizeof(gMcuEsmPins[0]));
	r->main_esm_pin_en[0] = HW_RD_REG32(MAIN_ESM0_BASE + ESM_PIN_EN_SET(224u));
	r->mcu_esm_pin_en[0] = HW_RD_REG32(MCU_ESM0_BASE + ESM_PIN_EN_SET(0u));
	r->mcu_esm_pin_en[1] = HW_RD_REG32(MCU_ESM0_BASE + ESM_PIN_EN_SET(85u));
	v = HW_RD_REG32(CTRLMMR_MCU_RST_CTRL);
	r->mcu_rst_ctrl_before = v;
	HW_WR_REG32(CTRLMMR_MCU_RST_CTRL, v & RST_CTRL_ESM_ERROR_RST_EN_Z_MASK);
	r->mcu_rst_ctrl_after = HW_RD_REG32(CTRLMMR_MCU_RST_CTRL);
	if ((r->mcu_rst_ctrl_after & ~RST_CTRL_ESM_ERROR_RST_EN_Z_MASK) != 0u) {
		status = SystemP_FAILURE;
	}

	/* 3. DSS QoS (setup_qos(), arch/arm/mach-k3/common.c:812-818) */
	for (i = 0u; i < 4u; i++) {
		HW_WR_REG32(K3_QOS_REG(K3_DSS_UL_MAIN_0_VBUSM_DMA, i), DSS_QOS_VAL);
		HW_WR_REG32(K3_QOS_REG(K3_DSS_UL_MAIN_1_VBUSM_DMA, i), DSS_QOS_VAL);
	}
	for (i = 0u; i < 4u; i++) {
		r->qos_ok += (HW_RD_REG32(K3_QOS_REG(K3_DSS_UL_MAIN_0_VBUSM_DMA, i)) == DSS_QOS_VAL) ? 1u : 0u;
		r->qos_ok += (HW_RD_REG32(K3_QOS_REG(K3_DSS_UL_MAIN_1_VBUSM_DMA, i)) == DSS_QOS_VAL) ? 1u : 0u;
	}

	/* 4. GTC at 200 MHz from MAIN PLL0 HSDIV6 (k3-am62p5-verdin-r5.dts:27-29:
	 * <&k3_clks 61 0> parent <&k3_clks 61 2>, 200000000). System_init's
	 * GTC_init() has enabled it at whatever rate it had; the A53 Zephyr
	 * images assume 200 MHz (CONFIG_SYS_CLOCK_HW_CYCLES_PER_SEC=200000000,
	 * no runtime update). Stop, re-clock, set CNTFID0, start, as U-Boot's
	 * order (clocks first, then k3_arm64_load writes CNTFID0 and EN). */
	r->gtc_fid_before = HW_RD_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTFID0);
	v = HW_RD_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTCR);
	HW_WR_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTCR, v & ~CSL_GTC_CFG1_CNTCR_EN_MASK);
	r->gtc_status = Sciclient_pmSetModuleClkParent(TISCI_DEV_WKUP_GTC0, TISCI_DEV_WKUP_GTC0_GTC_CLK,
		TISCI_DEV_WKUP_GTC0_GTC_CLK_PARENT_POSTDIV4_16FF_MAIN_0_HSDIVOUT6_CLK, SystemP_WAIT_FOREVER);
	if (r->gtc_status == SystemP_SUCCESS) {
		r->gtc_status = Sciclient_pmSetModuleClkFreq(TISCI_DEV_WKUP_GTC0, TISCI_DEV_WKUP_GTC0_GTC_CLK,
			200000000u, TISCI_MSG_FLAG_AOP, SystemP_WAIT_FOREVER);
	}
	(void)Sciclient_pmGetModuleClkFreq(TISCI_DEV_WKUP_GTC0, TISCI_DEV_WKUP_GTC0_GTC_CLK,
		&r->gtc_hz_after, SystemP_WAIT_FOREVER);
	HW_WR_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTFID0, (uint32_t)r->gtc_hz_after);
	HW_WR_REG32(CSL_WKUP_GTC0_GTC_CFG1_BASE + CSL_GTC_CFG1_CNTCR,
		v | CSL_GTC_CFG1_CNTCR_EN_MASK | CSL_GTC_CFG1_CNTCR_HDBG_MASK);
	if ((r->gtc_status != SystemP_SUCCESS) || (r->gtc_hz_after != 200000000u)) {
		status = SystemP_FAILURE;
	}

	/* 5. BOARD0 CLKOUT0 at 25 MHz from MAIN PLL2 HSDIV1 /10 (same
	 * assigned-clocks: <157 36> parent <157 38>, 25000000). Not needed for
	 * the cluster; a failure is reported, not fatal. */
	r->clkout0_status = Sciclient_pmSetModuleClkParent(TISCI_DEV_BOARD0, TISCI_DEV_BOARD0_CLKOUT0_IN,
		TISCI_DEV_BOARD0_CLKOUT0_IN_PARENT_HSDIV4_16FFT_MAIN_2_HSDIVOUT1_CLK10, SystemP_WAIT_FOREVER);
	if (r->clkout0_status == SystemP_SUCCESS) {
		r->clkout0_status = Sciclient_pmSetModuleClkFreq(TISCI_DEV_BOARD0, TISCI_DEV_BOARD0_CLKOUT0_IN,
			25000000u, TISCI_MSG_FLAG_AOP, SystemP_WAIT_FOREVER);
	}
	(void)Sciclient_pmGetModuleClkFreq(TISCI_DEV_BOARD0, TISCI_DEV_BOARD0_CLKOUT0_IN,
		&r->clkout0_hz, SystemP_WAIT_FOREVER);

	return status;
}

#if defined(CONFIG_I2C_WKUP)
/* only the images with the WKUP_I2C0 instance (stage1) drive the PCAL6408 */
static int32_t pcal_write(I2C_Handle h, uint8_t reg, uint8_t val)
{
	I2C_Transaction t;
	uint8_t buf[2] = { reg, val };

	I2C_Transaction_init(&t);
	t.writeBuf = buf;
	t.writeCount = 2u;
	t.targetAddress = PCAL6408_ADDR;
	return I2C_transfer(h, &t);
}

static int32_t pcal_read(I2C_Handle h, uint8_t reg, uint8_t *val)
{
	I2C_Transaction t;

	I2C_Transaction_init(&t);
	t.writeBuf = &reg;
	t.writeCount = 1u;
	t.readBuf = val;
	t.readCount = 1u;
	t.targetAddress = PCAL6408_ADDR;
	return I2C_transfer(h, &t);
}

int32_t verdin_board_init_i2c(void)
{
	VerdinBoardReport *r = &gVerdinBoard;
	I2C_Handle h = gI2cHandle[CONFIG_I2C_WKUP];
	int32_t s = SystemP_FAILURE;
	uint8_t v = 0u;

	if (h != NULL) {
		/* gpio-hog output-high = pca953x_direction_output(): output value
		 * first, then the pin to output */
		s = pcal_read(h, PCA953X_OUTPUT, &v);
		if (s == SystemP_SUCCESS) {
			s = pcal_write(h, PCA953X_OUTPUT, (uint8_t)(v | MOCI_PIN));
		}
		if (s == SystemP_SUCCESS) {
			s = pcal_read(h, PCA953X_DIRECTION, &v);
		}
		if (s == SystemP_SUCCESS) {
			s = pcal_write(h, PCA953X_DIRECTION, (uint8_t)(v & ~MOCI_PIN));
		}
		if (s == SystemP_SUCCESS) {
			s = pcal_read(h, PCA953X_OUTPUT, &r->pcal_out);
		}
		if (s == SystemP_SUCCESS) {
			s = pcal_read(h, PCA953X_DIRECTION, &r->pcal_cfg);
		}
		if (s == SystemP_SUCCESS) {
			s = pcal_read(h, PCA953X_INPUT, &r->pcal_in);
		}
		if ((s == SystemP_SUCCESS) &&
		    (((r->pcal_out & MOCI_PIN) == 0u) || ((r->pcal_cfg & MOCI_PIN) != 0u) ||
		     ((r->pcal_in & MOCI_PIN) == 0u))) {
			s = SystemP_FAILURE;
		}
	}
	r->moci_status = s;
	return s;
}
#else
int32_t verdin_board_init_i2c(void)
{
	gVerdinBoard.moci_status = SystemP_FAILURE;
	return SystemP_FAILURE;
}
#endif

static const char *ok(int32_t s)
{
	return (s == SystemP_SUCCESS) ? "ok" : "FAILED";
}

void verdin_board_print(void)
{
	const VerdinBoardReport *r = &gVerdinBoard;

	DebugP_log("[VERDIN] JTAG_DEVICE_ID 0x%08x, speed grade %c, A53 at %u Hz\r\n", r->jtag_devid,
		r->speed_grade, verdin_a53_clock_hz());
	DebugP_log("[VERDIN] LFXOSC_CTRL 0x%08x -> 0x%08x, CLKOUT_32K_CTRL 0x%08x\r\n", r->lfxosc_before,
		r->lfxosc_after, r->clk32k_after);
	DebugP_log("[VERDIN] MCU_RST_CTRL 0x%08x -> 0x%08x; ESM PIN_EN main[224..255] 0x%08x "
		"mcu[0..31] 0x%08x mcu[64..95] 0x%08x\r\n", r->mcu_rst_ctrl_before, r->mcu_rst_ctrl_after,
		r->main_esm_pin_en[0], r->mcu_esm_pin_en[0], r->mcu_esm_pin_en[1]);
	DebugP_log("[VERDIN] DSS QoS %u of 8 set\r\n", r->qos_ok);
	DebugP_log("[VERDIN] GTC CNTFID0 %u -> %u Hz (%s)\r\n", r->gtc_fid_before, (uint32_t)r->gtc_hz_after,
		ok(r->gtc_status));
	DebugP_log("[VERDIN] CLKOUT0 %u Hz (%s)\r\n", (uint32_t)r->clkout0_hz, ok(r->clkout0_status));
	DebugP_log("[VERDIN] PCAL6408 out 0x%02x cfg 0x%02x in 0x%02x: CTRL_SLEEP_MOCI# %s\r\n", r->pcal_out,
		r->pcal_cfg, r->pcal_in, (r->moci_status == SystemP_SUCCESS) ? "high" : "FAILED");
}

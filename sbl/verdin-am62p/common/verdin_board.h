/* SPDX-License-Identifier: Apache-2.0
 *
 * Verdin AM62P board duties of the SBL that TI's AM62Px SK SBL does not have.
 * Today Toradex's boot chain does them (U-Boot toradex_ti-u-boot-2024.04,
 * 3eafd228d8e0); in the SBL chain nobody else would:
 *
 *  R5 SPL (WKUP R5F, the core stage1 runs on):
 *   - ESM: MAIN ESM0 pins 224 225 227 241 242 248, MCU ESM0 pins 0 1 2 85,
 *     both enabled, CTRLMMR_MCU_RST_CTRL.MCU_ESM_ERROR_RST_EN_Z cleared
 *     (arch/arm/mach-k3/am62p5_init.c:77-84,235-247, drivers/misc/k3_esm.c,
 *     arch/arm/dts/k3-am62p-main.dtsi:269-275, k3-am62p-mcu.dtsi:17-22);
 *   - DSS QoS: order ID 15 on the four DMA channels of both DSS UL ports
 *     (arch/arm/mach-k3/r5/am62px/am62p_qos_uboot.c, CONFIG_K3_QOS=y in
 *     configs/verdin-am62p_r5_defconfig:11; the SDK's AM62Px QoS table is
 *     empty, source/drivers/qos/v0/soc/am62px/qos_data.h);
 *   - GTC clock: parent MAIN PLL0 HSDIV6 at 200 MHz, and the A53 at the
 *     speed grade's rate (arch/arm/dts/k3-am62p5-verdin-r5.dts:27-29,
 *     am62p5_init.c:111-135, mach/am62p_hardware.h:132-147). The A53 rate is
 *     applied by stage2, which starts the A53 (verdin_a53_clock_hz);
 *   - BOARD0 CLKOUT0 (the Ethernet PHY's 25 MHz) parent HSDIV1 /10 at 25 MHz
 *     (same assigned-clocks).
 *  A53 SPL (configs/verdin-am62p_a53_defconfig: SPL_BOARD_INIT, SPL_GPIO_HOG),
 *  which the SBL chain does not run at all:
 *   - LFXOSC in bypass, the SoC's 32 kHz from the RTC's FOUT
 *     (board/toradex/verdin-am62p/verdin-am62p.c:125-142);
 *   - CTRL_SLEEP_MOCI# high: PCAL6408 at 0x21 on WKUP_I2C0, pin 0, output
 *     high (arch/arm/dts/k3-am62p-verdin.dtsi:93-101,1259-1271,
 *     k3-am62p5-verdin-wifi-dev-u-boot.dtsi:145-154).
 */
#ifndef VERDIN_BOARD_H_
#define VERDIN_BOARD_H_

#include <stdint.h>

typedef struct {
	/* LFXOSC (MCU_CTRL_MMR0 + 0x8038) and CLKOUT_32K_CTRL (+ 0x8058) */
	uint32_t lfxosc_before, lfxosc_after, clk32k_after;
	/* CTRLMMR_MCU_RST_CTRL (0x04518170) */
	uint32_t mcu_rst_ctrl_before, mcu_rst_ctrl_after;
	/* ESM_PIN_EN_SET words of the configured pins, read back */
	uint32_t main_esm_pin_en[2]; /* pins 224..255: word 7 */
	uint32_t mcu_esm_pin_en[2];  /* word 0 (pins 0..31), word 2 (85) */
	/* DSS QoS words read back; the count of the 8 that read 0xF0 */
	uint32_t qos_ok;
	/* GTC: CNTFID0 as System_init left it, the clock after the change */
	uint32_t gtc_fid_before;
	uint64_t gtc_hz_after;
	int32_t  gtc_status;
	int32_t  clkout0_status;
	uint64_t clkout0_hz;
	/* PCAL6408: output, configuration and input port after the change */
	int32_t  moci_status;
	uint8_t  pcal_out, pcal_cfg, pcal_in;
	/* CTRLMMR_WKUP_JTAG_DEVICE_ID and the speed grade letter from it */
	uint32_t jtag_devid;
	char     speed_grade;
} VerdinBoardReport;

extern VerdinBoardReport gVerdinBoard;

/* After Board_init(): MMR unlock, LFXOSC, ESM, QoS, GTC, CLKOUT0. */
int32_t verdin_board_init_early(void);
/* After Drivers_open() (WKUP_I2C0 open): CTRL_SLEEP_MOCI# high, read back. */
int32_t verdin_board_init_i2c(void);
/* The A53 core clock for this part: 1.0 GHz on speed grade O, else 1.25 GHz
 * (U-Boot's k3_get_a53_max_frequency; the board's R5 SPL printed "Changed A53
 * CPU frequency to 1250000000Hz (U grade) in DT", 2026-10-21 UART log). */
uint32_t verdin_a53_clock_hz(void);
char verdin_speed_grade(void);
/* Everything above on the console (DDR probe and stage2's report). */
void verdin_board_print(void);

#endif

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Cadence DSI host + D-PHY TX as integrated on TI K3 (J721E/AM62P), exposed
 * through the Zephyr mipi_dsi API.  Register programming follows Linux
 * drivers/gpu/drm/bridge/cadence/cdns-dsi-core.c, cdns-dsi-j721e.c and
 * drivers/phy/cadence/cdns-dphy.c.  Compile-tested; hardware validation is
 * Phase 2.
 */

#define DT_DRV_COMPAT mcui_cdns_dsi_j721e

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/mipi_dsi.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/logging/log.h>
#include <mcui/display_calc.h>
#include <mcui/tisci_poll.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(cdns_dsi, CONFIG_MCUI_DSI_LOG_LEVEL);

/* ---- DSI controller ---- */
#define IP_CONF                 0x0
#define MCTL_MAIN_DATA_CTL      0x4
#define HOST_EOT_GEN            BIT(17)
#define VID_EN                  BIT(5)
#define IF_VID_SELECT(x)        ((x) << 2)
#define IF_VID_SELECT_MASK      GENMASK(3, 2)
#define IF_VID_MODE             BIT(1)
#define LINK_EN                 BIT(0)
#define MCTL_MAIN_PHY_CTL       0x8
#define CLK_CONTINUOUS          BIT(4)
#define DATA_LANE_EN(x)         BIT((x) - 1)
#define MCTL_MAIN_EN            0xc
#define IF_EN(x)                BIT(13 + (x))
#define DATA_LANE_START(x)      BIT(4 + (x))
#define CLK_LANE_EN             BIT(3)
#define PLL_START               BIT(0)
#define MCTL_DPHY_CFG0          0x10
#define DPHY_C_RSTB             BIT(20)
#define DPHY_D_RSTB(x)          GENMASK(15 + (x), 16)
#define DPHY_PLL_PDN            BIT(10)
#define DPHY_CMN_PDN            BIT(9)
#define DPHY_C_PDN              BIT(8)
#define DPHY_ALL_D_PDN          GENMASK(7, 4)
#define DPHY_PLL_PSO            BIT(1)
#define DPHY_CMN_PSO            BIT(0)
#define MCTL_DPHY_TIMEOUT1      0x14
#define MCTL_DPHY_TIMEOUT2      0x18
#define MCTL_ULPOUT_TIME        0x1c
#define MCTL_MAIN_STS           0x24
#define MCTL_MAIN_STS_CTL       0x130
#define MCTL_MAIN_STS_CLR       0x150
#define DATA_LANE_RDY(l)        BIT(2 + (l))
#define CLK_LANE_RDY            BIT(1)
#define PLL_LOCKED              BIT(0)
#define MCTL_DPHY_ERR_CTL1      0x148
#define CMD_MODE_STS_CTL        0x134
#define DIRECT_CMD_SEND         0x80
#define DIRECT_CMD_MAIN_SETTINGS 0x84
#define CMD_LP_EN               BIT(24)
#define CMD_SIZE(x)             ((x) << 16)
#define CMD_VCHAN_ID(x)         ((x) << 14)
#define CMD_DATATYPE(x)         ((x) << 8)
#define CMD_LONG                BIT(3)
#define DIRECT_CMD_STS          0x88
#define DIRECT_CMD_STS_CTL      0x138
#define DIRECT_CMD_STS_CLR      0x158
#define WRITE_COMPLETED         BIT(1)
#define DIRECT_CMD_WRDATA       0x90
#define DIRECT_CMD_FIFO_RST     0x94
#define DIRECT_CMD_RD_STS_CTL   0x13c
#define VID_MAIN_CTL            0xb0
#define VID_IGNORE_MISS_VSYNC   BIT(31)
#define RECOVERY_MODE_NEXT_HSYNC (0 << 25)
#define REG_BLKEOL_MODE_BLANK   (1 << 23)
#define REG_BLKLINE_MODE_BLANK  (1 << 21)
#define SYNC_PULSE_HORIZONTAL   BIT(20)
#define SYNC_PULSE_ACTIVE       BIT(19)
#define VID_PIXEL_MODE_RGB565   (0 << 14)
#define VID_PIXEL_MODE_RGB888   (3 << 14)
#define VID_DATATYPE(x)         ((x) << 8)
#define VID_VSIZE1              0xb4
#define VID_VSIZE2              0xb8
#define VID_HSIZE1              0xc0
#define VID_HSIZE2              0xc4
#define VID_BLKSIZE1            0xcc
#define VID_BLKSIZE2            0xd0
#define VID_DPHY_TIME           0xdc
#define VID_MODE_STS_CTL        0x140
#define VID_VCA_SETTING2        0xf8
#define TVG_STS_CTL             0x144
#define ID_REG                  0x1fc
/* MIPI_DSI_PACKED_PIXEL_STREAM_24/16: <zephyr/display/mipi_display.h> */

/* ---- TI wrapper ---- */
#define DSI_WRAP_DPI_CONTROL    0x4
#define DSI_WRAP_DPI_0_EN       BIT(0)

/* ---- D-PHY ---- */
#define DPHY_CMN_SSM            0x20
#define DPHY_CMN_SSM_EN         BIT(0)
#define DPHY_CMN_SSM_CAL_WAIT   GENMASK(8, 1)
#define DPHY_CMN_TX_MODE_EN     BIT(9)
#define DPHY_CMN_PWM            0x40
#define DPHY_BAND_CFG           (0xb00 + 0x0)
#define DPHY_TX_J721E_WIZ_PLL_CTRL 0xF04
#define DPHY_TX_J721E_WIZ_STATUS   0xF08
#define DPHY_TX_J721E_WIZ_RST_CTRL 0xF0C
#define DPHY_TX_J721E_WIZ_PSM_FREQ 0xF10
#define WIZ_IPDIV_MASK          GENMASK(4, 0)
#define WIZ_OPDIV_MASK          GENMASK(13, 8)
#define WIZ_FBDIV_MASK          GENMASK(25, 16)
#define WIZ_LANE_RSTB           BIT(31)
#define WIZ_PLL_LOCK            BIT(31)
#define WIZ_O_CMN_READY         BIT(31)

#define DPI_INPUT_ID 1

/* Register bases: physical addresses from the device tree, remapped to
 * device mappings at init on a core with an MMU (the A53).
 */
struct cdns_regs {
	mem_addr_t dsi;
	mem_addr_t wrap;
	mem_addr_t dphy;
	size_t dsi_size, wrap_size, dphy_size;
};

struct cdns_cfg {
	struct cdns_regs *regs;
	const struct device *tisci;
	uint32_t dsi_dev, dphy_dev;
	uint8_t dsi_pclk, dsi_sysclk, dphy_psm, dphy_pllref, dphy_pllref_parent;
	uint32_t pll_ref_hz, sys_clk_hz, psm_clk_hz, pixel_clock_hz;
	uint8_t lanes;
	bool burst;
	bool eot;
};

struct cdns_data {
	bool link_up;
	struct cdns_dsi_cfg cfg;
	struct cdns_dphy_pll pll;
};

static inline void wr(mem_addr_t b, uint32_t o, uint32_t v)
{
	sys_write32(v, b + o);
}
static inline uint32_t rd(mem_addr_t b, uint32_t o)
{
	return sys_read32(b + o);
}

static int poll_mask(mem_addr_t b, uint32_t o, uint32_t mask, uint32_t want, uint32_t us)
{
	for (uint32_t t = 0; t < us; t += 10) {
		if ((rd(b, o) & mask) == want) {
			return 0;
		}
		k_busy_wait(10);
	}
	return -ETIMEDOUT;
}

static int cdns_power(const struct device *dev)
{
	const struct cdns_cfg *c = dev->config;
	int rc;

	if (c->tisci == NULL) {
		LOG_WRN("no TISCI: assuming DSI/DPHY powered and clocked");
		return 0;
	}
	if (!device_is_ready(c->tisci)) {
		return -ENODEV;
	}
	rc = mcui_tisci_device_ensure_on(c->tisci, c->dsi_dev);
	if (rc) {
		LOG_ERR("DSI device %u on failed (%d)", c->dsi_dev, rc);
		return rc;
	}
	rc = mcui_tisci_device_ensure_on(c->tisci, c->dphy_dev);
	if (rc) {
		LOG_ERR("DPHY device %u on failed (%d)", c->dphy_dev, rc);
		return rc;
	}
	/* 25 MHz PLL reference for the D-PHY (Linux assigned-clocks) */
	(void)mcui_tisci_clock_set_parent(c->tisci, c->dphy_dev, c->dphy_pllref,
					    c->dphy_pllref_parent);
	(void)mcui_tisci_clock_set_freq(c->tisci, c->dphy_dev, c->dphy_pllref, c->pll_ref_hz,
					  c->pll_ref_hz, c->pll_ref_hz);
	(void)mcui_tisci_clock_set_state(c->tisci, c->dphy_dev, c->dphy_pllref, true);
	(void)mcui_tisci_clock_set_state(c->tisci, c->dphy_dev, c->dphy_psm, true);
	(void)mcui_tisci_clock_set_state(c->tisci, c->dsi_dev, c->dsi_pclk, true);
	(void)mcui_tisci_clock_set_state(c->tisci, c->dsi_dev, c->dsi_sysclk, true);
	return 0;
}

static uint32_t clock_hz(const struct device *dev, uint32_t dev_id, uint8_t clk, uint32_t dflt)
{
	const struct cdns_cfg *c = dev->config;
	uint64_t hz = 0;

	if (dflt) {
		return dflt;
	}
	if (c->tisci && mcui_tisci_clock_get_freq(c->tisci, dev_id, clk, &hz) == 0 && hz) {
		return (uint32_t)hz;
	}
	return 0;
}

/* Cadence D-PHY TX bring-up (cdns_dphy_power_on + J721E ops) */
static int dphy_power_on(const struct device *dev)
{
	const struct cdns_cfg *c = dev->config;
	struct cdns_data *d = dev->data;
	uint32_t psm_hz = clock_hz(dev, c->dphy_dev, c->dphy_psm, c->psm_clk_hz);
	int rc;

	if (psm_hz == 0) {
		LOG_WRN("PSM clock rate unknown; assuming 25 MHz");
		psm_hz = 25000000;
	}
	rc = cdns_dphy_pll_calc(c->pll_ref_hz, d->cfg.hs_clk_rate, &d->pll);
	if (rc) {
		LOG_ERR("no PLL setting for %llu bit/s", (unsigned long long)d->cfg.hs_clk_rate);
		return rc;
	}
	/* PSM clock divider: MHz */
	wr(c->regs->dphy, DPHY_TX_J721E_WIZ_PSM_FREQ, DIV_ROUND_CLOSEST(psm_hz, 1000000));
	/* PLL configuration */
	wr(c->regs->dphy, DPHY_CMN_PWM, (6) | (0x101 << 10) | (0x8 << 20));
	wr(c->regs->dphy, DPHY_TX_J721E_WIZ_PLL_CTRL,
	   FIELD_PREP(WIZ_IPDIV_MASK, d->pll.ipdiv) | FIELD_PREP(WIZ_OPDIV_MASK, d->pll.opdiv) |
		   FIELD_PREP(WIZ_FBDIV_MASK, d->pll.fbdiv));
	wr(c->regs->dphy, DPHY_TX_J721E_WIZ_RST_CTRL, WIZ_LANE_RSTB);
	/* band */
	wr(c->regs->dphy, DPHY_BAND_CFG, FIELD_PREP(GENMASK(4, 0), d->pll.band) |
					   FIELD_PREP(GENMASK(9, 5), d->pll.band));
	/* start TX state machine */
	uint32_t ssm = rd(c->regs->dphy, DPHY_CMN_SSM);

	wr(c->regs->dphy, DPHY_CMN_SSM, (ssm & DPHY_CMN_SSM_CAL_WAIT) | DPHY_CMN_SSM_EN | DPHY_CMN_TX_MODE_EN);
	if (poll_mask(c->regs->dphy, DPHY_TX_J721E_WIZ_PLL_CTRL, WIZ_PLL_LOCK, WIZ_PLL_LOCK, 1000)) {
		LOG_ERR("DPHY PLL did not lock (ipdiv %u opdiv %u fbdiv %u)", d->pll.ipdiv,
			d->pll.opdiv, d->pll.fbdiv);
		return -ETIMEDOUT;
	}
	if (poll_mask(c->regs->dphy, DPHY_TX_J721E_WIZ_STATUS, WIZ_O_CMN_READY, WIZ_O_CMN_READY, 1000)) {
		LOG_ERR("DPHY O_CMN_READY not asserted");
		return -ETIMEDOUT;
	}
	LOG_INF("DPHY: %llu bit/s per lane, band %d", (unsigned long long)d->pll.hs_clk_rate,
		d->pll.band);
	return 0;
}

static int cdns_attach(const struct device *dev, uint8_t channel, const struct mipi_dsi_device *mdev)
{
	const struct cdns_cfg *c = dev->config;
	struct cdns_data *d = dev->data;
	struct video_mode m = {
		.pixel_clock_hz = c->pixel_clock_hz,
		.hactive = mdev->timings.hactive, .hfp = mdev->timings.hfp,
		.hsync = mdev->timings.hsync, .hbp = mdev->timings.hbp,
		.vactive = mdev->timings.vactive, .vfp = mdev->timings.vfp,
		.vsync = mdev->timings.vsync, .vbp = mdev->timings.vbp,
	};
	uint8_t lanes = mdev->data_lanes ? mdev->data_lanes : c->lanes;
	uint8_t bpp = (mdev->pixfmt == MIPI_DSI_PIXFMT_RGB565) ? 16 : 24;
	bool sync_pulse = !c->burst && !(mdev->mode_flags & MIPI_DSI_MODE_VIDEO_BURST);
	bool eot = c->eot;
	int rc;
	uint32_t v;

	ARG_UNUSED(channel);
	if (d->link_up) {
		return -EBUSY;
	}
	rc = cdns_dsi_calc(&m, bpp, lanes, sync_pulse, eot, &d->cfg);
	if (rc) {
		return rc;
	}

	/* --- wrapper: DPI input enable --- */
	wr(c->regs->wrap, DSI_WRAP_DPI_CONTROL, DSI_WRAP_DPI_0_EN);

	/* --- init_link --- */
	v = 0;
	for (int i = 1; i < lanes; i++) {
		v |= DATA_LANE_EN(i);
	}
	v |= CLK_CONTINUOUS;
	wr(c->regs->dsi, MCTL_MAIN_PHY_CTL, v);
	uint32_t sys_hz = clock_hz(dev, c->dsi_dev, c->dsi_sysclk, c->sys_clk_hz);

	if (sys_hz == 0) {
		LOG_WRN("dsi_sys_clk rate unknown; assuming 200 MHz for ULPOUT");
		sys_hz = 200000000;
	}
	uint32_t ulpout = DIV_ROUND_UP(sys_hz, 1000); /* 1 ms in sysclk cycles */

	wr(c->regs->dsi, MCTL_ULPOUT_TIME, (ulpout << 9) | ulpout);
	wr(c->regs->dsi, MCTL_MAIN_DATA_CTL, LINK_EN);
	v = CLK_LANE_EN | PLL_START;
	for (int i = 0; i < lanes; i++) {
		v |= DATA_LANE_START(i);
	}
	wr(c->regs->dsi, MCTL_MAIN_EN, v);

	/* --- hs_init: PHY down, configure, PLL up, release resets --- */
	wr(c->regs->dsi, MCTL_DPHY_CFG0, DPHY_CMN_PSO | DPHY_PLL_PSO | DPHY_ALL_D_PDN | DPHY_C_PDN |
					    DPHY_CMN_PDN | DPHY_PLL_PDN);
	rc = dphy_power_on(dev);
	if (rc) {
		return rc;
	}
	wr(c->regs->dsi, MCTL_MAIN_STS_CLR, PLL_LOCKED);
	wr(c->regs->dsi, MCTL_DPHY_CFG0, DPHY_CMN_PSO | DPHY_ALL_D_PDN | DPHY_C_PDN | DPHY_CMN_PDN);
	if (poll_mask(c->regs->dsi, MCTL_MAIN_STS, PLL_LOCKED, PLL_LOCKED, 1000)) {
		LOG_WRN("DSI PLL_LOCKED not seen");
	}
	wr(c->regs->dsi, MCTL_DPHY_CFG0, DPHY_CMN_PSO | DPHY_ALL_D_PDN | DPHY_C_PDN | DPHY_CMN_PDN |
					    DPHY_D_RSTB(lanes) | DPHY_C_RSTB);
	v = CLK_LANE_RDY;
	for (int i = 0; i < lanes; i++) {
		v |= DATA_LANE_RDY(i);
	}
	if (poll_mask(c->regs->dsi, MCTL_MAIN_STS, v, v, 500000)) {
		LOG_ERR("clock/data lanes not ready (MCTL_MAIN_STS 0x%08x)", rd(c->regs->dsi, MCTL_MAIN_STS));
		return -ETIMEDOUT;
	}

	/* --- video timings --- */
	wr(c->regs->dsi, VID_HSIZE1, d->cfg.vid_hsize1);
	wr(c->regs->dsi, VID_HSIZE2, d->cfg.vid_hsize2);
	wr(c->regs->dsi, VID_VSIZE1, d->cfg.vid_vsize1);
	wr(c->regs->dsi, VID_VSIZE2, d->cfg.vid_vsize2);
	wr(c->regs->dsi, VID_BLKSIZE2, d->cfg.blksize2);
	wr(c->regs->dsi, VID_BLKSIZE1, d->cfg.blksize1);
	wr(c->regs->dsi, VID_VCA_SETTING2, d->cfg.vca_setting2);
	wr(c->regs->dsi, VID_DPHY_TIME, d->cfg.dphy_time);
	wr(c->regs->dsi, MCTL_DPHY_TIMEOUT1, (d->cfg.hstx_timeout << 4) | d->cfg.clk_div);
	wr(c->regs->dsi, MCTL_DPHY_TIMEOUT2, d->cfg.hstx_timeout);

	v = (bpp == 16) ? (VID_PIXEL_MODE_RGB565 | VID_DATATYPE(MIPI_DSI_PACKED_PIXEL_STREAM_16))
			: (VID_PIXEL_MODE_RGB888 | VID_DATATYPE(MIPI_DSI_PACKED_PIXEL_STREAM_24));
	if (sync_pulse) {
		v |= SYNC_PULSE_ACTIVE | SYNC_PULSE_HORIZONTAL;
	}
	v |= REG_BLKLINE_MODE_BLANK | REG_BLKEOL_MODE_BLANK | RECOVERY_MODE_NEXT_HSYNC |
	     VID_IGNORE_MISS_VSYNC;
	wr(c->regs->dsi, VID_MAIN_CTL, v);

	v = rd(c->regs->dsi, MCTL_MAIN_DATA_CTL) & ~(IF_VID_SELECT_MASK | HOST_EOT_GEN | IF_VID_MODE);
	if (eot) {
		v |= HOST_EOT_GEN;
	}
	v |= IF_VID_MODE | IF_VID_SELECT(DPI_INPUT_ID) | VID_EN;
	wr(c->regs->dsi, MCTL_MAIN_DATA_CTL, v);
	wr(c->regs->dsi, MCTL_MAIN_EN, rd(c->regs->dsi, MCTL_MAIN_EN) | IF_EN(DPI_INPUT_ID));

	d->link_up = true;
	LOG_INF("DSI link up: %u lanes, %s, hact %u B htotal %u B, hs %llu bit/s", lanes,
		sync_pulse ? "sync pulses" : "burst", d->cfg.hact, d->cfg.htotal,
		(unsigned long long)d->cfg.hs_clk_rate);
	return 0;
}

static ssize_t cdns_transfer(const struct device *dev, uint8_t channel, struct mipi_dsi_msg *msg)
{
	const struct cdns_cfg *c = dev->config;
	uint32_t v;

	if (msg->rx_len) {
		return -ENOTSUP; /* reads not implemented */
	}
	size_t tx = msg->tx_len;

	if (tx > 16) {
		return -EMSGSIZE;
	}
	wr(c->regs->dsi, DIRECT_CMD_FIFO_RST, 0);
	v = CMD_SIZE(tx) | CMD_VCHAN_ID(channel) | CMD_DATATYPE(msg->type);
	if (tx > 2) {
		v |= CMD_LONG;
	}
	if (msg->flags & MIPI_DSI_MSG_USE_LPM) {
		v |= CMD_LP_EN;
	}
	wr(c->regs->dsi, DIRECT_CMD_MAIN_SETTINGS, v);
	const uint8_t *p = msg->tx_buf;

	for (size_t i = 0; i < tx; i += 4) {
		uint32_t w = 0;

		for (size_t j = 0; j < 4 && i + j < tx; j++) {
			w |= (uint32_t)p[i + j] << (8 * j);
		}
		wr(c->regs->dsi, DIRECT_CMD_WRDATA, w);
	}
	wr(c->regs->dsi, DIRECT_CMD_STS_CLR, 0xFFFFFFFF);
	wr(c->regs->dsi, DIRECT_CMD_SEND, 0);
	if (poll_mask(c->regs->dsi, DIRECT_CMD_STS, WRITE_COMPLETED, WRITE_COMPLETED, 100000)) {
		return -ETIMEDOUT;
	}
	return (ssize_t)tx;
}

static int cdns_detach(const struct device *dev, uint8_t channel, const struct mipi_dsi_device *mdev)
{
	const struct cdns_cfg *c = dev->config;
	struct cdns_data *d = dev->data;

	ARG_UNUSED(channel);
	ARG_UNUSED(mdev);
	wr(c->regs->dsi, MCTL_MAIN_DATA_CTL, 0);
	wr(c->regs->dsi, MCTL_MAIN_EN, 0);
	wr(c->regs->wrap, DSI_WRAP_DPI_CONTROL, 0);
	d->link_up = false;
	return 0;
}

static DEVICE_API(mipi_dsi, cdns_api) = {
	.attach = cdns_attach,
	.transfer = cdns_transfer,
	.detach = cdns_detach,
};

static mem_addr_t map_io(mem_addr_t phys, size_t size)
{
#ifdef CONFIG_MMU
	mm_reg_t va;

	device_map(&va, phys, size, K_MEM_CACHE_NONE);
	return va;
#else
	ARG_UNUSED(size);
	return phys;
#endif
}

static int cdns_init(const struct device *dev)
{
	const struct cdns_cfg *c = dev->config;
	int rc;

	c->regs->dsi = map_io(c->regs->dsi, c->regs->dsi_size);
	c->regs->wrap = map_io(c->regs->wrap, c->regs->wrap_size);
	c->regs->dphy = map_io(c->regs->dphy, c->regs->dphy_size);
	rc = cdns_power(dev);

	if (rc) {
		return rc;
	}
	uint32_t id = rd(c->regs->dsi, ID_REG);

	LOG_INF("Cadence DSI id 0x%08x (vendor 0x%x product 0x%x rev %u.%u), IP_CONF 0x%08x", id,
		id >> 20, (id >> 12) & 0xff, (id >> 4) & 0xf, id & 0xf, rd(c->regs->dsi, IP_CONF));
	/* quiesce everything (cdns_dsi_drm_probe) */
	wr(c->regs->dsi, MCTL_MAIN_DATA_CTL, 0);
	wr(c->regs->dsi, MCTL_MAIN_EN, 0);
	wr(c->regs->dsi, MCTL_MAIN_PHY_CTL, 0);
	wr(c->regs->dsi, MCTL_MAIN_STS_CTL, 0);
	wr(c->regs->dsi, MCTL_DPHY_ERR_CTL1, 0);
	wr(c->regs->dsi, CMD_MODE_STS_CTL, 0);
	wr(c->regs->dsi, DIRECT_CMD_STS_CTL, 0);
	wr(c->regs->dsi, DIRECT_CMD_RD_STS_CTL, 0);
	wr(c->regs->dsi, VID_MODE_STS_CTL, 0);
	wr(c->regs->dsi, TVG_STS_CTL, 0);
	return 0;
}

#define CDNS_DEFINE(inst)                                                                          \
	static struct cdns_regs cdns_regs_##inst = {                                               \
		.dsi = DT_INST_REG_ADDR_BY_NAME(inst, dsi),                                        \
		.wrap = DT_INST_REG_ADDR_BY_NAME(inst, wrap),                                      \
		.dphy = DT_INST_REG_ADDR_BY_NAME(inst, dphy),                                      \
		.dsi_size = DT_INST_REG_SIZE_BY_NAME(inst, dsi),                                   \
		.wrap_size = DT_INST_REG_SIZE_BY_NAME(inst, wrap),                                 \
		.dphy_size = DT_INST_REG_SIZE_BY_NAME(inst, dphy),                                 \
	};                                                                                         \
	static const struct cdns_cfg cdns_cfg_##inst = {                                           \
		.regs = &cdns_regs_##inst,                                                         \
		.tisci = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, tisci)),                      \
		.dsi_dev = DT_INST_PROP(inst, tisci_dsi_device_id),                                \
		.dphy_dev = DT_INST_PROP(inst, tisci_dphy_device_id),                              \
		.dsi_pclk = DT_INST_PROP(inst, tisci_dsi_pclk_id),                                 \
		.dsi_sysclk = DT_INST_PROP(inst, tisci_dsi_sysclk_id),                             \
		.dphy_psm = DT_INST_PROP(inst, tisci_dphy_psm_clk_id),                             \
		.dphy_pllref = DT_INST_PROP(inst, tisci_dphy_pllref_clk_id),                       \
		.dphy_pllref_parent = DT_INST_PROP(inst, tisci_dphy_pllref_parent),                \
		.pll_ref_hz = DT_INST_PROP(inst, pll_ref_hz),                                      \
		.sys_clk_hz = DT_INST_PROP(inst, sys_clk_hz),                                      \
		.psm_clk_hz = DT_INST_PROP(inst, psm_clk_hz),                                      \
		.pixel_clock_hz = DT_INST_PROP(inst, pixel_clock_hz),                              \
		.lanes = DT_INST_PROP(inst, data_lanes),                                           \
		.burst = DT_INST_PROP(inst, burst_mode),                                           \
		.eot = DT_INST_PROP(inst, eot_packet),                                             \
	};                                                                                         \
	static struct cdns_data cdns_data_##inst;                                                  \
	DEVICE_DT_INST_DEFINE(inst, cdns_init, NULL, &cdns_data_##inst, &cdns_cfg_##inst,           \
			      POST_KERNEL, CONFIG_MCUI_DSI_CDNS_J721E_INIT_PRIORITY, &cdns_api);

DT_INST_FOREACH_STATUS_OKAY(CDNS_DEFINE)

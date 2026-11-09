/* SPDX-License-Identifier: Apache-2.0 */

#include <mcui/display_calc.h>
#include <errno.h>
#include <string.h>

#define DIV_ROUND_UP_U(a, b) (((a) + (b) - 1) / (b))
#define BIT_(n) (1U << (n))

/* ---------- DSS VP ---------- */

void dss_vp_regs_from_mode(const struct video_mode *m, struct dss_vp_regs *r)
{
	/* DISPC_VP_TIMING_H: sync pulse [7:0]-1, front porch [19:8]-1, back porch [31:20]-1 */
	r->timing_h = ((m->hsync - 1) & 0xFF) | (((m->hfp - 1) & 0xFFF) << 8) |
		      (((m->hbp - 1) & 0xFFF) << 20);
	/* DISPC_VP_TIMING_V: sync pulse [7:0]-1, front porch [19:8], back porch [31:20] */
	r->timing_v = ((m->vsync - 1) & 0xFF) | ((m->vfp & 0xFFF) << 8) | ((m->vbp & 0xFFF) << 20);
	/* DISPC_VP_POL_FREQ: ALIGN(18)=1 ONOFF(17)=1 RF(16) IEO(15) IPC(14) IHS(13) IVS(12) */
	uint32_t pol = BIT_(18) | BIT_(17);

	pol |= BIT_(16);                        /* rf: syncs driven on the pixel clock rising edge */
	if (m->de_active_low) {
		pol |= BIT_(15);
	}
	if (m->pixclk_negedge) {
		pol |= BIT_(14);
	}
	if (m->hsync_active_low) {
		pol |= BIT_(13);
	}
	if (m->vsync_active_low) {
		pol |= BIT_(12);
	}
	r->pol_freq = pol;
	r->size_screen = ((m->hactive - 1) & 0xFFF) | (((m->vactive - 1) & 0xFFF) << 16);
}

/* ---------- Cadence DSI ---------- */

#define DSI_HBP_FRAME_PULSE_OVERHEAD   12
#define DSI_HBP_FRAME_EVENT_OVERHEAD   16
#define DSI_HSA_FRAME_OVERHEAD         14
#define DSI_HFP_FRAME_OVERHEAD         6
#define DSI_HSS_VSS_VSE_FRAME_OVERHEAD 4
#define DSI_BLANKING_FRAME_OVERHEAD    6
#define DSI_NULL_FRAME_OVERHEAD        6
#define DSI_EOT_PKT_SIZE               4
#define HSTX_TIMEOUT_MAX               0x3FFFF
#define CLK_DIV_MAX                    0xF

static uint32_t dpi_to_dsi(uint32_t dpi, uint32_t bpp, uint32_t overhead)
{
	uint32_t t = DIV_ROUND_UP_U(dpi * bpp, 8);

	return t < overhead ? 0 : t - overhead;
}

int cdns_dsi_calc(const struct video_mode *m, uint8_t bpp, uint8_t lanes, bool sync_pulse,
		  bool eot_packet, struct cdns_dsi_cfg *o)
{
	if (lanes == 0 || lanes > 4 || m->pixel_clock_hz == 0) {
		return -EINVAL;
	}
	memset(o, 0, sizeof(*o));
	if (sync_pulse) {
		o->hbp = dpi_to_dsi(m->hbp, bpp, DSI_HBP_FRAME_PULSE_OVERHEAD);
		o->hsa = dpi_to_dsi(m->hsync, bpp, DSI_HSA_FRAME_OVERHEAD);
	} else {
		o->hbp = dpi_to_dsi(m->hbp + m->hsync, bpp, DSI_HBP_FRAME_EVENT_OVERHEAD);
		o->hsa = 0;
	}
	o->hact = dpi_to_dsi(m->hactive, bpp, 0);
	o->hfp = dpi_to_dsi(m->hfp, bpp, DSI_HFP_FRAME_OVERHEAD);
	o->htotal = o->hact + o->hfp + DSI_HFP_FRAME_OVERHEAD;
	if (sync_pulse) {
		o->htotal += o->hbp + DSI_HBP_FRAME_PULSE_OVERHEAD;
		o->htotal += o->hsa + DSI_HSA_FRAME_OVERHEAD;
	} else {
		o->htotal += o->hbp + DSI_HBP_FRAME_EVENT_OVERHEAD;
	}

	o->vid_hsize1 = (o->hbp << 16) | o->hsa;
	o->vid_hsize2 = (o->hfp << 16) | o->hact;
	/* VBP_LEN(vtotal - vsync_end - 1) | VFP_LEN(vsync_start - vdisplay) | VSA_LEN(vsync + 1) */
	o->vid_vsize1 = ((m->vbp - 1) << 6) | (m->vfp << 12) | (m->vsync + 1);
	o->vid_vsize2 = m->vactive;

	uint32_t tmp = o->htotal - (o->hsa + DSI_BLANKING_FRAME_OVERHEAD + DSI_HSA_FRAME_OVERHEAD);

	o->blksize2 = tmp;
	if (sync_pulse) {
		o->vca_setting2 = (tmp - DSI_NULL_FRAME_OVERHEAD) << 16;
	}
	tmp = o->htotal - (DSI_HSS_VSS_VSE_FRAME_OVERHEAD + DSI_BLANKING_FRAME_OVERHEAD);
	o->blksize1 = tmp;
	if (!sync_pulse) {
		o->vca_setting2 = (tmp - DSI_NULL_FRAME_OVERHEAD) << 16;
	}

	tmp = DIV_ROUND_UP_U(o->htotal, lanes) - DIV_ROUND_UP_U(o->hsa, lanes);
	if (eot_packet) {
		tmp -= DIV_ROUND_UP_U(DSI_EOT_PKT_SIZE, lanes);
	}
	uint32_t reg_wakeup = o->htotal / lanes / 10;

	o->dphy_time = (reg_wakeup << 17) | tmp;

	/* hs clock per lane: pixel clock * bpp / lanes (phy_mipi_dphy_get_default_config) */
	o->hs_clk_rate = ((uint64_t)m->pixel_clock_hz * bpp) / lanes;

	/* HSTX/LPRX timeouts >= one frame, in TX byte clocks */
	uint64_t tx_byte_period_ns = (1000000000ULL * 8) / o->hs_clk_rate;
	uint32_t htotal_px = m->hactive + m->hfp + m->hsync + m->hbp;
	uint32_t vtotal = m->vactive + m->vfp + m->vsync + m->vbp;
	uint64_t frame_ns = (1000000000ULL * htotal_px * vtotal) / m->pixel_clock_hz;
	uint64_t t = frame_ns / tx_byte_period_ns;
	uint32_t div;

	for (div = 0; div <= CLK_DIV_MAX; div++) {
		if (t <= HSTX_TIMEOUT_MAX) {
			break;
		}
		t >>= 1;
	}
	if (t > HSTX_TIMEOUT_MAX) {
		t = HSTX_TIMEOUT_MAX;
	}
	o->hstx_timeout = (uint32_t)t;
	o->clk_div = div;
	return 0;
}

/* ---------- Cadence D-PHY PLL ---------- */

static const unsigned int tx_bands[] = {80, 100, 120, 160, 200, 240, 320, 390, 450, 510, 560,
					640, 690, 770, 870, 950, 1000, 1200, 1400, 1600, 1800,
					2000, 2200, 2500};

int cdns_dphy_pll_calc(uint64_t pll_ref_hz, uint64_t hs_clk_rate, struct cdns_dphy_pll *o)
{
	memset(o, 0, sizeof(*o));
	if (pll_ref_hz < 9600000 || pll_ref_hz >= 150000000) {
		return -EINVAL;
	} else if (pll_ref_hz < 19200000) {
		o->ipdiv = 1;
	} else if (pll_ref_hz < 38400000) {
		o->ipdiv = 2;
	} else if (pll_ref_hz < 76800000) {
		o->ipdiv = 4;
	} else {
		o->ipdiv = 8;
	}
	if (hs_clk_rate > 2500000000ULL || hs_clk_rate < 80000000ULL) {
		return -EINVAL;
	} else if (hs_clk_rate >= 1250000000ULL) {
		o->opdiv = 1;
	} else if (hs_clk_rate >= 630000000ULL) {
		o->opdiv = 2;
	} else if (hs_clk_rate >= 320000000ULL) {
		o->opdiv = 4;
	} else if (hs_clk_rate >= 160000000ULL) {
		o->opdiv = 8;
	} else {
		o->opdiv = 16;
	}
	uint64_t num = hs_clk_rate * 2 * o->opdiv * o->ipdiv;

	o->fbdiv = (uint16_t)((num + pll_ref_hz - 1) / pll_ref_hz);
	o->hs_clk_rate = (pll_ref_hz * o->fbdiv) / (2 * o->opdiv * o->ipdiv);

	unsigned int rate_mhz = (unsigned int)(o->hs_clk_rate / 1000000ULL);

	o->band = -1;
	for (unsigned int i = 0; i + 1 < sizeof(tx_bands) / sizeof(tx_bands[0]); i++) {
		if (rate_mhz >= tx_bands[i] && rate_mhz < tx_bands[i + 1]) {
			o->band = (int)i;
			break;
		}
	}
	return o->band < 0 ? -ENOTSUP : 0;
}

/* ---------- SN65DSI83 ---------- */

int sn65dsi83_regs_from_mode(const struct video_mode *m, uint8_t bpp, uint8_t lanes,
			     bool format_24bpp, bool jeida, struct sn65dsi83_regs *o)
{
	uint32_t clk_khz = m->pixel_clock_hz / 1000;

	if (clk_khz < 25000 || clk_khz > 154000 || lanes == 0 || lanes > 4) {
		return -EINVAL;
	}
	memset(o, 0, sizeof(*o));
	o->lvds_clk_range = (uint8_t)((clk_khz - 12500) / 25000);
	uint32_t dsi_khz = clk_khz * bpp / lanes / 2;

	if (dsi_khz < 40000) {
		dsi_khz = 40000;
	} else if (dsi_khz > 500000) {
		dsi_khz = 500000;
	}
	o->dsi_clk_range = (uint8_t)(dsi_khz / 5000);
	o->dsi_clk_div = (uint8_t)(bpp / lanes / 2 - 1);
	/* REG_DSI_LANE: single channel mode (bit5), CHA lanes = ~(lanes-1) & 3 << 3, CHB = 3 << 1 */
	o->dsi_lane_reg = BIT_(5) | (((~(lanes - 1)) & 0x3) << 3) | (3 << 1);

	uint8_t fmt = 0;

	if (m->hsync_active_low) {
		fmt |= BIT_(6);
	}
	if (m->vsync_active_low) {
		fmt |= BIT_(5);
	}
	if (m->de_active_low) {
		fmt |= BIT_(7);
	}
	if (format_24bpp) {
		fmt |= BIT_(3); /* CHA 24bpp */
	}
	if (jeida) {
		fmt |= BIT_(1); /* CHA format 1 (JEIDA) */
	}
	fmt |= BIT_(4); /* single link: LVDS_LINK_CFG = A only */
	o->lvds_fmt = fmt;

	o->active_line_len = m->hactive;
	o->vertical_size = m->vactive;
	o->sync_delay = 32 + 1;
	o->hsync_width = m->hsync;
	o->vsync_width = m->vsync;
	o->hbp = (uint8_t)m->hbp;
	o->vbp = (uint8_t)m->vbp;
	o->hfp = (uint8_t)m->hfp;
	o->vfp = (uint8_t)m->vfp;
	return 0;
}

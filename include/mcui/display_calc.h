/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Pure register-value calculations for the AM62P display path:
 * DSS video port, Cadence DSI video timings, Cadence D-PHY PLL and the
 * TI SN65DSI83 DSI-to-LVDS bridge.  No hardware access, so every formula
 * can be unit-tested on the host against the Linux driver arithmetic it was
 * derived from (tidss, cdns-dsi, cdns-dphy, ti-sn65dsi83).
 */
#ifndef MCUI_DISPLAY_CALC_H_
#define MCUI_DISPLAY_CALC_H_

#include <stdint.h>
#include <stdbool.h>

struct video_mode {
	uint32_t pixel_clock_hz;
	uint16_t hactive, hfp, hsync, hbp;
	uint16_t vactive, vfp, vsync, vbp;
	bool hsync_active_low;
	bool vsync_active_low;
	bool de_active_low;
	bool pixclk_negedge;
};

/* ---- DSS7 video port (tidss dispc_vp_prepare) ---- */
struct dss_vp_regs {
	uint32_t timing_h;
	uint32_t timing_v;
	uint32_t pol_freq;
	uint32_t size_screen;
};
void dss_vp_regs_from_mode(const struct video_mode *m, struct dss_vp_regs *r);

/* ---- Cadence DSI (cdns_dsi_mode2cfg / pre_enable) ---- */
struct cdns_dsi_cfg {
	uint32_t hfp, hsa, hbp, hact, htotal;      /* bytes */
	uint32_t vid_hsize1, vid_hsize2, vid_vsize1, vid_vsize2;
	uint32_t blksize1, blksize2, vca_setting2;
	uint32_t dphy_time;                        /* VID_DPHY_TIME */
	uint32_t hstx_timeout, clk_div;            /* MCTL_DPHY_TIMEOUT1 fields */
	uint64_t hs_clk_rate;                      /* per lane, bit/s */
};
int cdns_dsi_calc(const struct video_mode *m, uint8_t bpp, uint8_t lanes, bool sync_pulse,
		  bool eot_packet, struct cdns_dsi_cfg *out);

/* ---- Cadence D-PHY TX PLL (cdns_dphy_get_pll_cfg, J721E WIZ variant) ---- */
struct cdns_dphy_pll {
	uint8_t ipdiv;
	uint8_t opdiv;
	uint16_t fbdiv;
	uint64_t hs_clk_rate;   /* actual, after rounding */
	int band;               /* tx_bands index */
};
int cdns_dphy_pll_calc(uint64_t pll_ref_hz, uint64_t hs_clk_rate, struct cdns_dphy_pll *out);

/* ---- TI SN65DSI83 (ti-sn65dsi83 atomic_pre_enable) ---- */
struct sn65dsi83_regs {
	uint8_t lvds_clk_range;   /* REG 0x0a bits 3:1 */
	uint8_t dsi_clk_range;    /* REG 0x12 */
	uint8_t dsi_clk_div;      /* REG 0x0b bits 7:3 */
	uint8_t lvds_fmt;         /* REG 0x18 */
	uint16_t active_line_len; /* 0x20/0x21 */
	uint16_t vertical_size;   /* 0x24/0x25 */
	uint16_t sync_delay;      /* 0x28/0x29 */
	uint16_t hsync_width;     /* 0x2c/0x2d */
	uint16_t vsync_width;     /* 0x30/0x31 */
	uint8_t hbp, vbp, hfp, vfp; /* 0x34, 0x36, 0x38, 0x3a */
	uint8_t dsi_lane_reg;     /* REG 0x10 */
};
int sn65dsi83_regs_from_mode(const struct video_mode *m, uint8_t bpp, uint8_t lanes,
			     bool format_24bpp, bool jeida, struct sn65dsi83_regs *out);

#endif

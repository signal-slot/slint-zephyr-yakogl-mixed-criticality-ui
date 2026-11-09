/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Register-value calculations for the Riverdi RVT70HSDNWCA0 (1024x600) on
 * the AM62P DSS1 -> Cadence DSI -> SN65DSI83 path, checked against the
 * arithmetic of the Linux drivers they mirror.
 */
#include <zephyr/ztest.h>
#include <mcui/display_calc.h>

/* Toradex display-rvt70hslnwca0 typical timings */
static const struct video_mode rvt70 = {
	.pixel_clock_hz = 51200000,
	.hactive = 1024, .hfp = 160, .hsync = 5, .hbp = 160,
	.vactive = 600, .vfp = 12, .vsync = 10, .vbp = 23,
	.hsync_active_low = true, .vsync_active_low = true,
	.de_active_low = false, .pixclk_negedge = false,
};

ZTEST(display_calc, test_dss_vp_timing)
{
	struct dss_vp_regs r;

	dss_vp_regs_from_mode(&rvt70, &r);
	/* hsw-1=4, hfp-1=159, hbp-1=159 */
	zassert_equal(r.timing_h, 4 | (159 << 8) | (159u << 20));
	/* vsw-1=9, vfp=12, vbp=23 */
	zassert_equal(r.timing_v, 9 | (12 << 8) | (23u << 20));
	zassert_equal(r.size_screen, 1023 | (599u << 16));
	/* ALIGN|ONOFF|RF|IHS|IVS */
	zassert_equal(r.pol_freq, (1u << 18) | (1u << 17) | (1u << 16) | (1u << 13) | (1u << 12));
}

ZTEST(display_calc, test_cdns_dsi_burst_rgb888_4lanes)
{
	struct cdns_dsi_cfg c;

	zassert_equal(cdns_dsi_calc(&rvt70, 24, 4, false, false, &c), 0);
	zassert_equal(c.hact, 1024 * 3);
	zassert_equal(c.hfp, 160 * 3 - 6);
	zassert_equal(c.hbp, (160 + 5) * 3 - 16);
	zassert_equal(c.hsa, 0);
	zassert_equal(c.htotal, c.hact + c.hfp + 6 + c.hbp + 16);
	zassert_equal(c.vid_vsize2, 600);
	zassert_equal(c.vid_vsize1, (22u << 6) | (12u << 12) | 11u);
	zassert_equal(c.hs_clk_rate, 51200000ULL * 24 / 4); /* 307.2 Mbit/s per lane */
	zassert_true(c.hstx_timeout > 0 && c.hstx_timeout <= 0x3FFFF);
	zassert_equal(c.blksize1, c.htotal - 10);
	zassert_equal(c.vca_setting2, (c.htotal - 16) << 16);
}

ZTEST(display_calc, test_cdns_dphy_pll_25mhz_ref)
{
	struct cdns_dphy_pll p;

	zassert_equal(cdns_dphy_pll_calc(25000000, 307200000, &p), 0);
	zassert_equal(p.ipdiv, 2);   /* 19.2 MHz <= ref < 38.4 MHz */
	zassert_equal(p.opdiv, 8);   /* 160 Mbit/s <= rate < 320 Mbit/s */
	/* fbdiv = ceil(307.2e6 * 2 * 8 * 2 / 25e6) = 394 */
	zassert_equal(p.fbdiv, 394);
	zassert_equal(p.hs_clk_rate, 25000000ULL * 394 / 32); /* 307.8125 MHz */
	zassert_equal(p.band, 5);    /* 240..320 MHz */
	zassert_equal(cdns_dphy_pll_calc(25000000, 50000000, &p), -EINVAL);
}

ZTEST(display_calc, test_sn65dsi83_ranges)
{
	struct sn65dsi83_regs r;

	zassert_equal(sn65dsi83_regs_from_mode(&rvt70, 24, 4, true, false, &r), 0);
	zassert_equal(r.lvds_clk_range, 1);       /* 37.5..62.5 MHz */
	zassert_equal(r.dsi_clk_range, 30);       /* 153.6 MHz / 5 MHz */
	zassert_equal(r.dsi_clk_div, 2);          /* 24/4/2 - 1 */
	zassert_equal(r.dsi_lane_reg, (1u << 5) | (0u << 3) | (3u << 1));
	/* HS_NEG | VS_NEG | CHA_24BPP | LINK_CFG(A only) */
	zassert_equal(r.lvds_fmt, (1u << 6) | (1u << 5) | (1u << 3) | (1u << 4));
	zassert_equal(r.active_line_len, 1024);
	zassert_equal(r.vertical_size, 600);
	zassert_equal(r.sync_delay, 33);
	zassert_equal(r.hsync_width, 5);
	zassert_equal(r.vsync_width, 10);
	zassert_equal(r.hbp, 160);
	zassert_equal(r.vfp, 12);
	struct video_mode slow = rvt70;

	slow.pixel_clock_hz = 20000000;
	zassert_equal(sn65dsi83_regs_from_mode(&slow, 24, 4, true, false, &r), -EINVAL);
}

ZTEST_SUITE(display_calc, NULL, NULL, NULL, NULL, NULL);

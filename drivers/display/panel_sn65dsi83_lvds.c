/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * TI SN65DSI83 DSI-to-LVDS bridge + LVDS panel.  Sequence after Linux
 * drivers/gpu/drm/bridge/ti-sn65dsi83.c: enable, program CSRs while the DSI
 * clock lane is in HS, enable the PLL, soft reset, then the DSS starts video.
 */

#define DT_DRV_COMPAT mcui_sn65dsi83_lvds_panel

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/i2c.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/drivers/mipi_dsi.h>
#include <zephyr/logging/log.h>
#include <mcui/display_calc.h>
#include <errno.h>

LOG_MODULE_REGISTER(sn65dsi83, CONFIG_MCUI_PANEL_LOG_LEVEL);

#define REG_ID0                  0x00
#define REG_RC_RESET             0x09
#define REG_RC_LVDS_PLL          0x0a
#define REG_RC_LVDS_PLL_EN_STAT  BIT(7)
#define REG_RC_LVDS_PLL_HS_SRC   BIT(0)
#define REG_RC_DSI_CLK           0x0b
#define REG_RC_PLL_EN            0x0d
#define REG_DSI_LANE             0x10
#define REG_DSI_EQ               0x11
#define REG_DSI_CLK              0x12
#define REG_LVDS_FMT             0x18
#define REG_LVDS_VCOM            0x19
#define REG_LVDS_LANE            0x1a
#define REG_LVDS_CM              0x1b
#define REG_VID_CHA_ACTIVE_LINE_LENGTH_LOW  0x20
#define REG_VID_CHA_VERTICAL_DISPLAY_SIZE_LOW 0x24
#define REG_VID_CHA_SYNC_DELAY_LOW  0x28
#define REG_VID_CHA_HSYNC_PULSE_WIDTH_LOW 0x2c
#define REG_VID_CHA_VSYNC_PULSE_WIDTH_LOW 0x30
#define REG_VID_CHA_HORIZONTAL_BACK_PORCH 0x34
#define REG_VID_CHA_VERTICAL_BACK_PORCH   0x36
#define REG_VID_CHA_HORIZONTAL_FRONT_PORCH 0x38
#define REG_VID_CHA_VERTICAL_FRONT_PORCH  0x3a
#define REG_VID_CHA_TEST_PATTERN 0x3c
#define REG_IRQ_STAT             0xe5

struct panel_cfg {
	struct i2c_dt_spec i2c;
	struct gpio_dt_spec enable;
	struct gpio_dt_spec reset;     /* display-board global reset (active low) */
	struct gpio_dt_spec backlight;
	const struct device *dsi;
	struct video_mode mode;
	uint8_t lanes;
	bool lvds_24bpp;
	bool lvds_jeida;
};

struct panel_data {
	bool on;
	uint8_t last_status;
};

static int w8(const struct panel_cfg *c, uint8_t reg, uint8_t val)
{
	return i2c_reg_write_byte_dt(&c->i2c, reg, val);
}

static int w16(const struct panel_cfg *c, uint8_t reg, uint16_t val)
{
	uint8_t buf[3] = {reg, val & 0xff, val >> 8};

	return i2c_write_dt(&c->i2c, buf, sizeof(buf));
}

static int panel_enable(const struct device *dev)
{
	const struct panel_cfg *c = dev->config;
	struct panel_data *d = dev->data;
	struct sn65dsi83_regs r;
	struct mipi_dsi_device mdev = {
		.data_lanes = c->lanes,
		.pixfmt = MIPI_DSI_PIXFMT_RGB888,
		.mode_flags = MIPI_DSI_MODE_VIDEO | MIPI_DSI_MODE_VIDEO_BURST,
		.timings = {
			.hactive = c->mode.hactive, .hfp = c->mode.hfp, .hbp = c->mode.hbp,
			.hsync = c->mode.hsync, .vactive = c->mode.vactive, .vfp = c->mode.vfp,
			.vbp = c->mode.vbp, .vsync = c->mode.vsync,
		},
	};
	int rc;

	rc = sn65dsi83_regs_from_mode(&c->mode, 24, c->lanes, c->lvds_24bpp, c->lvds_jeida, &r);
	if (rc) {
		LOG_ERR("mode not supported by the bridge (%d)", rc);
		return rc;
	}
	if (c->reset.port) {
		gpio_pin_set_dt(&c->reset, 0); /* release the display-board reset */
	}
	if (c->enable.port) {
		gpio_pin_set_dt(&c->enable, 1);
	}
	/* The bridge sits on the display board behind its own power sequencing
	 * (Riverdi DSI panel): give it time after EN/PWR_DN# and retry the ID read.
	 */
	uint8_t id[9];
	int tries;

	/*
	 * Polled every 2 ms for up to a second, from the first moment: the
	 * data sheet's t_en is 1 ms, and a fixed 50 ms before the first read
	 * (then 50 ms steps) was what the panel's first picture waited for
	 * (power-on boot, 2026-11-08: "after 50 ms" on the first try).
	 */
	for (tries = 0; tries < 500; tries++) {
		if (i2c_burst_read_dt(&c->i2c, REG_ID0, id, sizeof(id)) == 0) {
			break;
		}
		k_sleep(K_MSEC(2));
	}
	if (tries == 500) {
		LOG_ERR("bridge not answering on I2C 0x%02x", c->i2c.addr);
		return -EIO;
	}
	LOG_INF("bridge id: %02x %02x %02x %02x %02x %02x %02x %02x %02x (after %d ms)", id[0], id[1],
		id[2], id[3], id[4], id[5], id[6], id[7], id[8], tries * 2);

	/* DSI link (clock lane HS, no video yet) */
	rc = mipi_dsi_attach(c->dsi, 0, &mdev);
	if (rc) {
		LOG_ERR("DSI attach failed (%d)", rc);
		return rc;
	}

	/* CSR programming while DSI clock is in HS (sn65dsi83_atomic_pre_enable) */
	rc = w8(c, REG_RC_RESET, 0x00);
	rc |= w8(c, REG_RC_PLL_EN, 0x00);
	rc |= w8(c, REG_RC_LVDS_PLL, (r.lvds_clk_range << 1) | REG_RC_LVDS_PLL_HS_SRC);
	rc |= w8(c, REG_DSI_CLK, r.dsi_clk_range);
	rc |= w8(c, REG_RC_DSI_CLK, r.dsi_clk_div << 3);
	rc |= w8(c, REG_DSI_LANE, r.dsi_lane_reg);
	rc |= w8(c, REG_DSI_EQ, 0x00);
	rc |= w8(c, REG_LVDS_FMT, r.lvds_fmt);
	rc |= w8(c, REG_LVDS_VCOM, (1 << 2) | 1); /* VOD swing setting 1 on both channels */
	rc |= w8(c, REG_LVDS_LANE, 0x00);
	rc |= w8(c, REG_LVDS_CM, 0x00);
	rc |= w16(c, REG_VID_CHA_ACTIVE_LINE_LENGTH_LOW, r.active_line_len);
	rc |= w16(c, REG_VID_CHA_VERTICAL_DISPLAY_SIZE_LOW, r.vertical_size);
	rc |= w16(c, REG_VID_CHA_SYNC_DELAY_LOW, r.sync_delay);
	rc |= w16(c, REG_VID_CHA_HSYNC_PULSE_WIDTH_LOW, r.hsync_width);
	rc |= w16(c, REG_VID_CHA_VSYNC_PULSE_WIDTH_LOW, r.vsync_width);
	rc |= w8(c, REG_VID_CHA_HORIZONTAL_BACK_PORCH, r.hbp);
	rc |= w8(c, REG_VID_CHA_VERTICAL_BACK_PORCH, r.vbp);
	rc |= w8(c, REG_VID_CHA_HORIZONTAL_FRONT_PORCH, r.hfp);
	rc |= w8(c, REG_VID_CHA_VERTICAL_FRONT_PORCH, r.vfp);
	rc |= w8(c, REG_VID_CHA_TEST_PATTERN, 0x00);
	if (rc) {
		LOG_ERR("I2C write failed");
		return -EIO;
	}
	/* PLL enable, wait for lock */
	w8(c, REG_RC_PLL_EN, 0x01);
	k_sleep(K_MSEC(3));
	uint8_t pll = 0;

	for (int i = 0; i < 100; i++) {
		i2c_reg_read_byte_dt(&c->i2c, REG_RC_LVDS_PLL, &pll);
		if (pll & REG_RC_LVDS_PLL_EN_STAT) {
			break;
		}
		k_sleep(K_MSEC(1));
	}
	if (!(pll & REG_RC_LVDS_PLL_EN_STAT)) {
		LOG_ERR("LVDS PLL did not lock (0x0a = 0x%02x)", pll);
		w8(c, REG_RC_PLL_EN, 0x00);
		return -ETIMEDOUT;
	}
	/* soft reset applies the CSRs */
	w8(c, REG_RC_RESET, 0x01);
	k_sleep(K_MSEC(10));

	uint8_t st = 0;

	i2c_reg_read_byte_dt(&c->i2c, REG_IRQ_STAT, &st);
	w8(c, REG_IRQ_STAT, st); /* clear errors from initialization */
	d->on = true;
	if (IS_ENABLED(CONFIG_MCUI_PANEL_SN65DSI83_BACKLIGHT_AT_INIT) && c->backlight.port) {
		gpio_pin_set_dt(&c->backlight, 1);
	}
	LOG_INF("SN65DSI83 up: lvds range %u, dsi range %u, div %u, fmt 0x%02x", r.lvds_clk_range,
		r.dsi_clk_range, r.dsi_clk_div, r.lvds_fmt);
	return 0;
}

int panel_sn65dsi83_backlight(const struct device *dev, bool on)
{
	const struct panel_cfg *c = dev->config;

	if (!c->backlight.port) {
		return -ENOTSUP;
	}
	return gpio_pin_set_dt(&c->backlight, on ? 1 : 0);
}

/* Poll link status once video is running; nonzero = errors (CRC, sync, PLL unlock...). */
int panel_sn65dsi83_status(const struct device *dev, uint8_t *status)
{
	const struct panel_cfg *c = dev->config;
	struct panel_data *d = dev->data;
	int rc = i2c_reg_read_byte_dt(&c->i2c, REG_IRQ_STAT, status);

	if (rc == 0) {
		d->last_status = *status;
		if (*status) {
			w8(c, REG_IRQ_STAT, *status);
		}
	}
	return rc;
}

static int panel_init(const struct device *dev)
{
	const struct panel_cfg *c = dev->config;

	if (!device_is_ready(c->i2c.bus) || !device_is_ready(c->dsi)) {
		LOG_ERR("I2C bus or DSI host not ready");
		return -ENODEV;
	}
	if (c->enable.port) {
		gpio_pin_configure_dt(&c->enable, GPIO_OUTPUT_INACTIVE);
	}
	if (c->reset.port) {
		gpio_pin_configure_dt(&c->reset, GPIO_OUTPUT_ACTIVE); /* hold in reset */
	}
	if (c->backlight.port) {
		gpio_pin_configure_dt(&c->backlight, GPIO_OUTPUT_INACTIVE);
	}
	return panel_enable(dev);
}

#define PANEL_DEFINE(inst)                                                                         \
	static const struct panel_cfg panel_cfg_##inst = {                                         \
		.i2c = I2C_DT_SPEC_INST_GET(inst),                                                 \
		.enable = GPIO_DT_SPEC_INST_GET_OR(inst, enable_gpios, {0}),                       \
		.reset = GPIO_DT_SPEC_INST_GET_OR(inst, reset_gpios, {0}),                         \
		.backlight = GPIO_DT_SPEC_INST_GET_OR(inst, backlight_gpios, {0}),                 \
		.dsi = DEVICE_DT_GET(DT_INST_PHANDLE(inst, dsi_host)),                             \
		.lanes = DT_INST_PROP(inst, data_lanes),                                           \
		.lvds_24bpp = DT_INST_PROP(inst, lvds_24bpp),                                      \
		.lvds_jeida = DT_INST_PROP(inst, lvds_jeida),                                      \
		.mode = {                                                                          \
			.pixel_clock_hz = DT_INST_PROP(inst, pixel_clock_hz),                      \
			.hactive = DT_INST_PROP(inst, width),                                      \
			.hfp = DT_INST_PROP(inst, hfront_porch),                                   \
			.hsync = DT_INST_PROP(inst, hsync_len),                                    \
			.hbp = DT_INST_PROP(inst, hback_porch),                                    \
			.vactive = DT_INST_PROP(inst, height),                                     \
			.vfp = DT_INST_PROP(inst, vfront_porch),                                   \
			.vsync = DT_INST_PROP(inst, vsync_len),                                    \
			.vbp = DT_INST_PROP(inst, vback_porch),                                    \
			.hsync_active_low = DT_INST_PROP(inst, hsync_active_low),                  \
			.vsync_active_low = DT_INST_PROP(inst, vsync_active_low),                  \
			.de_active_low = DT_INST_PROP(inst, de_active_low),                        \
		},                                                                                 \
	};                                                                                         \
	static struct panel_data panel_data_##inst;                                                \
	DEVICE_DT_INST_DEFINE(inst, panel_init, NULL, &panel_data_##inst, &panel_cfg_##inst,        \
			      POST_KERNEL, CONFIG_MCUI_PANEL_SN65DSI83_INIT_PRIORITY, NULL);

DT_INST_FOREACH_STATUS_OKAY(PANEL_DEFINE)

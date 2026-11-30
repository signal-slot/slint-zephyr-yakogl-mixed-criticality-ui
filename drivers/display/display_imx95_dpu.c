/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * i.MX 95 display controller (Socionext "Seeris" DPU) from the Cortex-M7:
 * two planes for the safety layer and the A55's frame (<mcui/imx95_dpu.h>).
 *
 * Built on hal_nxp's DPU driver (fsl_dpu.c, BSD-3-Clause), the same driver
 * Zephyr's single-plane display_socionext_dpu.c uses; its order of the
 * pipeline, the display timing and the shadow loads is followed here. The
 * DISPLAY and CAMERA power domains and the display interrupt steering are
 * set up by Zephyr's SoC code when the DW MIPI DSI host is enabled
 * (soc/nxp/imx/imx9/imx95/m7/soc.c); this driver sets the video PLL and the
 * pixel clock for its panel over SCMI, after that code set the EVK's.
 *
 * With the devicetree's "lvds" the stream goes to the SoC's own LVDS
 * bridge (LDB) instead, for a panel on LVDS channel 0: no DSI host, so this
 * driver powers the DISPLAY domain and opens the interrupt steering itself,
 * takes the pixel clock from the LDB PLL (a seventh of it, the display
 * block's fixed divider), and brings the LDB and LVDS PHY 0 up before the
 * first frame. The sequence and the words are those yakogl runs on the
 * Verdin iMX95's A55 for the same panel (its driver/docs/imx95-display.md,
 * section 4(b'), from hal_nxp's fsl_ldb.c and the board's Linux).
 *
 * The LVDS route ran on the board 2026-11-30 (docs/imx95-m7-display.md);
 * the DSI route has not run on a board.
 */

#define DT_DRV_COMPAT mcui_imx95_dpu

#include <mcui/imx95_dpu.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/firmware/scmi/clk.h>
#include <zephyr/drivers/firmware/scmi/power.h>
#include <zephyr/drivers/gpio.h>
#include <zephyr/dt-bindings/power/imx95_power.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/dt-bindings/clock/imx95_clock.h>
#include <zephyr/irq.h>
#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/atomic.h>
#include <errno.h>
#include <string.h>
#include <fsl_dpu.h>

LOG_MODULE_REGISTER(imx95_dpu, CONFIG_MCUI_DPU_LOG_LEVEL);

/* Display engine 0's block, where hal's interrupt calls are pointed: Zephyr's
 * display_socionext_dpu.c does the same (its APP_DPU_DC). */
#define DPU_DISPLAY_ENGINE0_OFFSET 0x380000U

#define PANEL_W DT_INST_PROP(0, width)
#define PANEL_H DT_INST_PROP(0, height)
#define TIMINGS DT_INST_CHILD(0, display_timings)

/* The planes. LayerBlend0 does not exist on this DPU: the chain starts at 1. */
/* A FetchYuv unit, as the safety plane's: with FetchLayer0 the plane stayed
 * black on the panel (2026-11-30; the cause in that unit was not found). */
#define APP_FETCH     kDPU_FetchYuv1
#define APP_SUBLAYER  0U
#define APP_BLEND     kDPU_LayerBlend1
#define SAFETY_FETCH  kDPU_FetchYuv0
#define SAFETY_BLEND  kDPU_LayerBlend2

/* The LVDS route's blocks (MIMX9596 headers; Linux's imx95.dtsi): the
 * display CSR, the pixel interleaver, the LVDS CSR (LDB) and the display
 * mix's interrupt steering. */
#define LVDS_ROUTE DT_INST_PROP(0, lvds)
#define CSR_BASE         0x4B010000U
#define CSR_CLOCK_CONTROL      0x0U  /* DSIP_CLK0_SEL, bits 1:0 */
#define CSR_CLK0_SEL_MASK      0x3U
#define CSR_CLK0_SEL_LDB_DIV7  0x2U
#define CSR_INTERLEAVER_CONTROL 0x4U /* 0: bypass */
#define CSR_PIXEL_LINK_CTRL    0x8U
#define CSR_PL0_ENABLE         BIT(0)
#define CSR_PL0_VALID          BIT(1)
#define INTERLEAVER_BASE 0x4B0D0000U
#define IL_CH0_CTRL            0x0U
#define IL_CTRL_HSYNC_LOW      BIT(9)
#define IL_CTRL_VSYNC_LOW      BIT(10)
#define IL_CH0_SWRST           0x20U
#define IL_SW_RST              BIT(1)
#define LDB_BASE         0x4B0C0000U
#define LDB_PHY_CLOCK_CONTROL  0x0U
#define LDB_CLOCKS_CH0_DI0     0x14U /* channel 1's serializer and DI1's mapper gated */
#define LDB_PIXEL_MAPPER       0x4U
#define LDB_MAPPER_CH0_DI0     0x1U     /* CH0_MODE: enabled, from DI0 */
#define LDB_MAPPER_CH0_24BIT   BIT(5)   /* SPWG mapping is 0 */
#define LDB_MAPPER_DI0_VSYNC_LOW BIT(9)
#define LDB_MAPPER_DI0_HSYNC_LOW BIT(13)
#define LDB_MAPPER_VSYNC_ADJ   BIT(19)
#define LDB_LVDS0_CONTROL      0x8U
#define LDB_PHY_PARKED         0x7U     /* CH0_EN, LVDS_EN ("disable"), BG_EN */
#define LDB_PHY_ON             0x1075U  /* fsl_ldb.c's final word */
#define LDB_PHY_RESTART_MS     100
#define DISPLAY_IRQSTEER_BASE  0x4B0B0000U
#define DISPLAY_IRQSTEER_CHN_MASK13 (0x4U + 13U * 4U)
#define DISPLAY_IRQSTEER_DPU   0x10249U /* as Zephyr's SoC code sets it for the DSI */

#define IRQ_LATCH kDPU_Group0ExtDst0ShadowLoadInterrupt
#define IRQ_FRAME kDPU_Group0DomainBlend0FrameCompleteInterrupt

struct dpu_config {
	DISPLAY_SEERIS_Type *base;
	void (*irq_config)(void);
	uint32_t pixel_clock_hz;
	uint32_t video_pll_vco_mhz;
	uint32_t video_pll_mhz;
	uint64_t app_window_base; /* app-window; size 0: none */
	uint64_t app_window_size;
};

struct dpu_data {
	imx95_dpu_vsync_cb_t vsync_cb;
	void *vsync_user;
	struct imx95_dpu_stats stats;
	struct imx95_dpu_plane_cfg app;
	bool app_enabled;
	bool app_enable_pending;  /* the blend's enable written, not loaded yet */
	bool app_on_screen;
	bool premultiplied;
	bool output_enabled;
	uint32_t *safety_fb;      /* front */
	uint32_t *safety_back;    /* handed to the renderer */
	bool safety_flip_pending;
	/* Commits: counted by trigger() once ExtDst0's sync trigger that carries
	 * them is armed; latched takes the count at every frame that finds the
	 * synchroniser idle, i.e. every commit counted by then is loaded. */
	atomic_t count;
	atomic_t latched;
};

/* The safety plane's buffers: ARGB8888 in the image's RAM (DDR on this
 * board), which the DPU reads. __noinit: init clears them itself. */
static uint32_t safety_fb0[PANEL_W * PANEL_H] __noinit __aligned(64);
static uint32_t safety_fb1[PANEL_W * PANEL_H] __noinit __aligned(64);

static DISPLAY_SEERIS_Type *engine0(const struct dpu_config *cfg)
{
	return (DISPLAY_SEERIS_Type *)((uintptr_t)cfg->base + DPU_DISPLAY_ENGINE0_OFFSET);
}

static bool sync_busy(const struct dpu_config *cfg)
{
	return (cfg->base->PIXENG_EXTDST0CFG_EXTDST0_STATUS &
		DISPLAY_SEERIS_PIXENG_EXTDST0CFG_EXTDST0_STATUS_pixeng_extdst0cfg_extdst0_sync_busy_MASK) != 0U;
}

/* Ends a commit: the writes before it reach the panel at the next frame
 * start. A trigger still pending takes them along. Never waits. */
static void trigger(const struct device *dev)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;

	if (!data->output_enabled) {
		/* No frames: the trigger loads at the first one after the start,
		 * before anything is shown; nothing waits for it meanwhile. */
		DPU_TriggerPipelineShadowLoad(cfg->base, kDPU_PipelineExtDst0);
		atomic_set(&data->latched, atomic_inc(&data->count) + 1);
		return;
	}
	if (sync_busy(cfg)) {
		data->stats.trigger_waits++;
	} else {
		DPU_TriggerPipelineShadowLoad(cfg->base, kDPU_PipelineExtDst0);
	}
	/* Counted only after the trigger is armed: a frame start between the
	 * writes and this point finds the synchroniser busy (nothing counted
	 * yet is taken) or idle with this commit not counted; either way it is
	 * reported a frame late, never early. */
	atomic_inc(&data->count);
}

static void safety_blend_config(const struct device *dev)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;
	dpu_layer_blend_config_t lb;

	DPU_LayerBlendGetDefaultConfig(&lb);
	/* out = sec * (premultiplied ? 1 : a_sec) + prim * (1 - a_sec) */
	lb.secColorBlendMode = data->premultiplied ? kDPU_BlendOne : kDPU_BlendSecAlpha;
	lb.primColorBlendMode = kDPU_BlendSecAlphaInv;
	lb.secAlphaBlendMode = kDPU_BlendOne;
	lb.primAlphaBlendMode = kDPU_BlendSecAlphaInv;
	DPU_SetLayerBlendConfig(cfg->base, SAFETY_BLEND, &lb);
}

static void dpu_isr(const struct device *dev)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;
	uint32_t st = DPU_GetInterruptsPendingFlags(engine0(cfg), 0);

	DPU_ClearInterruptsPendingFlags(engine0(cfg), 0, st);
	if ((st & (IRQ_LATCH | IRQ_FRAME)) != 0U && !sync_busy(cfg)) {
		atomic_set(&data->latched, atomic_get(&data->count));
		if (data->app_enable_pending) {
			data->app_on_screen = data->app_enabled;
			data->app_enable_pending = false;
			if (data->app_on_screen && data->stats.first_app_latch_ms == 0U) {
				data->stats.first_app_latch_ms = k_uptime_get_32();
			}
		}
		if (data->safety_flip_pending && data->stats.first_safety_latch_ms == 0U) {
			data->stats.first_safety_latch_ms = k_uptime_get_32();
		}
		data->safety_flip_pending = false;
	}
	if ((st & IRQ_FRAME) != 0U) {
		data->stats.vsyncs++;
		if ((cfg->base->DISENG_FRAMEGEN0_FGCHSTAT &
		     DISPLAY_SEERIS_DISENG_FRAMEGEN0_FGCHSTAT_diseng_framegen0_PrimSyncStat_MASK) == 0U) {
			data->stats.sync_lost++;
		}
		if (data->vsync_cb != NULL) {
			data->vsync_cb(dev, data->vsync_user);
		}
	}
}

/* ---------------- public API ---------------- */

void *imx95_dpu_safety_buffer(const struct device *dev, uint32_t *width, uint32_t *height,
			      uint32_t *stride_bytes)
{
	struct dpu_data *data = dev->data;

	*width = PANEL_W;
	*height = PANEL_H;
	*stride_bytes = PANEL_W * 4U;
	return data->safety_back;
}

void *imx95_dpu_safety_front(const struct device *dev)
{
	struct dpu_data *data = dev->data;

	return data->safety_fb;
}

int imx95_dpu_safety_flip(const struct device *dev)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;
	uint32_t *next = data->safety_back;

	data->safety_flip_pending = true;
	DPU_SetFetchUnitSrcBufferAddr(cfg->base, SAFETY_FETCH, 0, (uint32_t)(uintptr_t)next);
	trigger(dev);
	data->safety_back = data->safety_fb;
	data->safety_fb = next;
	data->stats.safety_flips++;
	return 0;
}

int imx95_dpu_safety_premultiplied(const struct device *dev, bool on)
{
	struct dpu_data *data = dev->data;

	data->premultiplied = on;
	safety_blend_config(dev);
	trigger(dev);
	return 0;
}

static int app_format(uint32_t format, dpu_pixel_format_t *px, uint8_t *bpp)
{
	switch (format) {
	case IMX95_DPU_FMT_RGB565:
		*px = kDPU_PixelFormatRGB565;
		*bpp = 16;
		return 0;
	case IMX95_DPU_FMT_XRGB8888:
	case IMX95_DPU_FMT_ARGB8888:
		/* Shown opaque either way. The format is the library's RGB888
		 * table with 32 bits per pixel: no alpha bits, so the fetch unit
		 * takes the alpha from the constant colour (0xFF). With the
		 * ARGB8888 table an XRGB frame, whose X is 0, is transparent in
		 * the fetch layer: the plane was black on the panel (2026-11-30). */
		*px = kDPU_PixelFormatRGB888;
		*bpp = 32;
		return 0;
	default:
		return -EINVAL;
	}
}

int imx95_dpu_set_app_buffer(const struct device *dev, const struct imx95_dpu_plane_cfg *p)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;
	dpu_src_buffer_config_t sb;
	dpu_pixel_format_t px;
	uint8_t bpp;

	if (p->pa == 0U || p->width == 0U || p->height == 0U || p->width > PANEL_W ||
	    p->height > PANEL_H || p->pa > UINT32_MAX || app_format(p->format, &px, &bpp) != 0 ||
	    p->stride_bytes < p->width * (bpp / 8U)) {
		return -EINVAL;
	}
	if (cfg->app_window_size != 0U) {
		/* the whole frame inside what this core's domain may read */
		const uint64_t end = p->pa + (uint64_t)p->stride_bytes * p->height;

		if (p->pa < cfg->app_window_base ||
		    end > cfg->app_window_base + cfg->app_window_size) {
			data->stats.app_refused++;
			return -EINVAL;
		}
	}
	DPU_SrcBufferGetDefaultConfig(&sb);
	sb.baseAddr = (uint32_t)p->pa;
	sb.strideBytes = (uint16_t)p->stride_bytes;
	sb.bitsPerPixel = bpp;
	sb.pixelFormat = px;
	sb.bufferWidth = (uint16_t)p->width;
	sb.bufferHeight = (uint16_t)p->height;
	sb.constColor = DPU_MAKE_CONST_COLOR(0, 0, 0, 0xFF);
	if (DPU_SetFetchUnitSrcBufferConfig(cfg->base, APP_FETCH, APP_SUBLAYER, &sb) != kStatus_Success) {
		return -EINVAL;
	}
	data->app = *p;
	trigger(dev);
	data->stats.app_frames++;
	return 0;
}

int imx95_dpu_enable_app_plane(const struct device *dev, bool enable)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;

	if (enable && data->app.pa == 0U) {
		return -ENODATA;
	}
	data->app_on_screen = false;
	data->app_enabled = enable;
	data->app_enable_pending = true;
	DPU_EnableFetchUnitSrcBuffer(cfg->base, APP_FETCH, APP_SUBLAYER, enable);
	/* Off: the blend passes its primary input, the black ConstFrame0. */
	DPU_EnableLayerBlend(cfg->base, APP_BLEND, enable);
	trigger(dev);
	data->stats.app_plane_enabled = enable;
	return 0;
}

int imx95_dpu_output_enable(const struct device *dev, bool enable)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;

	if (enable == data->output_enabled) {
		return 0;
	}
	if (enable) {
		DPU_StartDisplay(cfg->base, 0);
	} else {
		DPU_StopDisplay(cfg->base, 0);
	}
	data->output_enabled = enable;
	return 0;
}

uint32_t imx95_dpu_commit_count(const struct device *dev)
{
	struct dpu_data *data = dev->data;

	return (uint32_t)atomic_get(&data->count);
}

uint32_t imx95_dpu_latched_count(const struct device *dev)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;
	/* The count first: one taken after the synchroniser was found idle
	 * could include a commit armed in between, which has not loaded. */
	uint32_t count = (uint32_t)atomic_get(&data->count);

	if (!sync_busy(cfg)) {
		return count;
	}
	return (uint32_t)atomic_get(&data->latched);
}

void imx95_dpu_set_vsync_callback(const struct device *dev, imx95_dpu_vsync_cb_t cb, void *user)
{
	struct dpu_data *data = dev->data;
	unsigned int key = irq_lock();

	data->vsync_cb = cb;
	data->vsync_user = user;
	irq_unlock(key);
}

void imx95_dpu_get_stats(const struct device *dev, struct imx95_dpu_stats *out)
{
	struct dpu_data *data = dev->data;

	*out = data->stats;
}

/* ---------------- init ---------------- */

static int clock_rate(struct scmi_protocol *proto, uint32_t id, uint64_t hz)
{
	struct scmi_clock_rate_config rate = {
		.flags = SCMI_CLK_RATE_SET_FLAGS_ROUNDS_AUTO,
		.clk_id = id,
		.rate = {(uint32_t)hz, (uint32_t)(hz >> 32)},
	};

	return scmi_clock_rate_set(proto, &rate);
}

#if !LVDS_ROUTE
/* The video PLL and the pixel clock for this panel, with the D-PHY's PLL
 * bypass on the same PLL, as Toradex's overlay for the 10.1" DSI display
 * sets them (VIDEOPLL1 / 6 = DISP1PIX exactly). The SoC code set the EVK's
 * rates and switched both PLL outputs on before this runs. */
static int clocks_init(const struct dpu_config *cfg)
{
	const struct device *clk = DEVICE_DT_GET(DT_NODELABEL(scmi_clk));
	struct scmi_protocol *proto = clk->data;
	int rc;

	rc = clock_rate(proto, IMX95_CLK_VIDEOPLL1_VCO, (uint64_t)cfg->video_pll_vco_mhz * 1000000U);
	rc = rc ?: clock_rate(proto, IMX95_CLK_VIDEOPLL1, (uint64_t)cfg->video_pll_mhz * 1000000U);
	rc = rc ?: scmi_clock_parent_set(proto, IMX95_CLK_DISP1PIX, IMX95_CLK_VIDEOPLL1);
	rc = rc ?: clock_rate(proto, IMX95_CLK_DISP1PIX, cfg->pixel_clock_hz);
	rc = rc ?: scmi_clock_parent_set(proto, IMX95_CLK_MIPIPHYPLLBYPASS, IMX95_CLK_VIDEOPLL1);
	rc = rc ?: clock_rate(proto, IMX95_CLK_MIPIPHYPLLBYPASS,
			      (uint64_t)cfg->video_pll_mhz * 1000000U);
	rc = rc ?: scmi_clock_parent_set(proto, IMX95_CLK_MIPITESTBYTE, IMX95_CLK_VIDEOPLL1);
	rc = rc ?: clock_rate(proto, IMX95_CLK_MIPITESTBYTE,
			      (uint64_t)cfg->video_pll_mhz * 1000000U);
	return rc;
}
#endif /* !LVDS_ROUTE */

#if LVDS_ROUTE
static int clock_on(struct scmi_protocol *proto, uint32_t id)
{
	struct scmi_clock_config cfg = {.clk_id = id, .attributes = 1};

	return scmi_clock_config_set(proto, &cfg);
}

/* The LVDS route's power, clocks and routing: the DISPLAY domain on, the
 * LDB PLL at seven times the pixel clock (the LVDS serial clock) from a VCO
 * six times that, the display engine's clock from the PLL's seventh, the
 * interleaver in bypass with channel 0 reset and told the syncs' polarities
 * (active low, as the DPU is set to send them). */
static int lvds_route_init(const struct dpu_config *cfg)
{
	const struct device *clk = DEVICE_DT_GET(DT_NODELABEL(scmi_clk));
	struct scmi_protocol *proto = clk->data;
	struct scmi_power_state_config pwr = {
		.domain_id = IMX95_PD_DISPLAY,
		.power_state = SCMI_POWER_STATE_GENERIC_ON,
	};
	const uint64_t pll_hz = (uint64_t)cfg->pixel_clock_hz * 7U;
	uint32_t state = SCMI_POWER_STATE_GENERIC_OFF;
	int rc = scmi_power_state_set(&pwr);

	for (int i = 0; rc == 0 && state != SCMI_POWER_STATE_GENERIC_ON; i++) {
		rc = scmi_power_state_get(IMX95_PD_DISPLAY, &state);
		if (rc == 0 && i == 1000) {
			rc = -ETIMEDOUT;
		}
	}
	if (rc != 0) {
		LOG_ERR("DISPLAY power domain refused or not on (%d)", rc);
		return rc;
	}
	sys_write32(DISPLAY_IRQSTEER_DPU, DISPLAY_IRQSTEER_BASE + DISPLAY_IRQSTEER_CHN_MASK13);

	rc = clock_rate(proto, IMX95_CLK_LDBPLL_VCO, pll_hz * 6U);
	rc = rc ?: clock_on(proto, IMX95_CLK_LDBPLL_VCO);
	rc = rc ?: clock_rate(proto, IMX95_CLK_LDBPLL, pll_hz);
	rc = rc ?: clock_on(proto, IMX95_CLK_LDBPLL);
	if (rc != 0) {
		return rc;
	}
	sys_write32((sys_read32(CSR_BASE + CSR_CLOCK_CONTROL) & ~CSR_CLK0_SEL_MASK) |
			    CSR_CLK0_SEL_LDB_DIV7, CSR_BASE + CSR_CLOCK_CONTROL);
	sys_write32(0, CSR_BASE + CSR_INTERLEAVER_CONTROL);
	sys_write32(IL_SW_RST, INTERLEAVER_BASE + IL_CH0_SWRST);
	k_busy_wait(10);
	sys_write32(0, INTERLEAVER_BASE + IL_CH0_SWRST);
	sys_write32(IL_CTRL_HSYNC_LOW | IL_CTRL_VSYNC_LOW, INTERLEAVER_BASE + IL_CH0_CTRL);
	return 0;
}

/* The pixel link and the LDB, once the DPU is configured and before its
 * first frame: pixel link 0 valid, then enabled; the PHY's clocks, the
 * mapper (channel 0 from DI0, 24 bit SPWG, both syncs active low), LVDS
 * PHY 0 parked for 100 ms and then on (fsl_ldb.c's order). */
static void lvds_link_up(void)
{
	sys_write32(sys_read32(CSR_BASE + CSR_PIXEL_LINK_CTRL) | CSR_PL0_VALID,
		    CSR_BASE + CSR_PIXEL_LINK_CTRL);
	sys_write32(sys_read32(CSR_BASE + CSR_PIXEL_LINK_CTRL) | CSR_PL0_ENABLE,
		    CSR_BASE + CSR_PIXEL_LINK_CTRL);
	sys_write32(LDB_CLOCKS_CH0_DI0, LDB_BASE + LDB_PHY_CLOCK_CONTROL);
	sys_write32(LDB_MAPPER_CH0_DI0 | LDB_MAPPER_CH0_24BIT | LDB_MAPPER_DI0_VSYNC_LOW |
			    LDB_MAPPER_DI0_HSYNC_LOW | LDB_MAPPER_VSYNC_ADJ,
		    LDB_BASE + LDB_PIXEL_MAPPER);
	sys_write32(LDB_PHY_PARKED, LDB_BASE + LDB_LVDS0_CONTROL);
	k_msleep(LDB_PHY_RESTART_MS);
	sys_write32(LDB_PHY_ON, LDB_BASE + LDB_LVDS0_CONTROL);
	LOG_INF("LDB %08x %08x %08x, display CSR %08x %08x %08x",
		sys_read32(LDB_BASE + LDB_PHY_CLOCK_CONTROL), sys_read32(LDB_BASE + LDB_PIXEL_MAPPER),
		sys_read32(LDB_BASE + LDB_LVDS0_CONTROL), sys_read32(CSR_BASE + CSR_CLOCK_CONTROL),
		sys_read32(CSR_BASE + CSR_INTERLEAVER_CONTROL),
		sys_read32(CSR_BASE + CSR_PIXEL_LINK_CTRL));
}
#endif /* LVDS_ROUTE */

static int dpu_init(const struct device *dev)
{
	const struct dpu_config *cfg = dev->config;
	struct dpu_data *data = dev->data;
	DISPLAY_SEERIS_Type *base = cfg->base;
	dpu_const_frame_config_t cf;
	dpu_layer_blend_config_t lb;
	dpu_fetch_unit_config_t fetch;
	dpu_src_buffer_config_t sb;
	dpu_display_timing_config_t timing;
	dpu_display_config_t display;
	int rc = COND_CODE_1(LVDS_ROUTE, (lvds_route_init(cfg)), (clocks_init(cfg)));

	if (rc != 0) {
		LOG_ERR("video PLL or pixel clock refused by the System Manager (%d)", rc);
		return rc;
	}
	/* Both safety buffers transparent, and out of the cache before the DPU
	 * reads them: otherwise whatever was in this RAM shows. */
	memset(safety_fb0, 0, sizeof(safety_fb0));
	memset(safety_fb1, 0, sizeof(safety_fb1));
	sys_cache_data_flush_range(safety_fb0, sizeof(safety_fb0));
	sys_cache_data_flush_range(safety_fb1, sizeof(safety_fb1));
	data->safety_fb = safety_fb0;
	data->safety_back = safety_fb1;

	DPU_Init(base);
	DPU_PreparePathConfig(base);
	DPU_InitPipeline(base, kDPU_PipelineExtDst0);
	DPU_InitExtDst(base, kDPU_ExtDst0, DPU_MAKE_SRC_REG1(kDPU_UnitSrcLayerBlend2));

	/* Black, opaque, under everything. */
	cf.frameWidth = PANEL_W;
	cf.frameHeight = PANEL_H;
	cf.constColor = DPU_MAKE_CONST_COLOR(0, 0, 0, 0xFF);
	DPU_InitConstFrame(base, kDPU_ConstFrame0);
	DPU_SetConstFrameConfig(base, kDPU_ConstFrame0, &cf);

	/* The application plane over it, opaque; off until a frame comes. */
	DPU_InitLayerBlend(base, APP_BLEND,
			   DPU_MAKE_SRC_REG2(kDPU_UnitSrcConstFrame0, kDPU_UnitSrcFetchYUV1));
	DPU_LayerBlendGetDefaultConfig(&lb); /* out = sec */
	DPU_SetLayerBlendConfig(base, APP_BLEND, &lb);
	DPU_EnableLayerBlend(base, APP_BLEND, false);
	DPU_FetchUnitGetDefaultConfig(&fetch);
	fetch.frameWidth = PANEL_W;
	fetch.frameHeight = PANEL_H;
	DPU_InitFetchUnit(base, APP_FETCH, &fetch);
	DPU_SetFetchUnitOffset(base, APP_FETCH, APP_SUBLAYER, 0, 0);
	DPU_EnableFetchUnitSrcBuffer(base, APP_FETCH, APP_SUBLAYER, false);

	/* The safety plane on top, alpha-blended; scanning the front buffer. */
	DPU_InitLayerBlend(base, SAFETY_BLEND,
			   DPU_MAKE_SRC_REG2(kDPU_UnitSrcLayerBlend1, kDPU_UnitSrcFetchYUV0));
	safety_blend_config(dev);
	DPU_EnableLayerBlend(base, SAFETY_BLEND, true);
	DPU_FetchUnitGetDefaultConfig(&fetch);
	fetch.frameWidth = PANEL_W;
	fetch.frameHeight = PANEL_H;
	DPU_InitFetchUnit(base, SAFETY_FETCH, &fetch);
	DPU_SrcBufferGetDefaultConfig(&sb);
	sb.baseAddr = (uint32_t)(uintptr_t)data->safety_fb;
	sb.strideBytes = PANEL_W * 4U;
	sb.bitsPerPixel = 32;
	sb.pixelFormat = kDPU_PixelFormatARGB8888;
	sb.bufferWidth = PANEL_W;
	sb.bufferHeight = PANEL_H;
	sb.constColor = DPU_MAKE_CONST_COLOR(0, 0, 0, 0);
	DPU_SetFetchUnitSrcBufferConfig(base, SAFETY_FETCH, 0, &sb);
	DPU_SetFetchUnitOffset(base, SAFETY_FETCH, 0, 0, 0);
	DPU_EnableFetchUnitSrcBuffer(base, SAFETY_FETCH, 0, true);

	DPU_InitDomainBlend(base, kDPU_DomainBlend0);
	DPU_TriggerPipelineShadowLoad(base, kDPU_PipelineExtDst0);
	DPU_ClearInterruptsPendingFlags(engine0(cfg), 0, IRQ_LATCH | IRQ_FRAME);
	DPU_EnableInterrupts(engine0(cfg), 0, IRQ_LATCH | IRQ_FRAME);
	DPU_TriggerDisplayDbShadowLoad(base, kDPU_DomainBlend0);

	/* The display stream, as Zephyr's driver sets it up (its vertical
	 * porches shifted by one line for hal's FrameGen). */
	DPU_DisplayTimingGetDefaultConfig(&timing);
	timing.flags = (DT_PROP(TIMINGS, hsync_active) ? kDPU_DisplayHsyncActiveHigh
						       : kDPU_DisplayHsyncActiveLow) |
		       (DT_PROP(TIMINGS, vsync_active) ? kDPU_DisplayVsyncActiveHigh
						       : kDPU_DisplayVsyncActiveLow) |
		       (DT_PROP(TIMINGS, de_active) ? kDPU_DisplayDataEnableActiveHigh
						    : kDPU_DisplayDataEnableActiveLow);
	timing.width = PANEL_W;
	timing.hsw = DT_PROP(TIMINGS, hsync_len);
	timing.hfp = DT_PROP(TIMINGS, hfront_porch);
	timing.hbp = DT_PROP(TIMINGS, hback_porch);
	timing.height = PANEL_H;
	timing.vsw = DT_PROP(TIMINGS, vsync_len);
	timing.vfp = DT_PROP(TIMINGS, vfront_porch) - 1U;
	timing.vbp = DT_PROP(TIMINGS, vback_porch) + 1U;
	DPU_InitDisplayTiming(base, 0, &timing);
	DPU_DisplayGetDefaultConfig(&display);
	display.displayMode = kDPU_DisplayOnlyPrim;
	display.primAreaStartX = 1;
	display.primAreaStartY = 1;
	DPU_SetDisplayConfig(base, 0, &display);
	DPU_TriggerDisplayShadowLoad(base, 0);
#if LVDS_ROUTE
	lvds_link_up();
#endif

	cfg->irq_config();
	LOG_INF("DPU %ux%u, pixel clock %u Hz; safety buffers %p %p", PANEL_W, PANEL_H,
		cfg->pixel_clock_hz, (void *)safety_fb0, (void *)safety_fb1);
	return 0;
}

static void dpu_irq_config(void);

static const struct dpu_config dpu_config0 = {
	.base = (DISPLAY_SEERIS_Type *)DT_INST_REG_ADDR(0),
	.irq_config = dpu_irq_config,
	.pixel_clock_hz = DT_PROP(TIMINGS, clock_frequency),
	.video_pll_vco_mhz = DT_INST_PROP_OR(0, video_pll_vco_mhz, 0),
	.video_pll_mhz = DT_INST_PROP_OR(0, video_pll_mhz, 0),
	.app_window_base = COND_CODE_1(DT_INST_NODE_HAS_PROP(0, app_window),
				       (DT_INST_PROP_BY_IDX(0, app_window, 0)), (0)),
	.app_window_size = COND_CODE_1(DT_INST_NODE_HAS_PROP(0, app_window),
				       (DT_INST_PROP_BY_IDX(0, app_window, 1)), (0)),
};
static struct dpu_data dpu_data0;

DEVICE_DT_INST_DEFINE(0, dpu_init, NULL, &dpu_data0, &dpu_config0, POST_KERNEL,
		      CONFIG_MCUI_DPU_IMX95_INIT_PRIORITY, NULL);

static void dpu_irq_config(void)
{
	IRQ_CONNECT(DT_INST_IRQN(0), DT_INST_IRQ(0, priority), dpu_isr, DEVICE_DT_INST_GET(0), 0);
	irq_enable(DT_INST_IRQN(0));
}

#if LVDS_ROUTE
/* The PLL's VCO, 42 times the pixel clock, inside its 2.52 to 4.992 GHz. */
BUILD_ASSERT((uint64_t)DT_PROP(TIMINGS, clock_frequency) * 42U >= 2520000000ULL &&
		     (uint64_t)DT_PROP(TIMINGS, clock_frequency) * 42U <= 4992000000ULL,
	     "the LDB PLL's VCO reaches 42 times the pixel clock");
#else
BUILD_ASSERT(DT_INST_NODE_HAS_PROP(0, video_pll_mhz) && DT_INST_NODE_HAS_PROP(0, video_pll_vco_mhz),
	     "the DSI route needs the video PLL's rates");
BUILD_ASSERT((uint64_t)DT_INST_PROP_OR(0, video_pll_mhz, 0) * 1000000U %
		     DT_PROP(TIMINGS, clock_frequency) == 0U,
	     "the pixel clock divides the video PLL exactly");
#endif

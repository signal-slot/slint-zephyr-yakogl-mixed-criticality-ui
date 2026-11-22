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
 * Not run on a board (2026-11-22).
 */

#define DT_DRV_COMPAT mcui_imx95_dpu

#include <mcui/imx95_dpu.h>
#include <zephyr/cache.h>
#include <zephyr/device.h>
#include <zephyr/drivers/firmware/scmi/clk.h>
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
#define APP_FETCH     kDPU_FetchLayer0
#define APP_SUBLAYER  0U
#define APP_BLEND     kDPU_LayerBlend1
#define SAFETY_FETCH  kDPU_FetchYuv0
#define SAFETY_BLEND  kDPU_LayerBlend2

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
		/* shown opaque either way: the blend takes no alpha from it */
		*px = kDPU_PixelFormatARGB8888;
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
	int rc = clocks_init(cfg);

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
			   DPU_MAKE_SRC_REG2(kDPU_UnitSrcConstFrame0, kDPU_UnitSrcFetchLayer0));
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
	.video_pll_vco_mhz = DT_INST_PROP(0, video_pll_vco_mhz),
	.video_pll_mhz = DT_INST_PROP(0, video_pll_mhz),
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

BUILD_ASSERT((uint64_t)DT_INST_PROP(0, video_pll_mhz) * 1000000U %
		     DT_PROP(TIMINGS, clock_frequency) == 0U,
	     "the pixel clock divides the video PLL exactly");

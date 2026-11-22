/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * i.MX 95 display controller (Socionext "Seeris" DPU) driven from the
 * Cortex-M7 for the safety layer: the counterpart of <mcui/am62p_dss.h>.
 *
 * Display engine 0 drives the panel through FrameGen0. Its content stream
 * (ExtDst0) has two planes over a black ConstFrame0:
 *   - the application plane: FetchLayer0 sublayer 0 into LayerBlend1, the
 *     A55's frame (RGB565, XRGB8888 or ARGB8888, shown opaque);
 *   - the safety plane: FetchYUV0 into LayerBlend2 over LayerBlend1, this
 *     core's two ARGB8888 buffers (docs/imx95-m7-display.md).
 * Writes reach the panel through the content stream's shadow registers:
 * a commit's writes end with ExtDst0's sync trigger, and the stream loads
 * them at the next frame start. A trigger that is still pending takes the
 * writes after it along (the DSS's GO on the AM62P does the same).
 *
 * Not run on a board (2026-11-22).
 */
#ifndef MCUI_IMX95_DPU_H_
#define MCUI_IMX95_DPU_H_

#include <zephyr/device.h>
#include <zephyr/kernel.h>
#include <stdbool.h>
#include <stdint.h>

/* Pixel formats of the application plane. */
#define IMX95_DPU_FMT_RGB565   1
#define IMX95_DPU_FMT_XRGB8888 2
#define IMX95_DPU_FMT_ARGB8888 3

struct imx95_dpu_plane_cfg {
	uint32_t seq;          /* frame number, reported back as shown */
	uintptr_t pa;          /* address of the first pixel, as the DPU reads it */
	uint32_t width;
	uint32_t height;
	uint32_t stride_bytes;
	uint32_t format;       /* IMX95_DPU_FMT_* */
};

struct imx95_dpu_stats {
	uint32_t vsyncs;
	uint32_t app_frames;
	uint32_t sync_lost;    /* FrameGen0 lost its primary sync */
	uint32_t safety_flips;
	uint32_t trigger_waits; /* commits that rode on a trigger not loaded yet */
	uint32_t app_refused;  /* frames outside the app-window (devicetree) */
	uint32_t first_safety_latch_ms;
	uint32_t first_app_latch_ms;
	bool app_plane_enabled;
};

/* The safety plane's two buffers, as on the AM62P: buffer() is the one to
 * draw into next, front() the one the plane scans or will scan once the
 * last flip is loaded. flip() presents buffer() at the next frame start. */
void *imx95_dpu_safety_buffer(const struct device *dev, uint32_t *width, uint32_t *height,
			      uint32_t *stride_bytes);
void *imx95_dpu_safety_front(const struct device *dev);
int imx95_dpu_safety_flip(const struct device *dev);
/* The safety plane's pixels are premultiplied by their alpha (Slint's
 * software renderer writes them so); default: straight alpha. */
int imx95_dpu_safety_premultiplied(const struct device *dev, bool on);
int imx95_dpu_set_app_buffer(const struct device *dev, const struct imx95_dpu_plane_cfg *cfg);
int imx95_dpu_enable_app_plane(const struct device *dev, bool enable);
/* Start or stop FrameGen0 (the panel's timing); the DSI host and the bridge
 * are the panel driver's. */
int imx95_dpu_output_enable(const struct device *dev, bool enable);
/* As am62p_dss_commit_count / _latched_count: every call that writes the
 * planes is one commit; latched_count reaches the count read after a commit
 * once the stream has loaded everything it wrote. latched_count reads
 * ExtDst0's sync-busy bit, so it is current before the interrupt runs. Both
 * wrap; compare with (int32_t)(latched - count) >= 0. */
uint32_t imx95_dpu_commit_count(const struct device *dev);
uint32_t imx95_dpu_latched_count(const struct device *dev);
typedef void (*imx95_dpu_vsync_cb_t)(const struct device *dev, void *user);
/* Called from the DPU interrupt once a frame. */
void imx95_dpu_set_vsync_callback(const struct device *dev, imx95_dpu_vsync_cb_t cb, void *user);
void imx95_dpu_get_stats(const struct device *dev, struct imx95_dpu_stats *out);

#endif

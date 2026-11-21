/* SPDX-License-Identifier: Apache-2.0 */
/* display_port.h on the i.MX 95: the DPU driver (<mcui/imx95_dpu.h>) under
 * the two-plane composition backend (ce_twoplane.h).
 */

#include "display_port.h"
#include "ce_twoplane.h"
#include <mcui/imx95_dpu.h>
#include <zephyr/device.h>

static const struct device *dpu = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static struct ce_twoplane backend;

static int dpu_format(uint32_t ce)
{
	switch (ce) {
	case CE_FORMAT_RGB565:
		return IMX95_DPU_FMT_RGB565;
	case CE_FORMAT_XRGB8888:
		return IMX95_DPU_FMT_XRGB8888;
	case CE_FORMAT_ARGB8888:
		return IMX95_DPU_FMT_ARGB8888;
	default:
		return -1;
	}
}

static bool app_format_ok(uint32_t format)
{
	return dpu_format(format) >= 0;
}

static int set_app_buffer(const struct device *dev, const struct ce_twoplane_buf *buf)
{
	int format = dpu_format(buf->format);

	if (format < 0) {
		return -EINVAL;
	}
	const struct imx95_dpu_plane_cfg cfg = {
		.seq = buf->seq,
		.pa = buf->pa,
		.width = buf->width,
		.height = buf->height,
		.stride_bytes = buf->stride_bytes,
		.format = (uint32_t)format,
	};

	return imx95_dpu_set_app_buffer(dev, &cfg);
}

static const struct ce_twoplane_hw dpu_hw = {
	.app_format_ok = app_format_ok,
	.set_app_buffer = set_app_buffer,
	.enable_app_plane = imx95_dpu_enable_app_plane,
	.safety_flip = imx95_dpu_safety_flip,
	.safety_buffer = imx95_dpu_safety_buffer,
	.safety_front = imx95_dpu_safety_front,
	.safety_premultiplied = imx95_dpu_safety_premultiplied,
	.commit_count = imx95_dpu_commit_count,
	.latched_count = imx95_dpu_latched_count,
	.set_vsync_callback = imx95_dpu_set_vsync_callback,
};

int fw_dpy_init(struct k_sem *wake, const ce_backend_ops **ops, void **ctx)
{
	int rc = ce_twoplane_init(&backend, &dpu_hw, dpu, wake);

	if (rc != 0) {
		return rc;
	}
	*ops = &ce_twoplane_ops;
	*ctx = &backend;
	return 0;
}

uint32_t *fw_dpy_safety_buffer(uint32_t *width, uint32_t *height, uint32_t *stride_bytes)
{
	return imx95_dpu_safety_buffer(dpu, width, height, stride_bytes);
}

uint32_t *fw_dpy_safety_front(void)
{
	return imx95_dpu_safety_front(dpu);
}

int fw_dpy_output_enable(bool on)
{
	return imx95_dpu_output_enable(dpu, on);
}

uint32_t fw_dpy_vsyncs(void)
{
	return backend.vsyncs;
}

void fw_dpy_get_stats(struct fw_dpy_stats *out)
{
	struct imx95_dpu_stats st = {0};

	if (device_is_ready(dpu)) {
		imx95_dpu_get_stats(dpu, &st);
	}
	/* The DPU has no underflow count and no commit timeout; its commits
	 * that rode on a pending trigger are the DSS's go_waits. */
	*out = (struct fw_dpy_stats){
		.vsyncs = st.vsyncs,
		.app_frames = st.app_frames,
		.sync_lost = st.sync_lost,
		.go_waits = st.trigger_waits,
		.safety_flips = st.safety_flips,
		.first_safety_latch_ms = st.first_safety_latch_ms,
		.first_app_latch_ms = st.first_app_latch_ms,
		.app_plane_enabled = st.app_plane_enabled,
	};
}

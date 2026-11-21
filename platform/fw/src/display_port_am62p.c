/* SPDX-License-Identifier: Apache-2.0 */
/* display_port.h on the AM62P: the DSS driver (<mcui/am62p_dss.h>) under the
 * two-plane composition backend (ce_twoplane.h).
 */

#include "display_port.h"
#include "ce_twoplane.h"
#include <mcui/am62p_dss.h>
#include <zephyr/device.h>

static const struct device *dss = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static struct ce_twoplane backend;

static int dss_format(uint32_t ce)
{
	switch (ce) {
	case CE_FORMAT_RGB565:
		return AM62P_DSS_FMT_RGB565;
	case CE_FORMAT_XRGB8888:
		return AM62P_DSS_FMT_XRGB8888;
	case CE_FORMAT_ARGB8888:
		return AM62P_DSS_FMT_ARGB8888;
	default:
		return -1;
	}
}

static bool app_format_ok(uint32_t format)
{
	return dss_format(format) >= 0;
}

static int set_app_buffer(const struct device *dev, const struct ce_twoplane_buf *buf)
{
	int format = dss_format(buf->format);

	if (format < 0) {
		return -EINVAL;
	}
	const struct am62p_dss_plane_cfg cfg = {
		.seq = buf->seq,
		.pa = buf->pa,
		.width = buf->width,
		.height = buf->height,
		.stride_bytes = buf->stride_bytes,
		.format = (uint32_t)format,
	};

	return am62p_dss_set_app_buffer(dev, &cfg);
}

static const struct ce_twoplane_hw dss_hw = {
	.app_format_ok = app_format_ok,
	.set_app_buffer = set_app_buffer,
	.enable_app_plane = am62p_dss_enable_app_plane,
	.safety_flip = am62p_dss_safety_flip,
	.safety_buffer = am62p_dss_safety_buffer,
	.safety_front = am62p_dss_safety_front,
	.safety_premultiplied = am62p_dss_safety_premultiplied,
	.commit_count = am62p_dss_commit_count,
	.latched_count = am62p_dss_latched_count,
	.set_vsync_callback = am62p_dss_set_vsync_callback,
};

int fw_dpy_init(struct k_sem *wake, const ce_backend_ops **ops, void **ctx)
{
	int rc = ce_twoplane_init(&backend, &dss_hw, dss, wake);

	if (rc != 0) {
		return rc;
	}
	*ops = &ce_twoplane_ops;
	*ctx = &backend;
	return 0;
}

uint32_t *fw_dpy_safety_buffer(uint32_t *width, uint32_t *height, uint32_t *stride_bytes)
{
	return am62p_dss_safety_buffer(dss, width, height, stride_bytes);
}

uint32_t *fw_dpy_safety_front(void)
{
	return am62p_dss_safety_front(dss);
}

int fw_dpy_output_enable(bool on)
{
	return am62p_dss_output_enable(dss, on);
}

uint32_t fw_dpy_vsyncs(void)
{
	return backend.vsyncs;
}

void fw_dpy_get_stats(struct fw_dpy_stats *out)
{
	struct am62p_dss_stats st = {0};

	if (device_is_ready(dss)) {
		am62p_dss_get_stats(dss, &st);
	}
	*out = (struct fw_dpy_stats){
		.vsyncs = st.vsyncs,
		.app_frames = st.app_frames,
		.underflows = st.underflows,
		.sync_lost = st.sync_lost,
		.go_timeouts = st.go_timeouts,
		.go_waits = st.go_waits,
		.safety_flips = st.safety_flips,
		.first_safety_latch_ms = st.first_safety_latch_ms,
		.first_app_latch_ms = st.first_app_latch_ms,
		.app_plane_enabled = st.app_plane_enabled,
	};
}

/* SPDX-License-Identifier: Apache-2.0 */
/* display_port.h on the AM62P: the DSS driver (<mcui/am62p_dss.h>) and its
 * composition-engine backend (ce_am62p.h).
 */

#include "display_port.h"
#include "ce_am62p.h"
#include <mcui/am62p_dss.h>
#include <zephyr/device.h>

static const struct device *dss = DEVICE_DT_GET(DT_CHOSEN(zephyr_display));
static struct ce_am62p backend;

int fw_dpy_init(struct k_sem *wake, const ce_backend_ops **ops, void **ctx)
{
	int rc = ce_am62p_init(&backend, dss, wake);

	if (rc != 0) {
		return rc;
	}
	*ops = &ce_am62p_ops;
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

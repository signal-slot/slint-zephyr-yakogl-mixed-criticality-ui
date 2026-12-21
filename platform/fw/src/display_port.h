/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The display hardware under display_hw.c: one output, the application's
 * plane at the bottom and the safety plane on top, presented through the
 * composition engine (compositor.h). One implementation per SoC:
 *
 *   display_port_am62p.c  the AM62P DSS
 *
 * each under the engine's two-plane composition backend (hwlayer-manager's
 * backends/twoplane, through twoplane_zephyr.h).
 *
 * The safety plane has two buffers, the driver's. One is scanned (the front),
 * the other is the one to draw into next (the back); which is which follows
 * the frames the engine has presented, not these calls.
 */
#ifndef MCUI_FW_DISPLAY_PORT_H_
#define MCUI_FW_DISPLAY_PORT_H_

#include <stdbool.h>
#include <stdint.h>
#include <composition_engine.h>
#include <zephyr/kernel.h>

struct fw_dpy_stats {
	uint32_t vsyncs;
	uint32_t app_frames;
	uint32_t underflows;
	uint32_t sync_lost;
	uint32_t go_timeouts;
	uint32_t go_waits;     /* commits that rode on one not latched yet */
	uint32_t safety_flips;
	uint32_t first_safety_latch_ms; /* uptime of the first safety flip's latch, 0: not yet */
	uint32_t first_app_latch_ms;    /* uptime the application plane first came on, 0: not yet */
	bool app_plane_enabled;
};

/* Brings the backend up; wake is given at every vsync. The output stays off
 * until fw_dpy_output_enable. */
int fw_dpy_init(struct k_sem *wake, const ce_backend_ops **ops, void **backend);
/* The back buffer of the safety plane (ARGB8888, premultiplied), and the
 * plane's size and stride. */
uint32_t *fw_dpy_safety_buffer(uint32_t *width, uint32_t *height, uint32_t *stride_bytes);
/* The buffer the safety plane scans from the start. */
uint32_t *fw_dpy_safety_front(void);
int fw_dpy_output_enable(bool on);
/* Vsyncs seen so far, for the A53's vsync message. */
uint32_t fw_dpy_vsyncs(void);
void fw_dpy_get_stats(struct fw_dpy_stats *out);

#endif

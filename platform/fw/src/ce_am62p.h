/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The composition engine's backend for the AM62P DSS (compositor.h): two
 * planes of one video port, through the DSS driver's API (<mcui/am62p_dss.h>),
 * which it wraps without changing.
 *
 *   plane 0, vid    the application's frame, RGB565/XRGB8888/ARGB8888,
 *                   opaque, the whole panel, at the bottom
 *   plane 1, vidl1  the safety layer, ARGB8888 premultiplied, the whole
 *                   panel, on top; its two buffers are the driver's
 *
 * A commit writes what changed (the application buffer, the plane's enable,
 * a safety flip); every write rides on one GO. It is reported latched when
 * the driver's latched count reaches the commit count read after the writes.
 */
#ifndef MCUI_FW_CE_AM62P_H_
#define MCUI_FW_CE_AM62P_H_

#include <stdbool.h>
#include <stdint.h>
#include <composition_engine.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>

#define CE_AM62P_PLANE_APP    0u
#define CE_AM62P_PLANE_SAFETY 1u

struct ce_am62p {
	const struct device *dss;
	struct k_sem *wake;     /* given at every vsync */
	uint32_t width;         /* the panel */
	uint32_t height;
	/* The planes as the commits left them (engine lock). */
	uint32_t app_id;        /* buffer on the application plane */
	uint32_t app_seq;       /* ... and its frame number */
	bool app_on;
	uintptr_t safety_pa;    /* the safety buffer last flipped to, 0: none */
	/* Shared with the vsync interrupt (irq_lock). */
	bool pending;           /* a commit waits for its latch */
	uint64_t pending_sub;
	uint32_t pending_count; /* am62p_dss_commit_count() after its writes */
	bool latched;           /* a latch to report */
	uint64_t latched_sub;
	uint32_t vsyncs;
};

extern const ce_backend_ops ce_am62p_ops;

/* Takes the driver's vsync callback. wake is given at every vsync. */
int ce_am62p_init(struct ce_am62p *b, const struct device *dss, struct k_sem *wake);

#endif

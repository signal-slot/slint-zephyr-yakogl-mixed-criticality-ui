/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The composition engine's backend (compositor.h) for a display driver with
 * two planes on one output, the AM62P DSS and the i.MX 95 DPU alike:
 *
 *   plane 0  the application's frame, RGB565/XRGB8888/ARGB8888 as the driver
 *            takes them, opaque, the whole panel, at the bottom
 *   plane 1  the safety layer, ARGB8888 premultiplied, the whole panel, on
 *            top; its two buffers are the driver's
 *
 * The driver is reached through struct ce_twoplane_hw, which each SoC fills
 * with its calls (display_port_<soc>.c). What the backend needs of them:
 * every call that writes the planes is one commit; the writes of a commit
 * reach the panel together at a frame start, with any later writes made
 * before that frame start; commit_count, read after a commit's writes, is
 * reached by latched_count once they have. A commit is reported latched
 * then. It writes only what changed (the application buffer, the plane's
 * enable, a safety flip).
 */
#ifndef MCUI_FW_CE_TWOPLANE_H_
#define MCUI_FW_CE_TWOPLANE_H_

#include <stdbool.h>
#include <stdint.h>
#include <composition_engine.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>

#define CE_TWOPLANE_PLANE_APP    0u
#define CE_TWOPLANE_PLANE_SAFETY 1u

/* A buffer for the application plane, as the engine registered it. */
struct ce_twoplane_buf {
	uint32_t seq;          /* frame number, reported back as shown */
	uintptr_t pa;
	uint32_t width;
	uint32_t height;
	uint32_t stride_bytes;
	uint32_t format;       /* CE_FORMAT_* */
};

typedef void (*ce_twoplane_vsync_cb_t)(const struct device *dev, void *user);

struct ce_twoplane_hw {
	/* Whether the application plane takes this CE_FORMAT_*. */
	bool (*app_format_ok)(uint32_t format);
	/* Points the application plane at buf; nonzero: refused, nothing written. */
	int (*set_app_buffer)(const struct device *dev, const struct ce_twoplane_buf *buf);
	int (*enable_app_plane)(const struct device *dev, bool enable);
	/* Presents safety_buffer() at the next frame start. */
	int (*safety_flip)(const struct device *dev);
	void *(*safety_buffer)(const struct device *dev, uint32_t *width, uint32_t *height,
			       uint32_t *stride_bytes);
	void *(*safety_front)(const struct device *dev);
	int (*safety_premultiplied)(const struct device *dev, bool on);
	uint32_t (*commit_count)(const struct device *dev);
	uint32_t (*latched_count)(const struct device *dev);
	/* cb runs in the driver's interrupt once a frame. */
	void (*set_vsync_callback)(const struct device *dev, ce_twoplane_vsync_cb_t cb, void *user);
};

struct ce_twoplane {
	const struct ce_twoplane_hw *hw;
	const struct device *dev;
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
	uint32_t pending_count; /* hw->commit_count() after its writes */
	bool latched;           /* a latch to report */
	uint64_t latched_sub;
	uint32_t vsyncs;
};

extern const ce_backend_ops ce_twoplane_ops;

/* Takes the driver's vsync callback. wake is given at every vsync. */
int ce_twoplane_init(struct ce_twoplane *b, const struct ce_twoplane_hw *hw,
		     const struct device *dev, struct k_sem *wake);

#endif

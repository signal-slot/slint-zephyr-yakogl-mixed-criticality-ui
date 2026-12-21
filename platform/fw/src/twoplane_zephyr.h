/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The engine's two-plane backend (hwlayer-manager's backends/twoplane,
 * <ce_twoplane.h>) under Zephyr: its port, and the table of a display
 * driver's calls.
 *
 * The backend knows no operating system: the device is an opaque pointer to
 * it, and what it needs of the system comes through struct ce_twoplane_port.
 * twoplane_zephyr.c fills the port (irq_lock, a semaphore given at every
 * vsync, the compositor's buffer table, device_is_ready).
 * FW_TWOPLANE_HW makes the driver's table: the drivers' calls take a
 * const struct device *, so each goes through a function of the backend's
 * type rather than a cast of the function pointer.
 */
#ifndef MCUI_FW_TWOPLANE_ZEPHYR_H_
#define MCUI_FW_TWOPLANE_ZEPHYR_H_

#include <ce_twoplane.h>
#include <zephyr/device.h>
#include <zephyr/kernel.h>

/* ce_twoplane_init with the firmware's port. wake is given at every vsync.
 * One backend per firmware. Returns 0 or -ENODEV.
 */
int fw_twoplane_init(struct ce_twoplane *b, const struct ce_twoplane_hw *hw,
		     const struct device *dev, struct k_sem *wake);

/*
 * Defines `static const struct ce_twoplane_hw name` over the driver whose
 * calls are drv_safety_flip, drv_commit_count and so on (<mcui/am62p_dss.h>,
 * <mcui/imx95_dpu.h>). format_ok(format) and
 * set_buffer(const struct device *, const struct ce_twoplane_buf *) are the
 * caller's: the formats differ per driver.
 */
#define FW_TWOPLANE_HW(name, drv, format_ok, set_buffer)                                         \
	static int name##_set_app_buffer(const void *dev, const struct ce_twoplane_buf *buf)      \
	{                                                                                          \
		return set_buffer(dev, buf);                                                       \
	}                                                                                          \
	static int name##_enable_app_plane(const void *dev, bool enable)                          \
	{                                                                                          \
		return drv##_enable_app_plane(dev, enable);                                        \
	}                                                                                          \
	static int name##_safety_flip(const void *dev)                                            \
	{                                                                                          \
		return drv##_safety_flip(dev);                                                     \
	}                                                                                          \
	static void *name##_safety_buffer(const void *dev, uint32_t *width, uint32_t *height,     \
					  uint32_t *stride_bytes)                                  \
	{                                                                                          \
		return drv##_safety_buffer(dev, width, height, stride_bytes);                      \
	}                                                                                          \
	static void *name##_safety_front(const void *dev)                                         \
	{                                                                                          \
		return drv##_safety_front(dev);                                                    \
	}                                                                                          \
	static int name##_safety_premultiplied(const void *dev, bool on)                          \
	{                                                                                          \
		return drv##_safety_premultiplied(dev, on);                                        \
	}                                                                                          \
	static uint32_t name##_commit_count(const void *dev)                                      \
	{                                                                                          \
		return drv##_commit_count(dev);                                                    \
	}                                                                                          \
	static uint32_t name##_latched_count(const void *dev)                                     \
	{                                                                                          \
		return drv##_latched_count(dev);                                                   \
	}                                                                                          \
	/* the backend's callback, called from the driver's interrupt */                          \
	static ce_twoplane_vsync_cb_t name##_vsync_cb;                                            \
	static void name##_vsync(const struct device *dev, void *user)                            \
	{                                                                                          \
		name##_vsync_cb(dev, user);                                                        \
	}                                                                                          \
	static void name##_set_vsync_callback(const void *dev, ce_twoplane_vsync_cb_t cb,         \
					      void *user)                                          \
	{                                                                                          \
		name##_vsync_cb = cb;                                                              \
		drv##_set_vsync_callback(dev, name##_vsync, user);                                 \
	}                                                                                          \
	static const struct ce_twoplane_hw name = {                                               \
		.app_format_ok = format_ok,                                                        \
		.set_app_buffer = name##_set_app_buffer,                                           \
		.enable_app_plane = name##_enable_app_plane,                                       \
		.safety_flip = name##_safety_flip,                                                 \
		.safety_buffer = name##_safety_buffer,                                             \
		.safety_front = name##_safety_front,                                               \
		.safety_premultiplied = name##_safety_premultiplied,                               \
		.commit_count = name##_commit_count,                                               \
		.latched_count = name##_latched_count,                                             \
		.set_vsync_callback = name##_set_vsync_callback,                                   \
	}

#endif

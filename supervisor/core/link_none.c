/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform link, stub backend: no platform firmware is connected.
 *
 * For a target whose link to the MCU core does not exist yet (the Verdin
 * iMX8M Plus, where the frames will go to the M7 through the frame ring of
 * <cluster/frame_ring.h>). It lets the Supervisor, the applications and the
 * rich UI build and run without the other core; it is not a simulation of it
 * (link_sim.c runs the platform core) and it is not that ring.
 *
 * What each call does here:
 *   platform_link_init            logs that the link is the stub; no device,
 *                                 no shared memory, no thread
 *   platform_link_send_heartbeat  discarded: nobody monitors this core
 *   platform_link_send_app_status discarded
 *   platform_link_send_frame      the frame is dropped and counted; nothing
 *                                 scans it out
 *   platform_link_get_snapshot    all zeroes: every sensor invalid, scene 0
 *                                 (the meter cluster), input_gen 0, so an
 *                                 input change never retries a faulted app
 *   platform_link_ecg_read        0: no block ever arrives
 *
 * Nothing reports a vsync or a frame on screen either: the compositor paces
 * on its timer (display.c), and display_hw_seq_shown() says every frame handed
 * over has left the screen, which is true of a frame that never reached one;
 * the rich UI therefore keeps drawing into its buffers in turn.
 */
#include "supervisor.h"
#include <zephyr/logging/log.h>
#include <string.h>
#if defined(CONFIG_MCUI_SCANOUT_IMX95)
#include "scanout_imx95.h"
#endif

LOG_MODULE_REGISTER(plat_none, CONFIG_MCUI_LOG_LEVEL);

static uint32_t frames_dropped;

void platform_link_send_heartbeat(uint32_t counter, uint32_t sup_state)
{
	ARG_UNUSED(counter);
	ARG_UNUSED(sup_state);
}

void platform_link_send_app_status(const struct cluster_app_status *st)
{
	ARG_UNUSED(st);
}

void platform_link_send_frame(const struct cluster_frame *f)
{
#if defined(CONFIG_MCUI_SCANOUT_IMX95)
	/* this core scans the panel itself (scanout_imx95.c) */
	scanout_imx95_frame(f);
#else
	ARG_UNUSED(f);
	frames_dropped++;
#endif
}

uint32_t platform_link_frames_dropped(void)
{
	return frames_dropped;
}

#if defined(CONFIG_MCUI_RICH_UI_SLINT) && defined(CONFIG_MCUI_SCANOUT_IMX95)
/* The rich UI's scan-out buffers are in the GPU's window memory, the only
 * memory yakogl's Mali back end renders into (scanout_imx95.c). */
int platform_link_frame_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max)
{
	if (width != PLAT_DISPLAY_W || height != PLAT_DISPLAY_H) {
		return -EINVAL;
	}
	return scanout_imx95_buffers(pa, max);
}
#elif defined(CONFIG_MCUI_RICH_UI_SLINT)
/* The rich UI's scan-out buffers (platform_link_frame_buffers()): nothing
 * scans a frame out, so they are this image's own memory, as on the AM62P.
 * Identity-mapped kernel memory, so a buffer's address is its physical
 * address; written by the GPU only. */
static uint8_t s_fb[PLATFORM_LINK_FRAME_BUFS][PLAT_DISPLAY_W * PLAT_DISPLAY_H * 4] __noinit
	__aligned(4096);
BUILD_ASSERT(CONFIG_KERNEL_VM_BASE == CONFIG_SRAM_BASE_ADDRESS,
	     "frame hand-over assumes an identity-mapped kernel");

int platform_link_frame_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max)
{
	unsigned int n = MIN(max, (unsigned int)PLATFORM_LINK_FRAME_BUFS);

	if (width != PLAT_DISPLAY_W || height != PLAT_DISPLAY_H) {
		return -EINVAL;
	}
	for (unsigned int i = 0; i < n; i++) {
		pa[i] = (uintptr_t)s_fb[i];
	}
	return (int)n;
}
#endif

void platform_link_get_snapshot(struct cluster_snapshot *out)
{
	memset(out, 0, sizeof(*out));
}

int platform_link_ecg_read(uint32_t *cursor, struct cluster_ecg_block *out)
{
	ARG_UNUSED(cursor);
	ARG_UNUSED(out);
	return 0;
}

int platform_link_init(void)
{
#if defined(CONFIG_MCUI_SCANOUT_IMX95)
	LOG_WRN("platform link: none (stub). Frames go to the panel from this core "
		"(Verdin iMX95, X12 LVDS); no safety layer, no sensor values, nobody monitors "
		"the heartbeat");
#else
	LOG_WRN("platform link: none (stub). Frames are rendered and dropped; no safety layer, "
		"no sensor values, nobody monitors the heartbeat");
#endif
	return 0;
}

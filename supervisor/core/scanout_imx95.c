/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The Verdin iMX95's panel, scanned by this core: the stub link's frames
 * shown on the Toradex 10.1" LVDS display on X12 through yakogl's display
 * path (CONFIG_MCUI_SCANOUT_IMX95; scanout_imx95.h).
 *
 * This is the board without its M7 firmware: the A55 owns the display, as
 * Toradex's System Manager configuration gives it, and there is no safety
 * layer. With the M7 the display is the M7's (docs/imx95-m7-display.md) and
 * this file is not built.
 *
 * The buffers. yakogl's Mali back end renders only into its own carve-out;
 * memory the application owns cannot be a render target. The carve-out's
 * last CONFIG_YAKOGL_MALI_WINDOW_BYTES are the image's "window memory",
 * which the GPU reaches and the allocator never hands out: the rich UI's
 * four scan-out buffers and one black buffer are cut from it. It is
 * physically contiguous and not cached for the CPU.
 *
 * The flip. verdin_imx95_display_show() brings the picture up at its first
 * call (the LDB PLL, the DPU, the LDB, the backlight) and afterwards returns
 * once the DPU has taken the new buffer, so the buffer shown before is free
 * when it returns. A frame is therefore on the panel from the return of its
 * show until the return of the next one, and scanout_imx95_seq_shown() is
 * the number of the frame on the panel: the rich UI does not draw into a
 * buffer whose number is not below it.
 *
 * One thread calls in here (the rich UI's), as yakogl's display asks.
 */
#include "supervisor.h"
#include "scanout_imx95.h"
#include <verdin_imx95_display.h>
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <string.h>

LOG_MODULE_REGISTER(scanout_imx95, CONFIG_MCUI_LOG_LEVEL);

/* yakogl's src/osal/zephyr_mali_board.h: the window memory's physical
 * address, the CPU's view (uncached, zeroed once) and its size. Callable
 * before eglInitialize. */
int osal_zephyr_mali_window_mem(uintptr_t *phys, void **cpu, size_t *bytes);

#define SCAN_BYTES ((size_t)PLAT_DISPLAY_W * PLAT_DISPLAY_H * 4)
#define SCAN_BUFS  (PLATFORM_LINK_FRAME_BUFS + 1) /* and the black one */

BUILD_ASSERT(PLAT_DISPLAY_W == VERDIN_IMX95_SCREEN_W && PLAT_DISPLAY_H == VERDIN_IMX95_SCREEN_H,
	     "the Supervisor's panel is not the Verdin iMX95's 1280x800");
BUILD_ASSERT(CONFIG_YAKOGL_MALI_WINDOW_BYTES >= SCAN_BUFS * SCAN_BYTES,
	     "CONFIG_YAKOGL_MALI_WINDOW_BYTES holds four scan-out buffers and a black one");

static uintptr_t s_phys;     /* the window memory, 0: not taken yet */
static int s_mem_rc;
static uint32_t s_seq_shown; /* the frame on the panel */
static bool s_black;         /* the black buffer is on the panel */
static struct scanout_imx95_stats s_stats;

static int window_mem(void)
{
	void *cpu = NULL;
	size_t bytes = 0;

	if (s_phys != 0 || s_mem_rc != 0) {
		return s_mem_rc;
	}
	s_mem_rc = osal_zephyr_mali_window_mem(&s_phys, &cpu, &bytes);
	if (s_mem_rc == 0 && bytes < SCAN_BUFS * SCAN_BYTES) {
		s_mem_rc = -ENOMEM;
	}
	if (s_mem_rc != 0) {
		LOG_ERR("no window memory for the scan-out buffers: %d (%zu bytes)", s_mem_rc,
			bytes);
		s_phys = 0;
		return s_mem_rc;
	}
	LOG_INF("scan-out: %d buffers of %zu bytes at 0x%lx (the Mali window memory)", SCAN_BUFS,
		SCAN_BYTES, (unsigned long)s_phys);
	return 0;
}

int scanout_imx95_buffers(uint64_t *pa, unsigned int max)
{
	unsigned int n = MIN(max, (unsigned int)PLATFORM_LINK_FRAME_BUFS);

	if (window_mem() != 0) {
		return s_mem_rc;
	}
	for (unsigned int i = 0; i < n; i++) {
		pa[i] = s_phys + (uint64_t)i * SCAN_BYTES;
	}
	return (int)n;
}

void scanout_imx95_frame(const struct cluster_frame *f)
{
	uint64_t pa;
	int rc;

	if (window_mem() != 0) {
		s_stats.refused++;
		return;
	}
	if (f->app_alive && f->pa != 0) {
		if (f->width != PLAT_DISPLAY_W || f->height != PLAT_DISPLAY_H ||
		    f->stride_bytes != PLAT_DISPLAY_W * 4 ||
		    f->format != CLUSTER_FRAME_FMT_XRGB8888) {
			s_stats.refused++;
			return;
		}
		pa = f->pa;
	} else {
		/* No rich UI: black, as the application plane is hidden on the
		 * boards with a safety layer. The window memory is zeroed. */
		if (s_black) {
			return;
		}
		pa = s_phys + (uint64_t)PLATFORM_LINK_FRAME_BUFS * SCAN_BYTES;
	}
	rc = verdin_imx95_display_show(pa, PLAT_DISPLAY_W * 4);
	if (rc != 0) {
		if (s_stats.failed++ == 0) {
			LOG_ERR("the panel refused a frame: %d (the display's lines say where)",
				rc);
		}
		s_stats.last_rc = rc;
		return;
	}
	s_black = pa != f->pa || !f->app_alive;
	s_seq_shown = f->seq;
	s_stats.shown++;
}

uint32_t scanout_imx95_seq_shown(void)
{
	return s_seq_shown;
}

void scanout_imx95_get_stats(struct scanout_imx95_stats *out)
{
	*out = s_stats;
}

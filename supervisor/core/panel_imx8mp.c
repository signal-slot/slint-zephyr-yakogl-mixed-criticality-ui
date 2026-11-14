/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The panel of the Verdin iMX8M Plus from cold, with the backlight left off
 * (CONFIG_MCUI_PANEL_COLD).
 *
 * On route 3 nobody has touched the display when this image starts: no
 * U-Boot proper and no Linux ran. The M7 firmware owns the panel from its
 * first flip on, but it only adopts a chain it finds running: it programs
 * neither the media power domains, the clocks, the DSIM nor the bridge, and
 * a read of the LCDIF while MEDIAMIX is unpowered is a bus fault on that
 * core (platform/fw_imx8mp/src/main.c, panel_show). So the A53 brings the
 * chain up, once, and never writes a display register again.
 *
 * How: yakogl's display driver for this chain, called directly. It is a
 * Zephyr device of yakogl's driver/ module (LCDIFv3, MIPI DSIM, the
 * SN65DSI84 on I2C2, the media power domains, PWM3), in this build since the
 * board's devicetree has the chain; imx8mp_display_on() is its whole
 * interface. yakogl's board layer (CONFIG_YAKOGL_BOARD), which its own
 * route-3 image went through, is not used: on this SoC it selects the sample
 * support library (its own fatal handler, the SNVS result record, a panel
 * console that registers as a console driver and owns a frame buffer, a
 * watchdog bounded by a sample's lifetime) and its board_window() and
 * board_show() hand out and flip EGL windows from the GPU carve-out. The
 * Supervisor has its own of each (fault.c, the UART console, gpu_gl.c and
 * rich_ui.c with the ring's buffers, display.c), and two owners of the fatal
 * path or of the windows is not a configuration.
 *
 * The backlight stays off (the driver's BACKLIGHT_ON_FIRST_SHOW): the M7
 * turns PWM3 on itself, after its first flip has latched, so the first lit
 * picture is the rich UI's frame with the safety layer in it. Lit at the
 * bring-up, the panel showed a solid red/pink frame until the first picture
 * (yakogl, 2026-10-21), and lit at the A53's first frame it showed that
 * frame without the M7's elements for the whole M7 boot (2026-10-22).
 *
 * What the LCDIF scans until the M7's first flip is a buffer of this image
 * that nothing ever draws into: .bss, so black. It is never seen behind a
 * dark backlight. It is what the panel shows if there turns out to be no M7
 * and the backlight is lit to say so (sup_panel_backlight_settled()): a lit
 * black panel is "the A53 runs, the M7 does not", a dark one "nothing got as
 * far as the panel". A ring buffer would have done for the bring-up, but lit
 * without an M7 it would show the rich UI being drawn, without a safety layer.
 *
 * On a thread of its own, started before the GPU driver's init (POST_KERNEL
 * 90): of the bring-up's about 95 ms some 85 are sleeps (the bridge's enable,
 * PLL and soft-reset waits, the DSIM's FIFO reset; yakogl, 2026-10-29), which
 * the kernel's start, the GPU's bring-up and the rich UI's first frame then
 * run beside. Cooperative, so it starts at once and not after the init
 * thread's time slice (it was 21 ms late at the init thread's priority).
 */
#include <zephyr/kernel.h>
#include <zephyr/init.h>
#include <zephyr/irq.h>
#include <zephyr/devicetree.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/sys/atomic.h>
#include <zephyr/logging/log.h>

#include <imx8mp_display.h>
#include <m7_mem.h>
#include "panel_imx8mp.h"
#if defined(CONFIG_MCUI_M7_BOOT)
#include "m7_boot.h"
#endif

LOG_MODULE_REGISTER(panel, CONFIG_MCUI_LOG_LEVEL);

BUILD_ASSERT(CONFIG_MCUI_PANEL_COLD_INIT_PRIORITY > CONFIG_YAKOGL_DRV_DISPLAY_IMX8MP_INIT_PRIORITY,
	     "the bring-up calls into the display device, so after its init");

/* One XRGB8888 frame of the panel, never written: black. Page aligned, as
 * the LCDIF's address and for the physical address below. */
static uint8_t panel_fb[M7_FB_BYTES] __aligned(4096);

static atomic_t state = ATOMIC_INIT(SUP_PANEL_PENDING);
static int result;
static uint32_t took_ms;

static K_THREAD_STACK_DEFINE(panel_stack, 8192);
static struct k_thread panel_thread;

enum sup_panel sup_panel_state(void)
{
	return (enum sup_panel)atomic_get(&state);
}

int sup_panel_result(uint32_t *ms)
{
	if (ms != NULL) {
		*ms = took_ms;
	}
	return result;
}

void sup_panel_backlight_settled(void)
{
	imx8mp_display_backlight_on();
}

static void panel_entry(void *a, void *b, void *c)
{
	const int64_t t0 = k_uptime_get();
	uint32_t w = 0, h = 0;
	int rc;

	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	imx8mp_display_geometry(&w, &h);
	if (w != M7_FB_W || h != M7_FB_H) {
		/* The M7 adopts 1280x800 at 32 bpp and nothing else. */
		LOG_ERR("the devicetree's panel is %ux%u; the M7 composites %ux%u", w, h, M7_FB_W,
			M7_FB_H);
		rc = -EINVAL;
	} else {
#if defined(CONFIG_MCUI_M7_BOOT)
		m7_boot_tl_mark(CLUSTER_TL_A53_PANEL_START);
#endif
		rc = imx8mp_display_on(k_mem_phys_addr(panel_fb), M7_FB_W * 4u);
#if defined(CONFIG_MCUI_M7_BOOT)
		/* "up and scanning, backlight off": also when it failed, so
		 * that the time it took is in the page either way */
		m7_boot_tl_mark(CLUSTER_TL_A53_PANEL_ON);
#endif
	}
#if DT_NODE_EXISTS(DT_NODELABEL(i2c2))
	/*
	 * The bridge is written; this image never uses I2C2 again, and the
	 * M7 does (its touch controller is on the same bus, read once its
	 * backlight is on: platform/fw_imx8mp/boards/touch.overlay). The
	 * bus's interrupt line reaches both cores, and this core's driver
	 * handles every interrupt as a step of its own idle transfer, which
	 * failed every M7 transfer with -EIO when it was left on (yakogl's
	 * board run of the restart image). So the line is off in this core's
	 * interrupt controller from here on.
	 */
	irq_disable(DT_IRQ(DT_NODELABEL(i2c2), irq));
#endif
	result = rc;
	took_ms = (uint32_t)(k_uptime_get() - t0);
	if (rc != 0) {
		LOG_ERR("the panel did not come up (%d): the M7 will not be given a frame", rc);
	}
	atomic_set(&state, rc == 0 ? SUP_PANEL_RUNNING : SUP_PANEL_FAILED);
}

static int panel_cold_init(void)
{
	k_thread_create(&panel_thread, panel_stack, K_THREAD_STACK_SIZEOF(panel_stack), panel_entry,
			NULL, NULL, NULL, K_PRIO_COOP(CONFIG_NUM_COOP_PRIORITIES - 2), 0, K_NO_WAIT);
	k_thread_name_set(&panel_thread, "panel_cold");
	return 0;
}
SYS_INIT(panel_cold_init, POST_KERNEL, CONFIG_MCUI_PANEL_COLD_INIT_PRIORITY);

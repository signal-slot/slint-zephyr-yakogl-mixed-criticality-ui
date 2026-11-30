/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform Firmware — MCU R5F.
 *
 * Owns critical values, warnings, the safety display layer and the A53
 * heartbeat monitor.  The portable logic is in lib/platform_core;
 * this file binds it to Zephyr: timing, inputs, watchdog, link and display.
 */

#include "fw.h"
#include <zephyr/logging/log.h>
#include <zephyr/drivers/watchdog.h>
#include <mcui/platform_core.h>
#if defined(CONFIG_MCUI_TISCI_POLL)
#include <mcui/tisci_poll.h>
#endif

LOG_MODULE_REGISTER(mcui_fw, CONFIG_MCUI_FW_LOG_LEVEL);

static struct plat plat;
/* defined, not initialised in main(): the link's thread runs before it */
static K_MUTEX_DEFINE(plat_lock);

struct plat *fw_plat(void)
{
	return &plat;
}

struct plat *fw_plat_get(void)
{
	return &plat;
}

void fw_plat_lock(void)
{
	k_mutex_lock(&plat_lock, K_FOREVER);
}

void fw_plat_unlock(void)
{
	k_mutex_unlock(&plat_lock);
}

void plat_on_a53_lost(struct plat *p)
{
	ARG_UNUSED(p);
	/* Second-stage recovery: the A53 domain is reset through the
	 * TISCI processor-control API of the device manager.  Until that is
	 * wired up, the event is logged and the safety layer switches to
	 * its opaque background on its own.
	 */
	LOG_ERR("A53 heartbeat lost: requesting A53 domain reset (TISCI, Phase 1 TODO)");
}

#if defined(CONFIG_WATCHDOG) && DT_HAS_ALIAS(watchdog0)
static const struct device *wdt = DEVICE_DT_GET(DT_ALIAS(watchdog0));
static int wdt_chan = -1;

static void fw_wdt_setup(void)
{
	struct wdt_timeout_cfg cfg = {
		.window = {.min = 0, .max = 500},
		.flags = WDT_FLAG_RESET_SOC,
	};

	if (!device_is_ready(wdt)) {
		LOG_WRN("watchdog not ready");
		return;
	}
	wdt_chan = wdt_install_timeout(wdt, &cfg);
	if (wdt_chan >= 0) {
		wdt_setup(wdt, WDT_OPT_PAUSE_HALTED_BY_DBG);
	}
}

static void wdt_feed_now(void)
{
	if (wdt_chan >= 0) {
		wdt_feed(wdt, wdt_chan);
	}
}
#else
static void fw_wdt_setup(void)
{
}
static void wdt_feed_now(void)
{
}
#endif

int main(void)
{
	struct plat_inputs in;
	uint64_t now = (uint64_t)k_uptime_get();
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
	int64_t next_render = 0;
	/* the longest pass of the loop below so far, for the start-up timeline */
	uint32_t longest_ms = 0, longest_locked_ms = 0, longest_at_ms = 0;
#endif
	uint32_t ticks = 0;

	LOG_INF("Platform Firmware on %s (tick %d ms)", CONFIG_BOARD_TARGET,
		CONFIG_MCUI_FW_TICK_MS);
	plat_init(&plat, now);
	fw_inputs_init();
	fw_link_init();
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
	if (fw_display_init() != 0) {
		LOG_ERR("display init failed: running without the panel");
	}
#endif
	fw_wdt_setup();

	for (;;) {
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
		uint32_t pass_start = k_uptime_get_32();
#endif
#if defined(CONFIG_MCUI_FW_BRINGUP_DIAG)
		if (ticks < 3) {
			printk("main: iteration %u at %u ms\n", ticks, k_uptime_get_32());
		}
#endif
		fw_inputs_read(&in);

		fw_plat_lock();
		/* The model's time is read with the lock held.  Read before it, the
		 * link thread (above this one, and first in line for the lock) could
		 * stamp a heartbeat later than the time this pass then ticked the
		 * model with, whenever this thread had to wait for the lock.
		 */
		now = (uint64_t)k_uptime_get();
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
		uint32_t locked_start = (uint32_t)now;
#endif
		plat_set_inputs(&plat, &in);
		fw_link_poll(&plat, now);
		bool published = plat_tick(&plat, now);

		fw_inputs_demo(&plat);
		struct cluster_ecg_block blk;

		while (plat_ecg_pop(&plat, &blk)) {
			fw_link_send_ecg(&blk);
		}
		if (published) {
			fw_link_send_snapshot(&plat.snap);
		}
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
		bool due = fw_display_transition_due(&plat);

		if ((int64_t)now >= next_render || due) {
			/* -EBUSY: the back buffer is still on screen; retry next tick */
			if (fw_display_render(&plat) != -EBUSY) {
				next_render = (int64_t)now + 1000 / 30;
			}
		}
#endif
		fw_plat_unlock();
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
		uint32_t locked_ms = k_uptime_get_32() - locked_start;

		fw_display_report(longest_ms, longest_locked_ms, longest_at_ms);
#endif
#if defined(CONFIG_MCUI_TISCI_POLL)
		/* What the device manager refused during the display bring-up, in
		 * one line, once the first pictures are out (tick 20, 200 ms).
		 */
		if (ticks == 20) {
			mcui_tisci_report_refusals();
		}
#endif

		/* The watchdog is fed only while the model and the render loop make progress. */
		wdt_feed_now();
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
		/* everything this pass did but the sleep below */
		uint32_t pass_ms = k_uptime_get_32() - pass_start;

		if (pass_ms > longest_ms) {
			longest_ms = pass_ms;
			longest_locked_ms = locked_ms;
			longest_at_ms = pass_start;
		}
#endif
		if (++ticks % (5000 / CONFIG_MCUI_FW_TICK_MS) == 0) {
			LOG_INF("t=%llu ms a53=%s apps_alive=%d warnings=0x%x safety_frame=%u fuel=%d mL hr=%d",
				(unsigned long long)now, plat.a53_alive ? "alive" : "LOST",
				plat_rich_ui_alive(&plat), plat.snap.warnings, plat.safety_frame,
				plat.fuel_ml, plat.heart_rate);
		}
		k_sleep(K_MSEC(CONFIG_MCUI_FW_TICK_MS));
	}
	return 0;
}

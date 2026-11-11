/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Cortex-A53 Application Supervisor — entry point.
 */

#include "supervisor.h"
#include <zephyr/logging/log.h>
#include <stdio.h>

LOG_MODULE_REGISTER(supervisor, CONFIG_MCUI_LOG_LEVEL);

static uint32_t hb_counter;
static uint32_t sup_state = CLUSTER_SUP_BOOTING;

uint32_t supervisor_state(void)
{
	return sup_state;
}

uint32_t supervisor_heartbeat_counter(void)
{
	return hb_counter;
}

int main(void)
{
	sup_timeline_mark(SUP_TL_MAIN);
	LOG_INF("A53 Supervisor, ABI %u.%u, %s", CLUSTER_ABI_MAJOR, CLUSTER_ABI_MINOR,
		CONFIG_BOARD_TARGET);

	app_runtime_init();
	platform_link_init();
	display_init();
#if defined(CONFIG_MCUI_SD_STORE)
	if (sd_store_init() == 0) {
		int n = sd_store_boot_apps();

		LOG_INF("started %d app(s) from SD", n);
	}
#endif
	/* Auto-start the configured app so a standalone boot shows the full meter
	 * with no shell command.  Do it before the heartbeat loop so it comes up as
	 * early as possible.
	 */
	if (sizeof(CONFIG_MCUI_AUTOSTART_APP) > 1) {
		const struct embedded_pkg *p = embedded_pkg_find(CONFIG_MCUI_AUTOSTART_APP);
		struct app_slot *s = app_slot_get(0);

		if (p != NULL && s != NULL && s->state == CLUSTER_APP_EMPTY) {
			char src[MCUI_SOURCE_MAX];

			snprintf(src, sizeof(src), "embedded:%s", p->name);
			if (app_load(s, p->data, p->len, src) == 0 && app_start(s) == 0) {
				LOG_INF("autostart: %s running", p->name);
			} else {
				LOG_ERR("autostart: %s failed", p->name);
			}
		}
	}

	sup_timeline_mark(SUP_TL_APP);
	sup_state = CLUSTER_SUP_RUNNING;

	for (;;) {
		bool degraded = false;

		sup_timeline_report();

		for (int i = 0; i < MCUI_MAX_APPS; i++) {
			if (app_slot_get(i)->state == CLUSTER_APP_CRASH_LOOP) {
				degraded = true;
			}
		}
		sup_state = degraded ? CLUSTER_SUP_DEGRADED : CLUSTER_SUP_RUNNING;
		platform_link_send_heartbeat(++hb_counter, sup_state);
		/* Re-send the state of occupied slots once a second: the platform
		 * marks every app STOPPED after a heartbeat gap and would otherwise
		 * keep showing "UI DOWN" until the next state change.
		 */
		if (hb_counter % 10 == 0) {
			for (int i = 0; i < MCUI_MAX_APPS; i++) {
				const struct app_slot *s = app_slot_get(i);

				if (s->state != CLUSTER_APP_EMPTY) {
					struct cluster_app_status st;

					app_runtime_fill_status(s, &st);
					platform_link_send_app_status(&st);
				}
			}
		}
		k_sleep(K_MSEC(100));
	}
	return 0;
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * SD card application store tests: swap without reflashing, ABI/signature
 * rejection on the card, A/B activation, trial and rollback.
 */

#include <zephyr/ztest.h>
#include "supervisor.h"

uint32_t supervisor_state(void)
{
	return CLUSTER_SUP_RUNNING;
}

uint32_t supervisor_heartbeat_counter(void)
{
	return 0;
}

/* The Supervisor main loop is not running under ztest: feed the platform heartbeat here. */
static void hb_fn(struct k_work *w)
{
	static uint32_t n;

	platform_link_send_heartbeat(++n, CLUSTER_SUP_RUNNING);
	k_work_reschedule(k_work_delayable_from_work(w), K_MSEC(100));
}
static K_WORK_DELAYABLE_DEFINE(hb_work, hb_fn);

static bool wait_running_version(const char *id, uint32_t major, int timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() < end) {
		struct app_slot *s = app_slot_by_id(id);

		if (s && s->state == CLUSTER_APP_RUNNING && s->manifest.version[0] == major) {
			return true;
		}
		k_sleep(K_MSEC(20));
	}
	return false;
}

ZTEST(sd_update, test_1_boot_from_sd)
{
	zassert_true(wait_running_version("hello", 1, 3000), "hello v1 not running from SD");
	struct app_slot *s = app_slot_by_id("hello");

	zassert_true(strstr(s->source, "/SD:/apps/hello/a/") != NULL, "source %s", s->source);
}

ZTEST(sd_update, test_2_swap_package_without_reflash)
{
	/* operator copies a new package to slot b and activates it */
	zassert_equal(sd_store_stage("hello_v2", "hello", 'b'), 0);
	zassert_equal(sd_store_activate("hello", 'b'), 0);
	zassert_equal(sd_store_reload("hello"), 0);
	zassert_true(wait_running_version("hello", 2, 3000), "hello v2 not running");
	struct app_slot *s = app_slot_by_id("hello");

	zassert_true(s->trial, "new slot should be on trial");
	/* survives the stability window -> trial cleared */
	k_sleep(K_MSEC(CONFIG_MCUI_APP_STABLE_MS + 500));
	zassert_false(s->trial, "trial not cleared after stable run");
}

ZTEST(sd_update, test_3_bad_signature_on_card_falls_back)
{
	zassert_equal(sd_store_stage("hello_badsig", "hello", 'a'), 0);
	zassert_equal(sd_store_activate("hello", 'a'), 0);
	(void)sd_store_reload("hello");
	/* slot a is rejected, boot falls back to the known-good slot b (v2) */
	zassert_true(wait_running_version("hello", 2, 3000), "no fallback to slot b");
}

ZTEST(sd_update, test_4_crash_loop_during_trial_rolls_back)
{
	zassert_equal(sd_store_stage("hello_crash", "hello", 'a'), 0);
	zassert_equal(sd_store_activate("hello", 'a'), 0);
	zassert_equal(sd_store_reload("hello"), 0);
	zassert_true(wait_running_version("hello", 3, 3000), "v3 (crashing) not started");
	/* 3 faults with backoff 0.5 + 1 + 2 s, then rollback to slot b */
	zassert_true(wait_running_version("hello", 2, 20000), "no rollback to v2");
	struct app_slot *s = app_slot_by_id("hello");

	zassert_false(s->trial);
}

ZTEST(sd_update, test_5_app_data_store)
{
	uint8_t out[8] = {0};

	zassert_equal(sd_store_data_write("hello", "counter", "\x01\x02\x03", 3), 3);
	zassert_equal(sd_store_data_read("hello", "counter", out, sizeof(out)), 3);
	zassert_equal(out[2], 3);
}

static void *suite_setup(void)
{
	app_runtime_init();
	platform_link_init();
	display_init();
	k_work_reschedule(&hb_work, K_NO_WAIT);
	zassert_equal(sd_store_init(), 0, "SD mount failed");
	sd_store_boot_apps();
	return NULL;
}

ZTEST_SUITE(sd_update, NULL, suite_setup, NULL, NULL, NULL);

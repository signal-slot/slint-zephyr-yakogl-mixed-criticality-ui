/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Isolation, fault containment, resource reclamation and restart policy
 * tests for the A53 Supervisor.
 */

#include <zephyr/ztest.h>
#include <zephyr/sys/sys_heap.h>
#include "supervisor.h"

extern struct k_heap _system_heap;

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

static struct app_slot *load_embedded(const char *name, int *rc_out)
{
	const struct embedded_pkg *p = embedded_pkg_find(name);

	zassert_not_null(p, "embedded package %s", name);
	struct app_slot *s = app_slot_get(0);

	if (s->state != CLUSTER_APP_EMPTY) {
		app_unload(s);
	}
	int rc = app_load(s, p->data, p->len, name);

	if (rc == 0) {
		rc = app_start(s);
	}
	if (rc_out) {
		*rc_out = rc;
	}
	return s;
}

static bool wait_state(struct app_slot *s, enum cluster_app_state st, int timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() < end) {
		if (s->state == st) {
			return true;
		}
		k_sleep(K_MSEC(10));
	}
	return s->state == st;
}

static bool wait_fault(struct app_slot *s, uint32_t n, int timeout_ms)
{
	int64_t end = k_uptime_get() + timeout_ms;

	while (k_uptime_get() < end) {
		if (s->fault_count >= n &&
		    (s->state == CLUSTER_APP_WAIT_RESTART || s->state == CLUSTER_APP_CRASH_LOOP ||
		     s->state == CLUSTER_APP_STOPPED)) {
			return true;
		}
		k_sleep(K_MSEC(10));
	}
	return false;
}

static size_t heap_free(void)
{
	struct sys_memory_stats st;

	sys_heap_runtime_stats_get(&_system_heap.heap, &st);
	return st.free_bytes;
}

static void assert_reclaimed(struct app_slot *s)
{
	struct app_runtime_stats st;

	app_runtime_stats(&st);
	zassert_equal(st.stacks_in_use, 0, "stacks still in use: %u", st.stacks_in_use);
	zassert_is_null(s->ext, "extension not unloaded");
	zassert_equal(s->gpu_ctx_mask, 0, "gpu contexts not destroyed");
	zassert_equal(s->caps, 0, "capabilities not revoked");
}

/* ---------------------------------------------------------------- */

ZTEST(supervisor, test_signature_rejected)
{
	int rc;
	struct app_slot *s;

	s = load_embedded("hello_badsig", &rc);
	zassert_equal(rc, -EACCES, "bad signature accepted (%d)", rc);
	zassert_equal(s->state, CLUSTER_APP_REJECTED);
	s = load_embedded("hello_badelf", &rc);
	zassert_equal(rc, -EILSEQ, "modified ELF accepted (%d)", rc);
	s = load_embedded("hello_badkey", &rc);
	zassert_equal(rc, -ENOKEY, "unknown key accepted (%d)", rc);
	app_unload(s);
}

ZTEST(supervisor, test_abi_mismatch_rejected)
{
	int rc;
	struct app_slot *s = load_embedded("hello_abi2", &rc);

	zassert_equal(rc, -ENOTSUP, "ABI 2.0 package accepted (%d)", rc);
	app_unload(s);
}

ZTEST(supervisor, test_good_package_runs_unprivileged)
{
	int rc;
	struct app_slot *s = load_embedded("hello", &rc);

	zassert_equal(rc, 0, "load/start failed (%d)", rc);
	zassert_true(s->threads[0].used);
	zassert_true((s->threads[0].thread.base.user_options & K_USER) != 0, "app thread is privileged");
	k_sleep(K_MSEC(600));
	zassert_equal(s->state, CLUSTER_APP_RUNNING);
	zassert_true(s->frames_presented > 0, "app presented no frames");
	struct display_stats ds;

	display_get_stats(&ds);
	zassert_true(ds.app_frames_used > 0, "the app's frames never reached the display");
	app_unload(s);
}

ZTEST(supervisor, test_memfault_terminates_only_the_app)
{
	int rc;
	struct app_slot *s;

	/* warm-up: first-use allocations (kernel object tables, log state) are not leaks */
	s = load_embedded("t_memfault", &rc);
	zassert_equal(rc, 0);
	zassert_true(wait_fault(s, 1, 3000));
	app_unload(s);
	size_t before = heap_free();

	s = load_embedded("t_memfault", &rc);

	zassert_equal(rc, 0);
	zassert_true(wait_fault(s, 1, 3000), "no fault observed (state %s)", app_state_name(s->state));
	zassert_equal(s->state, CLUSTER_APP_WAIT_RESTART);
	assert_reclaimed(s);
	/* the platform side keeps running: new snapshots keep arriving */
	struct cluster_snapshot a, b;

	platform_link_get_snapshot(&a);
	k_sleep(K_MSEC(400));
	platform_link_get_snapshot(&b);
	zassert_true(b.gen > a.gen, "platform model stopped publishing");
	zassert_true(b.safety_bg_opaque, "safety background should hide the dead app frame");
	app_unload(s);
	zassert_equal(heap_free(), before, "heap leaked %zu B", before - heap_free());
}

ZTEST(supervisor, test_mmio_access_denied)
{
	int rc;
	struct app_slot *s = load_embedded("t_mmio", &rc);

	zassert_equal(rc, 0);
	zassert_true(wait_fault(s, 1, 3000), "MMIO write did not fault");
	assert_reclaimed(s);
	app_unload(s);
}

ZTEST(supervisor, test_stack_overflow_contained)
{
	int rc;
	struct app_slot *s = load_embedded("t_stackoverflow", &rc);

	zassert_equal(rc, 0);
	zassert_true(wait_fault(s, 1, 5000), "stack overflow did not fault");
	assert_reclaimed(s);
	app_unload(s);
}

ZTEST(supervisor, test_capabilities_enforced)
{
	int rc;
	struct app_slot *s = load_embedded("t_nocap", &rc);

	zassert_equal(rc, 0);
	/* the app exits with 42 only if every ungranted service returned -EPERM */
	zassert_true(wait_state(s, CLUSTER_APP_STOPPED, 3000), "app did not exit (state %s)",
		     app_state_name(s->state));
	zassert_equal(s->last_exit_code, 42, "unexpected exit code %d", s->last_exit_code);
	zassert_equal(s->fault_count, 0);
	app_unload(s);
}

ZTEST(supervisor, test_clean_exit_and_terminate_notice)
{
	int rc;
	struct app_slot *s = load_embedded("t_exit", &rc);

	zassert_equal(rc, 0);
	zassert_true(wait_state(s, CLUSTER_APP_STOPPED, 3000));
	zassert_equal(s->last_exit_code, 7);
	assert_reclaimed(s);
	app_unload(s);

	s = load_embedded("hello", &rc);
	zassert_equal(rc, 0);
	k_sleep(K_MSEC(200));
	app_request_terminate(s, 1000);
	zassert_equal(s->state, CLUSTER_APP_STOPPED);
	zassert_equal(s->last_exit_code, 0, "hello did not honour the terminate notice");
	zassert_equal(s->fault_count, 0);
	app_unload(s);
}

ZTEST(supervisor, test_divzero_from_real_input_and_input_triggered_retry)
{
	int rc;
	struct plat *p = platform_sim_state();

	p->fuel_ml = 0;
	p->input_gen++;
	k_sleep(K_MSEC(120));
	struct app_slot *s = load_embedded("t_divzero", &rc);

	zassert_equal(rc, 0);
	zassert_true(wait_fault(s, 1, 3000), "division by zero did not fault");
	zassert_equal(s->state, CLUSTER_APP_WAIT_RESTART);
	uint32_t restarts = s->restart_count;

	/* refuel: an input-state change must retry immediately, well before the backoff */
	p->fuel_ml = 2500;
	p->input_gen++;
	int64_t t0 = k_uptime_get();

	/* The retried app may run and exit within one poll interval, so watch the
	 * restart counter rather than trying to catch the RUNNING state itself.
	 */
	while (s->restart_count <= restarts && s->clean_exits == 0 && k_uptime_get() - t0 < 400) {
		k_sleep(K_MSEC(5));
	}
	zassert_true(s->restart_count > restarts || s->clean_exits > 0,
		     "no immediate retry after input change");
	zassert_true(k_uptime_get() - t0 < 400, "retry took the full backoff");
	/* with fuel present the same code runs through and exits cleanly */
	int64_t end = k_uptime_get() + 2000;

	while (k_uptime_get() < end && s->clean_exits == 0) {
		k_sleep(K_MSEC(10));
	}
	zassert_true(s->clean_exits > 0, "app did not complete after refuel");
	zassert_equal(s->fault_count, 1);
	app_unload(s);
}

ZTEST(supervisor, test_no_restart_while_the_panel_is_touched)
{
	int rc;
	struct plat *p = platform_sim_state();

	p->fuel_ml = 0;
	p->input_gen++;
	k_sleep(K_MSEC(120));
	app_touch_state(true);
	struct app_slot *s = load_embedded("t_divzero", &rc);

	zassert_equal(rc, 0);
	zassert_true(wait_fault(s, 1, 3000), "division by zero did not fault");
	uint32_t restarts = s->restart_count;

	/* past the longest backoff (earlier tests may have raised this slot's):
	 * held while the finger is down */
	k_sleep(K_MSEC(CONFIG_MCUI_APP_RESTART_BACKOFF_MS * 16 + 200));
	zassert_equal(s->restart_count, restarts, "restarted while the panel was touched");
	zassert_equal(s->state, CLUSTER_APP_WAIT_RESTART);

	/* the release starts it at once */
	app_touch_state(false);
	int64_t t0 = k_uptime_get();

	while (s->restart_count <= restarts && k_uptime_get() - t0 < 400) {
		k_sleep(K_MSEC(5));
	}
	zassert_true(s->restart_count > restarts, "no restart after the release");
	p->fuel_ml = 2500;
	p->input_gen++;
	k_sleep(K_MSEC(200));
	app_unload(s);
}

ZTEST(supervisor, test_repeated_crashes_do_not_leak)
{
	int rc;
	const int cycles = 40;
	size_t before = heap_free();
	struct app_runtime_stats st0, st1;

	app_runtime_stats(&st0);
	for (int i = 0; i < cycles; i++) {
		struct app_slot *s = load_embedded("t_memfault", &rc);

		zassert_equal(rc, 0, "cycle %d: load failed (%d)", i, rc);
		zassert_true(wait_fault(s, 1, 3000), "cycle %d: no fault", i);
		app_unload(s);
	}
	app_runtime_stats(&st1);
	zassert_equal(st1.loads_ok - st0.loads_ok, cycles);
	zassert_equal(st1.stacks_in_use, 0);
	zassert_equal(heap_free(), before, "heap drifted by %d B after %d crash cycles",
		      (int)before - (int)heap_free(), cycles);
}

ZTEST(supervisor, test_crash_loop_detection_and_backoff)
{
	int rc;
	struct app_slot *s = load_embedded("t_memfault", &rc);

	zassert_equal(rc, 0);
	/* backoff 500,1000,2000,4000 -> at least 4 faults within ~8.5 s, crash loop at 5 */
	zassert_true(wait_fault(s, 2, 3000));
	int64_t t1 = k_uptime_get();

	zassert_true(wait_fault(s, 3, 3000));
	int64_t gap = k_uptime_get() - t1;

	zassert_true(gap >= 900, "backoff not applied (gap %lld ms)", gap);
	zassert_true(wait_fault(s, CONFIG_MCUI_CRASH_LOOP_COUNT, 20000));
	zassert_equal(s->state, CLUSTER_APP_CRASH_LOOP, "state %s", app_state_name(s->state));
	app_unload(s);
}

static void *suite_setup(void)
{
	app_runtime_init();
	platform_link_init();
	display_init();
	k_work_reschedule(&hb_work, K_NO_WAIT);
	k_sleep(K_MSEC(100));
	return NULL;
}

ZTEST_SUITE(supervisor, NULL, suite_setup, NULL, NULL, NULL);

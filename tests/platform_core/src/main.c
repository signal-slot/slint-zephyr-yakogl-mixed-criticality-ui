/* SPDX-License-Identifier: Apache-2.0 */
/* platform core model tests */
#include <zephyr/ztest.h>
#include <mcui/platform_core.h>
#include <string.h>

static struct plat p;
static int a53_lost_calls;

void plat_on_a53_lost(struct plat *pp)
{
	ARG_UNUSED(pp);
	a53_lost_calls++;
}

static void run(uint64_t *t, uint32_t ms)
{
	for (uint32_t i = 0; i < ms; i += 10) {
		*t += 10;
		plat_tick(&p, *t);
	}
}

ZTEST(platform_core, test_fuel_runs_out_and_refuels)
{
	uint64_t t = 0;
	struct plat_inputs in = {.ignition = true, .accel_pct = 100};

	plat_init(&p, t);
	plat_set_inputs(&p, &in);
	uint32_t gen0 = p.input_gen;

	run(&t, 20000);
	zassert_true(p.speed_kmh_x10 > 1000, "vehicle did not accelerate (%d)", p.speed_kmh_x10);
	zassert_true(p.fuel_ml < PLAT_TANK_ML);
	run(&t, 200000);
	zassert_equal(p.fuel_ml, 0, "tank not empty after 220 s of full throttle");
	zassert_true(p.snap.warnings & CLUSTER_WARN_FUEL_EMPTY);
	zassert_true(p.snap.warnings & CLUSTER_WARN_ENGINE);
	zassert_false(p.engine_running);
	run(&t, 60000);
	zassert_equal(p.speed_kmh_x10, 0, "vehicle did not coast to a stop");
	uint32_t gen1 = p.input_gen;

	zassert_true(gen1 > gen0, "input gen unchanged over an empty-tank transition");
	in.accel_pct = 0;
	in.nozzle_inserted = true;
	plat_set_inputs(&p, &in);
	run(&t, 3000);
	zassert_true(p.fuel_ml > 0, "refuel failed");
	zassert_true(p.input_gen > gen1, "refuel did not bump input gen");
	zassert_equal(p.trip_since_refuel_m, 0);
}

ZTEST(platform_core, test_lead_off_invalidates_only_ecg_values)
{
	uint64_t t = 0;
	struct plat_inputs in = {.simulator_connected = true, .lead_attached = 0x7,
				 .sim_heart_rate = 80, .sim_spo2 = 96};

	plat_init(&p, t);
	plat_set_inputs(&p, &in);
	run(&t, 500);
	zassert_true(p.snap.sensors[CLUSTER_SENSOR_HEART_RATE_BPM].flags & CLUSTER_SENSOR_VALID);
	in.lead_attached = 0x1; /* only RA left */
	plat_set_inputs(&p, &in);
	run(&t, 500);
	zassert_false(p.snap.sensors[CLUSTER_SENSOR_HEART_RATE_BPM].flags & CLUSTER_SENSOR_VALID,
		      "HR still valid with one electrode");
	zassert_true(p.snap.sensors[CLUSTER_SENSOR_HEART_RATE_BPM].flags & CLUSTER_SENSOR_STALE);
	zassert_true(p.snap.sensors[CLUSTER_SENSOR_SPO2_PCT].flags & CLUSTER_SENSOR_VALID,
		     "SpO2 (separate probe) must stay valid");
	zassert_true(p.snap.warnings & CLUSTER_WARN_LEAD_OFF);
	zassert_true(p.snap.warnings & CLUSTER_WARN_SIGNAL_INVALID);
	zassert_true(p.buzzer_pattern != 0, "no alarm on lead off");
	struct cluster_ecg_block b;
	bool got = false;

	while (plat_ecg_pop(&p, &b)) {
		got = true;
	}
	zassert_true(got);
	zassert_equal(b.lead_mask, 0x1);
	char s[8];

	plat_format_value(&p.snap.sensors[CLUSTER_SENSOR_HEART_RATE_BPM], 1, s, sizeof(s));
	zassert_equal(strcmp(s, "--"), 0, "stale value displayed as '%s'", s);
}

ZTEST(platform_core, test_heartbeat_loss_detected)
{
	uint64_t t = 0;
	struct cluster_heartbeat hb = {.counter = 1};

	plat_init(&p, t);
	plat_heartbeat(&p, &hb, t);
	zassert_true(p.a53_alive);
	run(&t, 1000);
	zassert_true(p.a53_alive);
	run(&t, 1000);
	zassert_false(p.a53_alive, "heartbeat loss not detected");
	zassert_equal(a53_lost_calls, 1, "recovery hook not called");
	zassert_true(p.snap.safety_bg_opaque);
}

/* The link thread stamps a heartbeat with its own reading of the clock, which
 * can be later than the time the main loop read before it ticks the model.
 */
ZTEST(platform_core, test_heartbeat_newer_than_tick_is_not_a_loss)
{
	uint64_t t = 5000;
	struct cluster_heartbeat hb = {.counter = 1};
	struct cluster_app_status app = {.slot = 0, .state = CLUSTER_APP_RUNNING};
	int lost_before = a53_lost_calls;

	plat_init(&p, t);
	plat_heartbeat(&p, &hb, t);
	plat_app_status(&p, &app);
	run(&t, 100);
	/* the heartbeat arrives 7 ms after the main loop read the clock */
	plat_heartbeat(&p, &hb, t + 17);
	t += 10;
	plat_tick(&p, t);
	zassert_true(p.a53_alive, "a heartbeat newer than the tick was taken for a loss");
	zassert_true(plat_rich_ui_alive(&p), "the application was marked stopped");
	zassert_equal(a53_lost_calls, lost_before, "recovery hook called");
	/* and a real loss is still found, counted from that heartbeat */
	run(&t, 1500);
	zassert_true(p.a53_alive);
	run(&t, 100);
	zassert_false(p.a53_alive, "heartbeat loss not detected");
}

ZTEST(platform_core, test_format_value)
{
	char s[16];
	struct cluster_sensor_value v = {.value = 1234, .flags = CLUSTER_SENSOR_VALID};

	plat_format_value(&v, 10, s, sizeof(s));
	zassert_equal(strcmp(s, "123.4"), 0, "%s", s);
	v.value = -5;
	plat_format_value(&v, 1, s, sizeof(s));
	zassert_equal(strcmp(s, "-5"), 0, "%s", s);
	v.flags = 0;
	plat_format_value(&v, 1, s, sizeof(s));
	zassert_equal(strcmp(s, "--"), 0);
}

ZTEST_SUITE(platform_core, NULL, NULL, NULL, NULL, NULL);

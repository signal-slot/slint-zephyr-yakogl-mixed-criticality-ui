/* SPDX-License-Identifier: Apache-2.0 */

#include <mcui/platform_core.h>
#include <string.h>

#define CLAMP(v, lo, hi) ((v) < (lo) ? (lo) : ((v) > (hi) ? (hi) : (v)))

static void set_sensor(struct plat *p, enum cluster_sensor_id id, int32_t value, bool valid)
{
	struct cluster_sensor_value *s = &p->snap.sensors[id];

	if (valid) {
		s->value = value;
		s->flags = CLUSTER_SENSOR_VALID;
		s->timestamp_ms = p->now_ms;
	} else {
		/* A value that lost its signal is never presented as current. */
		s->flags = (s->flags & CLUSTER_SENSOR_VALID) ? CLUSTER_SENSOR_STALE : s->flags;
		s->flags &= ~CLUSTER_SENSOR_VALID;
	}
}

void plat_init(struct plat *p, uint64_t now_ms)
{
	memset(p, 0, sizeof(*p));
	p->now_ms = now_ms;
	p->last_tick_ms = now_ms;
	p->last_publish_ms = now_ms;
	p->fuel_ml = PLAT_TANK_ML;
	p->in.sim_heart_rate = 72;
	p->in.sim_spo2 = 97;
	p->in.lead_attached = 0x7;
	p->spo2 = 97;
	p->heart_rate = 72;
	p->resp_rate = 16;
	p->scene_override = -1;
	p->a53_alive = false;
	p->hb_last_ms = now_ms;
	p->snap.input_gen = 1;
	p->input_gen = 1;
}

void plat_set_inputs(struct plat *p, const struct plat_inputs *in)
{
	struct plat_inputs a = *in, b = p->in;

	if (in->pedal_auto && b.pedal_auto) {
		/* the autonomous drive cycle moves the pedal every tick: not an
		 * operator input, so it must not look like one */
		a.accel_pct = 0;
		b.accel_pct = 0;
	}
	if (memcmp(&a, &b, sizeof(a)) != 0) {
		p->input_gen++;
	}
	p->in = *in;
}

static bool ecg_leads_valid(const struct plat *p)
{
	/* Lead I needs RA (bit0) and LA (bit1); we require at least two electrodes. */
	uint8_t m = p->in.lead_attached & 0x7;
	int n = (m & 1) + ((m >> 1) & 1) + ((m >> 2) & 1);

	return p->in.simulator_connected && n >= 2;
}

/* Synthetic PQRST: phase in 0..65535 of one beat, returns microvolt-ish units */
static int16_t ecg_sample(uint32_t phase)
{
	int32_t x = (int32_t)(phase >> 6); /* 0..1023 */
	int32_t v = 0;

	/* P wave */
	if (x >= 100 && x < 180) {
		int32_t t = x - 140;
		v = 300 - (t * t) / 6;
		if (v < 0) {
			v = 0;
		}
	}
	/* QRS */
	if (x >= 250 && x < 262) {
		v = -400;
	} else if (x >= 262 && x < 290) {
		v = 4000 - ((x - 276) * (x - 276)) * 22;
		if (v < -600) {
			v = -600;
		}
	} else if (x >= 290 && x < 300) {
		v = -700 + (x - 290) * 70;
	}
	/* T wave */
	if (x >= 420 && x < 560) {
		int32_t t = x - 490;
		v = 800 - (t * t) / 6;
		if (v < 0) {
			v = 0;
		}
	}
	return (int16_t)v;
}

static void ecg_push_block(struct plat *p, const struct cluster_ecg_block *b)
{
	uint32_t next = (p->ecg_q_tail + 1) % PLAT_ECG_QUEUE;

	if (next == p->ecg_q_head) {
		/* full: drop the oldest */
		p->ecg_q_head = (p->ecg_q_head + 1) % PLAT_ECG_QUEUE;
	}
	p->ecg_q[p->ecg_q_tail] = *b;
	p->ecg_q_tail = next;
}

bool plat_ecg_pop(struct plat *p, struct cluster_ecg_block *out)
{
	if (p->ecg_q_head == p->ecg_q_tail) {
		return false;
	}
	*out = p->ecg_q[p->ecg_q_head];
	p->ecg_q_head = (p->ecg_q_head + 1) % PLAT_ECG_QUEUE;
	return true;
}

static void medical_tick(struct plat *p, uint32_t dt_ms)
{
	static struct cluster_ecg_block cur;
	static uint32_t cur_n;
	bool valid = ecg_leads_valid(p);
	uint32_t hr = p->in.sim_heart_rate ? p->in.sim_heart_rate : 60;

	/* generate samples at PLAT_ECG_RATE_HZ */
	p->ecg_sample_accum_ms_x1000 += dt_ms * PLAT_ECG_RATE_HZ;
	while (p->ecg_sample_accum_ms_x1000 >= 1000) {
		p->ecg_sample_accum_ms_x1000 -= 1000;
		/* phase advance per sample: 65536 * hr / 60 / rate */
		p->ecg.phase += (65536U * hr) / (60U * PLAT_ECG_RATE_HZ);
		p->ecg.phase &= 0xFFFF;
		int16_t s = p->in.simulator_connected ? ecg_sample(p->ecg.phase) : 0;
		static const int16_t gain[CLUSTER_ECG_LEADS] = {100, 120, 60};

		for (int l = 0; l < CLUSTER_ECG_LEADS; l++) {
			bool have = p->in.simulator_connected && (p->in.lead_attached & (1U << l));

			cur.samples[l][cur_n] = have ? (int16_t)((s * gain[l]) / 100) : 0;
		}
		cur_n++;
		if (cur_n == CLUSTER_ECG_BLOCK_SAMPLES) {
			cur.seq = ++p->ecg.seq;
			cur.sample_rate_hz = PLAT_ECG_RATE_HZ;
			cur.lead_mask = p->in.simulator_connected ? (p->in.lead_attached & 0x7) : 0;
			ecg_push_block(p, &cur);
			cur_n = 0;
		}
	}

	p->heart_rate = valid ? (int32_t)hr : p->heart_rate;
	p->spo2 = p->in.simulator_connected ? p->in.sim_spo2 : p->spo2;
	p->resp_rate = valid ? 12 + (int32_t)(hr / 20) : p->resp_rate;

	set_sensor(p, CLUSTER_SENSOR_HEART_RATE_BPM, p->heart_rate, valid);
	set_sensor(p, CLUSTER_SENSOR_RESP_RATE, p->resp_rate, valid);
	/* SpO2 comes from a separate probe: it stays valid while the simulator is connected. */
	set_sensor(p, CLUSTER_SENSOR_SPO2_PCT, p->spo2, p->in.simulator_connected);
	set_sensor(p, CLUSTER_SENSOR_LEAD_STATUS,
		   p->in.simulator_connected ? (p->in.lead_attached & 0x7) : 0, true);
}

static void vehicle_tick(struct plat *p, uint32_t dt_ms)
{
	bool was_empty = (p->fuel_ml == 0);

	p->engine_running = p->in.ignition && p->fuel_ml > 0;

	/* speed dynamics in 0.1 km/h; accelerations in 0.1 km/h per second.
	 * Drive force is proportional to the pedal, drag grows with v^2, so the
	 * speed settles where they balance: 100 % -> ~200 km/h, 50 % -> ~135 km/h,
	 * 20 % -> ~75 km/h, instead of pinning at the clamp.
	 */
	int32_t v0 = p->speed_kmh_x10;
	int32_t drag = (p->engine_running ? 20 : 50) + (v0 * v0) / 14286;
	int32_t dv_per_s;

	if (p->in.accel_pct < 0) {
		dv_per_s = -600 * (-p->in.accel_pct) / 100 - drag; /* braking */
	} else if (p->engine_running && p->in.accel_pct > 0) {
		dv_per_s = 300 * p->in.accel_pct / 100 - drag;
	} else {
		dv_per_s = -drag; /* idling or coasting */
	}
	/* dv_per_s is in 0.1 km/h per second; integrate at 0.0001 km/h resolution so
	 * small accelerations are not lost to integer truncation at 10 ms ticks.
	 */
	p->speed_acc += dv_per_s * (int32_t)dt_ms;
	p->speed_acc = CLAMP(p->speed_acc, 0, 2200 * 1000);
	p->speed_kmh_x10 = p->speed_acc / 1000;

	/* distance: mm = v(0.1km/h) * dt(ms) / 36 */
	p->odo_frac_mm += p->speed_kmh_x10 * (int32_t)dt_ms / 36;
	int32_t dm = p->odo_frac_mm / 1000;

	p->odo_frac_mm -= dm * 1000;
	p->odometer_m += dm;
	p->trip_since_refuel_m += dm;

	/* fuel: 0.32 mL per metre plus 3 mL/s idle while the engine runs.  Still
	 * far above a real car (the 4 L demo tank must run dry within a few
	 * minutes at full throttle), but the gauge no longer drains in a minute.
	 */
	if (p->engine_running) {
		p->fuel_frac_ml_x1000 -= dm * 320 + 3 * (int32_t)dt_ms;
	}
	/* refuel: nozzle inserted while stationary */
	if (p->in.nozzle_inserted && p->speed_kmh_x10 == 0) {
		p->fuel_frac_ml_x1000 += PLAT_REFUEL_ML_PER_S * (int32_t)dt_ms;
	}
	while (p->fuel_frac_ml_x1000 <= -1000) {
		p->fuel_frac_ml_x1000 += 1000;
		p->fuel_ml--;
	}
	while (p->fuel_frac_ml_x1000 >= 1000) {
		p->fuel_frac_ml_x1000 -= 1000;
		p->fuel_ml++;
	}
	if (p->fuel_ml < 0) {
		p->fuel_ml = 0;
		p->fuel_frac_ml_x1000 = 0;
	}
	if (p->fuel_ml > PLAT_TANK_ML) {
		p->fuel_ml = PLAT_TANK_ML;
		p->fuel_frac_ml_x1000 = 0;
	}
	if (was_empty && p->fuel_ml > 0) {
		/* the vehicle became drivable again: this is an input-driven state change */
		p->trip_since_refuel_m = 0;
		p->input_gen++;
	}
	if (!was_empty && p->fuel_ml == 0) {
		p->input_gen++;
	}

	/* gear */
	int32_t v = p->speed_kmh_x10;

	if (!p->in.ignition) {
		p->gear = 0;
	} else if (v < 10) {
		p->gear = p->engine_running ? 1 : 0;
	} else if (v < 200) {
		p->gear = 1;
	} else if (v < 400) {
		p->gear = 2;
	} else if (v < 600) {
		p->gear = 3;
	} else if (v < 900) {
		p->gear = 4;
	} else if (v < 1300) {
		p->gear = 5;
	} else {
		p->gear = 6;
	}
	/* ~3000 rpm at each shift point, ~4500 rpm at 200 km/h in 6th */
	p->rpm = p->engine_running ? 800 + (v * 11) / (p->gear > 0 ? p->gear : 1) : 0;

	/* indicator blink */
	p->indicator_blink_ms += dt_ms;
	if (p->indicator_blink_ms >= 500) {
		p->indicator_blink_ms -= 500;
		p->indicator_phase = !p->indicator_phase;
	}

	bool ign = p->in.ignition;

	set_sensor(p, CLUSTER_SENSOR_SPEED_KMH_X10, p->speed_kmh_x10, ign);
	set_sensor(p, CLUSTER_SENSOR_GEAR, p->gear, ign);
	set_sensor(p, CLUSTER_SENSOR_FUEL_ML, p->fuel_ml, ign);
	set_sensor(p, CLUSTER_SENSOR_FUEL_TANK_ML, PLAT_TANK_ML, true);
	set_sensor(p, CLUSTER_SENSOR_ODOMETER_M, p->odometer_m, true);
	set_sensor(p, CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M, p->trip_since_refuel_m, ign);
	set_sensor(p, CLUSTER_SENSOR_INDICATOR,
		   (p->in.indicator_left ? 1 : 0) | (p->in.indicator_right ? 2 : 0), ign);
	set_sensor(p, CLUSTER_SENSOR_ENGINE_RPM, p->rpm, ign);
}

static uint32_t evaluate_warnings(const struct plat *p)
{
	uint32_t w = 0;

	if (p->in.ignition) {
		if (p->fuel_ml == 0) {
			w |= CLUSTER_WARN_FUEL_EMPTY | CLUSTER_WARN_ENGINE;
		} else if (p->fuel_ml < PLAT_FUEL_LOW_ML) {
			w |= CLUSTER_WARN_FUEL_LOW;
		}
	}
	if (p->in.simulator_connected) {
		if ((p->in.lead_attached & 0x7) != 0x7) {
			w |= CLUSTER_WARN_LEAD_OFF;
		}
		if (!ecg_leads_valid(p)) {
			w |= CLUSTER_WARN_SIGNAL_INVALID;
		} else if (p->heart_rate > 120 || p->heart_rate < 50) {
			w |= CLUSTER_WARN_HR_LIMIT;
		}
		if (p->spo2 < 90) {
			w |= CLUSTER_WARN_SPO2_LOW;
		}
	}
	if (!plat_rich_ui_alive(p)) {
		w |= CLUSTER_WARN_APP_DOWN;
	}
	return w;
}

bool plat_rich_ui_alive(const struct plat *p)
{
	if (!p->a53_alive) {
		return false;
	}
	for (uint32_t i = 0; i < p->n_apps; i++) {
		if (p->apps[i].state == CLUSTER_APP_RUNNING) {
			return true;
		}
	}
	return false;
}

void plat_heartbeat(struct plat *p, const struct cluster_heartbeat *hb, uint64_t now_ms)
{
	p->hb_counter = hb->counter;
	p->hb_last_ms = now_ms;
	p->a53_alive = true;
}

enum plat_scene plat_scene(const struct plat *p)
{
	if (p->scene_override >= 0) {
		return (enum plat_scene)p->scene_override;
	}
	return (enum plat_scene)p->scene_auto;
}

void plat_app_status(struct plat *p, const struct cluster_app_status *st)
{
	/* The design follows the application that was brought up last; a fault or
	 * restart of that app keeps its design, so the safety values stay put while
	 * it is away.
	 */
	if (st->state == CLUSTER_APP_LOADED || st->state == CLUSTER_APP_RUNNING) {
		p->scene_auto = strncmp(st->app_id, "medmon", 6) == 0 ? PLAT_SCENE_MEDICAL : PLAT_SCENE_CLUSTER;
	}
	for (uint32_t i = 0; i < p->n_apps; i++) {
		if (p->apps[i].slot == st->slot) {
			p->apps[i] = *st;
			return;
		}
	}
	if (p->n_apps < 4) {
		p->apps[p->n_apps++] = *st;
	}
}

bool plat_tick(struct plat *p, uint64_t now_ms)
{
	uint32_t dt = (uint32_t)(now_ms - p->last_tick_ms);

	if (dt == 0) {
		return false;
	}
	if (dt > 1000) {
		dt = 1000; /* guard against a stalled scheduler */
	}
	p->now_ms = now_ms;
	p->last_tick_ms = now_ms;

	vehicle_tick(p, dt);
	medical_tick(p, dt);

	/* A53 liveness.  The heartbeat's stamp can be later than this tick's: the
	 * link thread takes its own time and may run between the caller reading
	 * the clock and calling here (it did whenever the caller waited for the
	 * platform lock).  The unsigned difference then wrapped to a huge age and
	 * a live A53 was declared lost; a heartbeat from "the future" is fresh.
	 */
	if (p->a53_alive && now_ms > p->hb_last_ms &&
	    (now_ms - p->hb_last_ms) > PLAT_HEARTBEAT_TIMEOUT_MS) {
		p->a53_alive = false;
		p->a53_lost_events++;
		for (uint32_t i = 0; i < p->n_apps; i++) {
			p->apps[i].state = CLUSTER_APP_STOPPED;
		}
		plat_on_a53_lost(p);
	}

	p->snap.warnings = evaluate_warnings(p);
	p->buzzer_pattern = (p->snap.warnings & (CLUSTER_WARN_LEAD_OFF | CLUSTER_WARN_HR_LIMIT |
						  CLUSTER_WARN_SPO2_LOW)) ? 1 : 0;

	if (now_ms - p->last_publish_ms >= PLAT_SNAPSHOT_PERIOD_MS) {
		p->last_publish_ms = now_ms;
		p->snap.gen++;
		p->snap.input_gen = p->input_gen;
		p->snap.safety_frame = p->safety_frame;
		p->snap.safety_bg_opaque = plat_rich_ui_alive(p) ? 0 : 1;
		p->snap.a53_alive = p->a53_alive ? 1 : 0;
		p->snap.scene = (uint8_t)plat_scene(p);
		return true;
	}
	return false;
}

void plat_format_value(const struct cluster_sensor_value *v, int divisor, char *buf, size_t len)
{
	if (len == 0) {
		return;
	}
	if (!(v->flags & CLUSTER_SENSOR_VALID)) {
		/* never show a stale number as if it were current */
		const char *s = "--";
		size_t i = 0;

		while (s[i] && i + 1 < len) {
			buf[i] = s[i];
			i++;
		}
		buf[i] = '\0';
		return;
	}

	int32_t val = v->value;
	bool neg = val < 0;
	uint32_t a = neg ? (uint32_t)(-val) : (uint32_t)val;
	char tmp[16];
	int n = 0;

	if (divisor > 1) {
		uint32_t ip = a / divisor;
		uint32_t fp = a % divisor;

		tmp[n++] = (char)('0' + fp % 10);
		tmp[n++] = '.';
		a = ip;
	}
	do {
		tmp[n++] = (char)('0' + a % 10);
		a /= 10;
	} while (a && n < (int)sizeof(tmp) - 1);
	if (neg && n < (int)sizeof(tmp) - 1) {
		tmp[n++] = '-';
	}
	size_t o = 0;

	while (n > 0 && o + 1 < len) {
		buf[o++] = tmp[--n];
	}
	buf[o] = '\0';
}

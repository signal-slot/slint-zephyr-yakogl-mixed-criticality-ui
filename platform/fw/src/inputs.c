/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Physical inputs: gpio-keys (nozzle, electrode leads) via the Zephyr input
 * subsystem on the SoM; shell overrides everywhere.
 */

#include "fw.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#if defined(CONFIG_INPUT)
#include <zephyr/input/input.h>
#endif

LOG_MODULE_REGISTER(fw_inputs, CONFIG_MCUI_FW_LOG_LEVEL);

static struct plat_inputs phys;
static struct plat_inputs ovr;
static bool ovr_on;
static struct k_spinlock lock;

#if defined(CONFIG_INPUT)
static void input_cb(struct input_event *evt, void *user_data)
{
	ARG_UNUSED(user_data);
	k_spinlock_key_t key = k_spin_lock(&lock);

	switch (evt->code) {
	case INPUT_KEY_0:
		phys.nozzle_inserted = evt->value != 0;
		break;
	case INPUT_KEY_1:
	case INPUT_KEY_2:
	case INPUT_KEY_3: {
		uint8_t bit = BIT(evt->code - INPUT_KEY_1);

		phys.lead_attached = evt->value ? (phys.lead_attached | bit) : (phys.lead_attached & ~bit);
		break;
	}
	default:
		break;
	}
	k_spin_unlock(&lock, key);
}
INPUT_CALLBACK_DEFINE(NULL, input_cb, NULL);
#endif

int fw_inputs_init(void)
{
	phys.ignition = true;
	phys.simulator_connected = true;
	phys.lead_attached = 0x7;
	phys.sim_heart_rate = 72;
	phys.sim_spo2 = 97;
	/* The vehicle model runs on this core regardless of the rich UI; in demo
	 * mode the autonomous drive cycle (fw_inputs_demo) supplies the throttle
	 * from power-on, so the car is already moving with no shell command.
	 */
	return 0;
}

void fw_inputs_read(struct plat_inputs *in)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	*in = ovr_on ? ovr : phys;
	k_spin_unlock(&lock, key);
}

void fw_inputs_override(const struct plat_inputs *in, bool enable)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	if (in) {
		ovr = *in;
	}
	ovr_on = enable;
	k_spin_unlock(&lock, key);
}

/* Demo autopilot: when the tank runs dry and the car has rolled to a stop,
 * insert the nozzle until full, then resume the previous pedal position.  It
 * only edits the input set that is currently active, so the model itself stays
 * honest (refuelling is still an input event, input_gen advances as usual).
 */
static bool demo_on = IS_ENABLED(CONFIG_MCUI_FW_DEMO_AUTOREFUEL);
static bool demo_auto_drive = IS_ENABLED(CONFIG_MCUI_FW_DEMO_AUTOREFUEL);
static enum { DEMO_DRIVE, DEMO_REFUEL } demo_state;

/* Autonomous drive cycle: a repeating throttle profile so the speed keeps
 * moving across the whole range (a constant pedal just settles at terminal
 * velocity).  (time in seconds within the loop, target pedal -100..100), with
 * linear interpolation between points for smooth needle motion.
 */
static int8_t drive_cycle_accel(uint64_t now_ms)
{
	static const struct { uint16_t t; int8_t a; } pts[] = {
		{0, 25}, {6, 95}, {16, 60}, {24, 30}, {30, -55}, {37, 20},
		{45, 90}, {54, 45}, {60, 25},
	};
	uint32_t period = pts[ARRAY_SIZE(pts) - 1].t;
	uint32_t ts = (uint32_t)((now_ms / 1000) % period);

	for (size_t i = 1; i < ARRAY_SIZE(pts); i++) {
		if (ts < pts[i].t) {
			int span = pts[i].t - pts[i - 1].t;
			int frac = (int)ts - pts[i - 1].t;

			return (int8_t)(pts[i - 1].a + (pts[i].a - pts[i - 1].a) * frac / span);
		}
	}
	return pts[0].a;
}

void fw_inputs_demo_manual(void)
{
	demo_auto_drive = false; /* the operator took the pedal (plat set accel) */
}

void fw_inputs_demo_enable(bool on)
{
	demo_on = on;
	demo_auto_drive = on; /* 'plat demo on' resumes the autonomous drive cycle */
}

bool fw_inputs_demo_enabled(void)
{
	return demo_on;
}

/* -a..a and back over `period_ms`, a triangle: smooth enough at these rates */
static int32_t tri(uint32_t t_ms, uint32_t period_ms, int32_t a)
{
	uint32_t x = t_ms % period_ms;
	uint32_t v = x < period_ms / 2u ? x : period_ms - x;

	return -a + (int32_t)((4u * (uint32_t)a * v) / period_ms);
}

void fw_inputs_demo(const struct plat *p)
{
	if (!demo_on) {
		return;
	}
	k_spinlock_key_t key = k_spin_lock(&lock);
	struct plat_inputs *in = ovr_on ? &ovr : &phys;

	/*
	 * The simulated patient breathes and its heart rate wanders, as a
	 * patient's does: a monitor whose numbers never move looks stopped
	 * (owner, 2026-11-07). The ECG's beat spacing follows the heart rate
	 * (platform_core.c), so the numbers and the traces stay one patient.
	 * Values the operator set from the shell (an override) are left alone.
	 */
	if (!ovr_on) {
		in->sim_heart_rate = (uint16_t)(72 + tri(p->now_ms, 23000u, 5));
		in->sim_spo2 = (uint8_t)(97 + tri(p->now_ms, 37000u, 1));
	}

	switch (demo_state) {
	case DEMO_DRIVE:
		in->pedal_auto = demo_auto_drive;
		if (demo_auto_drive) {
			in->ignition = true;
			in->accel_pct = drive_cycle_accel(p->now_ms);
		}
		/* empty tank + stopped -> refuel */
		if (p->fuel_ml == 0 && p->speed_kmh_x10 == 0 && in->ignition) {
			in->accel_pct = 0;
			in->nozzle_inserted = true;
			demo_state = DEMO_REFUEL;
		}
		break;
	case DEMO_REFUEL:
		if (p->fuel_ml >= PLAT_TANK_ML) {
			in->nozzle_inserted = false;
			demo_state = DEMO_DRIVE; /* drive cycle resumes next tick */
		}
		break;
	}
	k_spin_unlock(&lock, key);
}

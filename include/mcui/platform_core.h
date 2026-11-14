/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform core: the portable part of the R5F Platform Firmware.
 *
 * Owns the safety-relevant state (fuel, speed, gear, warnings, electrode
 * status, vital signs), the A53 heartbeat monitor and the safety display
 * renderer.  Has no dependency on Zephyr so the same code runs on the MCU
 * R5F, inside the QEMU A53 image as an in-process simulation, and in
 * native unit tests.
 */
#ifndef MCUI_PLATFORM_CORE_H_
#define MCUI_PLATFORM_CORE_H_

#include <stdint.h>
#include <stdbool.h>
#include <cluster/abi.h>
#include <cluster/ipc.h>
#include <cluster/ui_layout.h>

#ifdef __cplusplus
extern "C" {
#endif

#define PLAT_TANK_ML         4000     /* small tank so the demo reaches 0 L quickly */
#define PLAT_REFUEL_ML_PER_S 400
#define PLAT_FUEL_LOW_ML     800
#define PLAT_HEARTBEAT_TIMEOUT_MS 1500
#define PLAT_SNAPSHOT_PERIOD_MS 50
#define PLAT_ECG_RATE_HZ     250
#define PLAT_ECG_QUEUE       8

/* Physical inputs as seen by the R5F (buttons, GPIOs, simulator). */
struct plat_inputs {
	/* meter cluster */
	bool ignition;
	int8_t accel_pct;          /* -100 (brake) .. 100 */
	bool pedal_auto;           /* accel_pct comes from the platform's own drive
				    * cycle, not from an operator: its changes alone
				    * do not advance input_gen (which is what lets a
				    * faulted app retry at once on an input change) */
	bool indicator_left;
	bool indicator_right;
	bool nozzle_inserted;      /* model fuel nozzle present in the filler */
	/* medical monitor */
	bool simulator_connected;  /* ECG simulator powered and connected */
	uint8_t lead_attached;     /* bit n => electrode n attached */
	uint16_t sim_heart_rate;   /* simulator setting */
	uint8_t sim_spo2;
};

struct plat_ecg_gen {
	uint32_t phase;            /* in 1/65536 of a beat */
	uint32_t seq;
};

struct plat {
	struct plat_inputs in;
	uint64_t now_ms;
	uint64_t last_tick_ms;
	uint64_t last_publish_ms;

	/* vehicle model */
	int32_t speed_kmh_x10;
	int32_t speed_acc;          /* 0.0001 km/h accumulator for sub-tick acceleration */
	int32_t gear;
	int32_t fuel_ml;
	int32_t fuel_frac_ml_x1000; /* sub-millilitre accumulator */
	int32_t odometer_m;
	int32_t odo_frac_mm;
	int32_t trip_since_refuel_m;
	int32_t rpm;
	bool engine_running;
	uint32_t indicator_blink_ms;
	bool indicator_phase;

	/* medical model */
	int32_t heart_rate;
	int32_t spo2;
	int32_t resp_rate;
	struct plat_ecg_gen ecg;
	struct cluster_ecg_block ecg_q[PLAT_ECG_QUEUE];
	uint32_t ecg_q_head, ecg_q_tail;
	uint32_t ecg_sample_accum_ms_x1000;

	/* A53 monitoring */
	uint32_t hb_counter;
	uint64_t hb_last_ms;
	bool a53_alive;
	uint32_t a53_lost_events;
	struct cluster_app_status apps[4];
	uint32_t n_apps;

	/* outputs */
	struct cluster_snapshot snap;
	uint32_t input_gen;
	uint32_t safety_frame;
	bool app_ever_alive;   /* a full-UI app has run at least once this boot */
	uint32_t buzzer_pattern;   /* 0 = silent */
	int8_t scene_override;     /* -1 auto (from the running app), else enum plat_scene */
	int8_t scene_auto;         /* design of the app that last reported LOADED/RUNNING */
};

/* Which design the safety layer draws: chosen from the application the
 * Supervisor reports (a medical monitor app selects the medical layout),
 * or forced from the shell.
 */
enum plat_scene {
	PLAT_SCENE_CLUSTER = 0,
	PLAT_SCENE_MEDICAL = 1,
};
enum plat_scene plat_scene(const struct plat *p);

void plat_init(struct plat *p, uint64_t now_ms);
/* Apply a new input state.  Bumps input_gen only when something changed. */
void plat_set_inputs(struct plat *p, const struct plat_inputs *in);
/* Advance the models to now_ms. Returns true when a new snapshot was published. */
bool plat_tick(struct plat *p, uint64_t now_ms);
/* A53 heartbeat received. */
void plat_heartbeat(struct plat *p, const struct cluster_heartbeat *hb, uint64_t now_ms);
/* App status update from the Supervisor. */
void plat_app_status(struct plat *p, const struct cluster_app_status *st);
/* Pop the oldest queued ECG block. Returns false if empty. */
bool plat_ecg_pop(struct plat *p, struct cluster_ecg_block *out);
/* true while the rich-UI app is alive (per Supervisor report) */
bool plat_rich_ui_alive(const struct plat *p);
/* Hook implemented by the firmware: A53 heartbeat lost -> recovery action. */
void plat_on_a53_lost(struct plat *p);

/*
 * Panel size of the shared design: the layout's (<cluster/ui_layout.h>, UI_W x
 * UI_H), so the build's one panel selection (CONFIG_CLUSTER_PANEL_1280X800 or
 * CLUSTER_PANEL_1280X800, else 1024x600) is also the size of everything
 * declared with these two.  The safety layer itself is drawn from
 * platform/fw/ui/safety.slint by Slint's software renderer on the R5F; the
 * hand-written C renderer that used to draw it was removed on 2026-09-21.
 */
#define PLAT_DISPLAY_W UI_W
#define PLAT_DISPLAY_H UI_H

/* Format a sensor value for display: "--" when invalid. */
void plat_format_value(const struct cluster_sensor_value *v, int divisor, char *buf, size_t len);

#ifdef __cplusplus
}
#endif

#endif /* MCUI_PLATFORM_CORE_H_ */

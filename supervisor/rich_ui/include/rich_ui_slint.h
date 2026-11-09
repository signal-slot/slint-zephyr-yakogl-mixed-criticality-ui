/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The rich UI's Slint program (supervisor/rich_ui, a Rust staticlib): the
 * meter cluster and the medical monitor, drawn by Slint's FemtoVG renderer
 * through the caller's current OpenGL ES 2.0 context. The caller
 * (supervisor/core/rich_ui.c) owns EGL, the buffers and the hand-over to the
 * safety core; this library only draws.
 *
 * Both designs leave the safety-critical elements to the safety layer
 * (platform/fw/ui/safety.slint): the speed, gear, READY, fuel gauge and
 * telltales of the cluster, the vital values, their tiles and the alarm pills
 * of the monitor. The values are still passed in, for what the rich UI derives
 * from them (the dial bands, the fuel colour), but never drawn here.
 *
 * Every function is called from one thread only (Slint's
 * unsafe-single-threaded contract). The library allocates from
 * slint_heap_alloc/slint_heap_free and prints through printk, both supplied
 * by the caller.
 */
#ifndef MCUI_RICH_UI_SLINT_H_
#define MCUI_RICH_UI_SLINT_H_

#include <stdint.h>
#include <cluster/frame_ring.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef const void *(*rich_ui_get_proc_fn)(const char *name);

/* The two designs (the safety layer's `scene`, enum plat_scene). */
#define RICH_UI_SCENE_CLUSTER 0
#define RICH_UI_SCENE_MEDICAL 1

/* The first render's Slint clock: every animation of the state set before it
 * has finished (yakogl's Slint sample, FRAME2_CLOCK_MS). */
#define RICH_UI_FIRST_CLOCK_MS 1000u

/* The medical monitor's patient, as the safety core publishes it. */
#define RICH_UI_PATIENT_HR_VALID       (1u << 0)
#define RICH_UI_PATIENT_SPO2_VALID     (1u << 1)
#define RICH_UI_PATIENT_RESP_VALID     (1u << 2)
#define RICH_UI_PATIENT_LEAD_OFF       (1u << 3)
#define RICH_UI_PATIENT_SIGNAL_INVALID (1u << 4)
#define RICH_UI_PATIENT_HR_LIMIT       (1u << 5)
#define RICH_UI_PATIENT_SPO2_LOW       (1u << 6)
#define RICH_UI_PATIENT_BLINK          (1u << 7)   /* the alarm's flash phase */

struct rich_ui_patient {
	int32_t hr;          /* bpm */
	int32_t spo2;        /* % */
	int32_t resp;        /* breaths / min */
	int32_t lead_mask;   /* ECG leads I..III shown as configured, bit per lead */
	int32_t cursor_x;    /* sweep cursor in the channel viewbox, -1 = none */
	uint32_t flags;      /* RICH_UI_PATIENT_* */
	uint32_t time_ms;    /* the clock shown in the patient bar */
	uint32_t frame;      /* the footer's frame number */
};

/* The platform and the component, made once, with the car at rest and the
 * patient unknown, at Slint clock 0. Nothing is drawn. Returns 0, or 1
 * set_platform failed, 2 the component was not built, 3 show failed. */
int rich_ui_slint_init(rich_ui_get_proc_fn get_proc, uint32_t width, uint32_t height);

/* Select the design: RICH_UI_SCENE_CLUSTER or RICH_UI_SCENE_MEDICAL. */
void rich_ui_slint_set_scene(int32_t scene);

/* The vehicle the safety core publishes (the cluster's properties).
 * `frame` is the footer's frame number. */
void rich_ui_slint_set_vehicle(const struct cluster_vehicle_state *v, uint32_t frame);

/* The patient (the medical monitor's properties). */
void rich_ui_slint_set_patient(const struct rich_ui_patient *p);

/* One waveform channel (0 ECG I, 1 ECG II, 2 ECG III, 3 SpO2 pleth,
 * 4 respiration) as SVG path commands in the channel's viewbox
 * (Layout.md-wave-cmd-w x md-wave-cmd-h, MD_WAVE_CMD_W x MD_WAVE_CMD_H). Returns 0, or 1 the
 * component does not exist yet, 2 not UTF-8, 3 no such channel. */
int rich_ui_slint_set_wave(int32_t channel, const char *commands);

/* One frame into the current GL context at Slint clock `clock_ms` (the
 * animations' time; RICH_UI_FIRST_CLOCK_MS for the first frame, rising from
 * there). The caller swaps. Returns 0, or init's codes, 4 no window adapter,
 * 5 the renderer failed. */
int rich_ui_slint_render(rich_ui_get_proc_fn get_proc, uint32_t width, uint32_t height,
			 uint32_t clock_ms);

#ifdef __cplusplus
}
#endif

#endif /* MCUI_RICH_UI_SLINT_H_ */

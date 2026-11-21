/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_FW_H_
#define MCUI_FW_H_

#include <zephyr/kernel.h>
#include <mcui/platform_core.h>
#include <cluster/ipc.h>

/* link backend */
int fw_link_init(void);
void fw_link_send_snapshot(const struct cluster_snapshot *s);
void fw_link_send_ecg(const struct cluster_ecg_block *b);
/* Drain incoming messages into the model. Returns number handled. */
int fw_link_poll(struct plat *p, uint64_t now_ms);

/* inputs backend */
int fw_inputs_init(void);
void fw_inputs_read(struct plat_inputs *in);
/* demo autopilot (auto refuel when empty and stopped) */
void fw_inputs_demo(const struct plat *p);
void fw_inputs_demo_enable(bool on);
void fw_inputs_demo_manual(void); /* operator set the pedal: pause the auto drive cycle */
bool fw_inputs_demo_enabled(void);
/* shell/test override of physical inputs */
void fw_inputs_override(const struct plat_inputs *in, bool enable);

void fw_link_send_touch(const struct cluster_touch *t);
void fw_link_send_vsync(const struct cluster_vsync *v);
/* the platform model owned by main.c (take fw_plat_lock() around use) */
struct plat *fw_plat_get(void);

struct fw_link_stats {
	uint32_t doorbells;    /* mailbox interrupts */
	uint32_t drains;       /* RX thread wake-ups that found messages */
	uint32_t frames_rx;    /* FRAME messages received */
	uint32_t frames_skipped; /* older frames dropped in favour of a newer one */
	uint32_t max_hb_gap_ms;  /* longest interval between heartbeats */
	uint32_t max_drain_gap_ms; /* longest interval between RX thread wake-ups */
	uint32_t hb_rx;
};
void fw_link_get_stats(struct fw_link_stats *out);

/* hardware display path (CONFIG_MCUI_FW_DISPLAY_DSS) */
struct am62p_dss_stats;
int fw_display_init(void);
int fw_display_render(struct plat *p); /* -EBUSY when deferred */
/* The application's picture came on or went away since the last render, or
 * the dark panel's wait for it ran out: the layer has to follow now, not at
 * its next 30 Hz slot.  Call it on every pass: it is also where the wait's
 * deadline is looked at. */
bool fw_display_transition_due(const struct plat *p);
/* Prints this core's start-up timeline once, when the application's first
 * picture is on the panel; call it without the platform lock (a console line
 * is milliseconds).  The caller gives its longest loop pass so far: how long,
 * how much of that with the platform lock held, and the uptime it began at. */
void fw_display_report(uint32_t longest_pass_ms, uint32_t longest_pass_locked_ms,
		       uint32_t longest_pass_at_ms);
/* Slint software renderer for the safety layer (CONFIG_MCUI_FW_SLINT):
 * display_slint.c. init once the DSS is up; render returns 1 when it drew
 * into buf, 0 when nothing changed, <0 on error. */
int fw_display_slint_init(uint32_t w, uint32_t h);
int fw_display_slint_render(struct plat *p, uint32_t *buf, uint32_t stride_px, bool full,
			    bool alive);
/* The rectangles that render drew into, x, y, w, h each, in window
 * coordinates: what a caller that composites the layer itself has to look at.
 * Returns the count, or <0 before init. */
int fw_display_slint_dirty(uint32_t *rects, uint32_t max);
/* One buffer kept between frames (true) or two swapped (false, the default). */
void fw_display_slint_reused_buffer(bool on);
/* The background without an application: the flat bottom colour (true) or
 * the gradient (safety.slint flat-background). */
void fw_display_slint_flat_background(bool on);
/* The application under the layer draws the fuel gauge: the layer draws it
 * only while none is alive (safety.slint app-draws-fuel). */
void fw_display_slint_app_draws_fuel(bool on);
/* The cluster's background picture alone, opaque, into the whole of buf: for a
 * firmware that renders it once for another core to draw under its UI (the
 * i.MX8MP M7). 1 when it drew, <=0 otherwise. */
int fw_display_slint_render_background(uint32_t *buf, uint32_t stride_px);
/* Called on every refused UI allocation (alloc_failed, its size) and every
 * message the Slint crate logs, a panic included (its length). Weak no-op. */
void fw_display_slint_distress(bool alloc_failed, size_t size);
uint32_t fw_display_render_deferred(void);
/* The first picture (first_picture.h): where it stands, in words, and the
 * uptime the backlight went on (0 = still dark). */
void fw_display_first_picture(const char **state, uint32_t *backlight_ms);
void fw_display_on_frame(const struct cluster_frame *f);
void fw_display_stats(uint32_t *safety_frames, struct am62p_dss_stats *dss_stats,
		      struct cluster_frame *frame);


struct plat *fw_plat(void);
void fw_plat_lock(void);
void fw_plat_unlock(void);

#endif

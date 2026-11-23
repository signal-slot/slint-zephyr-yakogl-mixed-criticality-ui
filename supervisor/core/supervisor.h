/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * A53 Application Supervisor — internal interfaces.
 */
#ifndef MCUI_SUPERVISOR_H_
#define MCUI_SUPERVISOR_H_

#include <zephyr/kernel.h>
#include <zephyr/app_memory/mem_domain.h>
#include <zephyr/llext/llext.h>
#include <cluster/abi.h>
#include <cluster/ipc.h>
#include <mcui/pkg.h>
#include <mcui/platform_core.h>
#include <mcui/app_api.h>

#define MCUI_MAX_APPS        CONFIG_MCUI_MAX_APPS
#define MCUI_MAX_APP_THREADS CONFIG_MCUI_MAX_APP_THREADS
#define MCUI_SOURCE_MAX      64
#define MCUI_FAULT_HISTORY   8

struct app_thread {
	struct k_thread thread;
	k_thread_stack_t *stack;
	size_t stack_size;
	bool used;
};

struct app_slot {
	uint8_t index;
	enum cluster_app_state state;
	struct mcui_pkg_manifest manifest;
	char source[MCUI_SOURCE_MAX];   /* where the package came from */

	/* package bytes are kept for the lifetime of the slot so a restart does
	 * not depend on the SD card still being present.
	 */
	uint8_t *pkg_buf;
	size_t pkg_len;

	struct llext *ext;
	bool ext_in_domain;
	struct k_mem_domain domain;
	bool domain_ready;   /* domain is initialised (fresh per incarnation) */

	struct k_mem_partition *heap_part;
	struct k_mem_partition *surf_part;
	struct cluster_app_context *ctx;   /* at the start of the heap partition */
	uint8_t *heap_base;
	size_t heap_size;
	uint16_t *surface;
	size_t surface_size;

	struct app_thread threads[MCUI_MAX_APP_THREADS];
	uint64_t caps;
	struct k_event events;
	struct k_msgq input_q;
	char input_q_buf[16 * sizeof(struct cluster_input_event)];

	/* display: the frame the app handed over at its last present().  The
	 * compositor reads only this copy, never the app's working surface, so a
	 * slow or half-drawn app frame can never reach the screen (ownership:
	 * the surface is the app's, the front buffer is the compositor's).
	 */
	uint16_t *front;
	bool front_valid;
	uint32_t frames_presented;
	uint32_t last_present_seq;
	int64_t last_present_ms;

	/* gpu */
	uint32_t gpu_ctx_mask;
	uint32_t gpu_submits;
	uint32_t gpu_rejected;

	/* lifecycle bookkeeping */
	uint32_t fault_count;
	uint32_t restart_count;
	uint32_t last_fault_reason;
	uint32_t clean_exits;
	int last_exit_code;
	bool exiting;                  /* set by mcui_exit() before the thread aborts */
	int64_t fault_times[MCUI_FAULT_HISTORY];
	uint8_t fault_time_idx;
	uint32_t backoff_idx;
	int64_t started_ms;
	uint32_t input_gen_at_fault;
	bool trial;                    /* freshly updated: roll back on crash loop */
	uint32_t ecg_cursor;

	/* log rate limiting */
	uint32_t log_tokens;
	int64_t log_window_ms;
	uint32_t log_dropped;

	struct k_work reclaim_work;
	struct k_work touch_stop_work;
	struct k_work touch_start_work;
	struct k_work_delayable restart_work;
	struct k_work_delayable stable_work;
	/* set when the restart came due while the panel was touched; the
	 * release starts it (app_touch_state) */
	atomic_t restart_held;
};

/* ---- app_runtime.c ---- */
int app_runtime_init(void);
struct app_slot *app_slot_get(int index);
struct app_slot *app_slot_by_id(const char *app_id);
struct app_slot *app_slot_by_thread(k_tid_t tid);
struct app_slot *app_slot_current(void);
struct app_slot *app_slot_alloc_free(void);
/* Verify, check ABI, allocate and link.  Slot must be EMPTY/STOPPED/REJECTED. */
int app_load(struct app_slot *s, const uint8_t *pkg, size_t len, const char *source);
int app_start(struct app_slot *s);
/* Operator stop: terminate, reclaim, no restart. */
void app_stop(struct app_slot *s);
/* Ask the app to exit politely; escalates to stop after grace_ms. */
void app_request_terminate(struct app_slot *s, uint32_t grace_ms);
/* Release the slot entirely (after stop). */
void app_unload(struct app_slot *s);
/* Called from the fatal error handler for a faulting app thread. */
void app_fault_from_exception(struct app_slot *s, unsigned int reason);
/* Called from mcui_exit(). Never returns. */
FUNC_NORETURN void app_exit_current(struct app_slot *s, int code);
/* Physical input state changed on the platform side. */
void app_runtime_input_changed(uint32_t input_gen);
void app_runtime_fill_status(const struct app_slot *s, struct cluster_app_status *out);
const char *app_state_name(enum cluster_app_state st);
bool app_has_cap(const struct app_slot *s, uint64_t cap);
int app_thread_spawn(struct app_slot *s, mcui_thread_fn_t fn, void *arg);
/* Post events to every running app / one app */
void app_post_event_all(uint32_t ev);
void app_post_event(struct app_slot *s, uint32_t ev);
/* Stats for tests */
struct app_runtime_stats {
	uint32_t loads_ok;
	uint32_t loads_failed;
	uint32_t reclaims;
	uint32_t stacks_in_use;
};
void app_runtime_stats(struct app_runtime_stats *out);

/* ---- keys.c ---- */
extern const struct mcui_trusted_key mcui_trusted_keys[];
extern const size_t mcui_trusted_keys_count;

/* ---- start-up timeline (timeline.c) ---- */
enum sup_tl {
	SUP_TL_ENTRY,     /* the image's first init call (PRE_KERNEL_1): .bss zeroed, MMU on */
	SUP_TL_KERNEL,    /* the kernel and every driver are up (APPLICATION) */
	SUP_TL_MAIN,      /* main() */
	SUP_TL_APP,       /* the autostart application runs */
	SUP_TL_UI_THREAD, /* the rich UI thread runs */
	SUP_TL_EGL,       /* EGL, the context and the scan-out surfaces */
	SUP_TL_BUILT,     /* Slint's component and renderer (its shader programs) built */
	SUP_TL_RENDERED,  /* frame 1 recorded by the CPU side */
	SUP_TL_GPU_DONE,  /* frame 1 finished by the GPU */
	SUP_TL_SENT,      /* the first frame handed to the R5F */
	SUP_TL_VSYNC,     /* the first vsync report from the R5F */
	SUP_TL_SHOWN,     /* the R5F reports a frame of ours latched on its plane */
	SUP_TL_COUNT,
};
/* Stamp a step the first time it is reached; any thread. */
void sup_timeline_mark(enum sup_tl point);
/* Print the stamps once the first frame is shown; called from main()'s loop. */
void sup_timeline_report(void);

/* ---- platform link (link_sim.c / link_ipm.c / link_ring.c / link_none.c) ---- */
int platform_link_init(void);
void platform_link_send_heartbeat(uint32_t counter, uint32_t sup_state);
void platform_link_send_app_status(const struct cluster_app_status *st);
/* Hand a finished frame to the platform side (no-op in the simulation; dropped
 * and counted by the stub, link_none.c). */
void platform_link_send_frame(const struct cluster_frame *f);
/* The scan-out buffers the rich UI renders into: the link provides them,
 * because the link knows where the other side can scan a frame from. On the
 * AM62P the R5F points its DSS plane at any DDR address, so the buffers are
 * this image's own memory (link_ipm.c; the same for the stub, link_none.c).
 * The i.MX8MP's M7 scans frames out of its own carve-out, so there they are
 * the ring's buffers at their fixed addresses (link_ring.c).
 * Writes up to `max` physical addresses of buffers of width x height
 * XRGB8888 pixels, rows tightly packed (stride width * 4), into pa[] and
 * returns how many, or a negative errno when the link has none of that
 * geometry. An address is what EGL imports as a render target and what
 * cluster_frame.pa names at the hand-over; the reuse rule is
 * display_hw_seq_shown()'s. Only a link the rich UI can be built with
 * implements it (MCUI_RICH_UI_SLINT). */
#define PLATFORM_LINK_FRAME_BUFS 4
int platform_link_frame_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max);
/* A frame with a seq below this one is off the screen and its buffer may be
 * drawn into again: the seq the R5F last reported on screen (link_ipm.c), the
 * one the M7 did (link_ring.c), or UINT32_MAX where nothing takes the frames
 * (link_none.c). display.c. */
uint32_t display_hw_seq_shown(void);
/* Rich UI: the Slint cluster and medical monitor drawn by the GPU in the Supervisor
 * (core/rich_ui.c, the crate supervisor/rich_ui) */
int rich_ui_init(void);
bool rich_ui_active(void);
void rich_ui_vsync(bool app_alive);
void rich_ui_get_stats(uint32_t *drawn, uint32_t *skipped, uint32_t *faults);
void platform_link_get_snapshot(struct cluster_snapshot *out);
/* Returns 1 and the block following *cursor, 0 if none newer. */
int platform_link_ecg_read(uint32_t *cursor, struct cluster_ecg_block *out);
void platform_link_send_inputs(const struct plat_inputs *in);   /* IPM link only */
#ifdef CONFIG_MCUI_LINK_SIM
struct plat *platform_sim_state(void);
void platform_sim_set_inputs(const struct plat_inputs *in);
void platform_sim_get_inputs(struct plat_inputs *out);
#endif

/* ---- display.c ---- */
int display_init(void);
void display_on_present(struct app_slot *s, uint32_t seq);
void display_push_touch(int type, int x, int y);
/* R5F reports a DSS vertical sync: the compositor paces on it (falls back to a timer) */
void display_vsync_notify(uint32_t app_seq_shown);
/* hardware link transmit diagnostics (link_ipm.c) */
void platform_link_get_tx_stats(uint32_t *pushes_failed, uint32_t *kicks_failed);
/* frames handed over and dropped because nothing takes them (link_none.c;
 * link_ring.c while no M7 of its map runs) */
uint32_t platform_link_frames_dropped(void);
/* frame-ring link (link_ring.c): the sender's seq of the frame the M7 last
 * reported on the panel (UINT32_MAX before the first publish), and the
 * link's state and counters as one line for `mcui stats` */
uint32_t platform_link_ring_seq_shown(void);
void platform_link_ring_describe(char *buf, size_t len);
struct display_stats {
	uint32_t composited_frames;
	uint32_t app_frames_used;
	uint32_t hw_stalls;          /* vsyncs skipped: no buffer was ours to draw into */
	uint32_t hw_stall_fallbacks; /* stalls broken by round robin (R5F not reporting) */
	uint32_t front_busy;         /* vsyncs skipped because present() held the front buffer */
};
void display_get_stats(struct display_stats *out);
/* Touch gesture: press stops the focused app, release starts it again. */
void app_touch_press(void);
void app_touch_release(void);
/* Whether the panel is touched (every press and release, whoever consumes
 * it): no application is restarted while it is, so an application a touch
 * made fault stays down until the finger lifts. */
void app_touch_state(bool down);
/* slot (re)initialised or reclaimed: forget the handed-over frame */
void display_slot_reset(struct app_slot *s);
const uint16_t *display_output_fb(void);
uint32_t display_output_checksum_region(int x, int y, int w, int h);
void display_set_focus(struct app_slot *s);
struct app_slot *display_get_focus(void);

/* ---- gpu_gl.c: the GPU service on the GPU through YakoGL (CONFIG_MCUI_GPU_GL) ---- */
int gpu_gl_exec(struct app_slot *s, const struct cluster_gpu_cmd *cmds, uint32_t n);
void gpu_gl_slot_reset(struct app_slot *s);

/* ---- gpu_service.c ---- */
int gpu_ctx_create(struct app_slot *s);
int gpu_ctx_destroy(struct app_slot *s, uint32_t ctx);
void gpu_ctx_destroy_all(struct app_slot *s);
int gpu_submit(struct app_slot *s, uint32_t ctx, const struct cluster_gpu_cmd *cmds, uint32_t n);

/* ---- sd_store.c ---- */
int sd_store_init(void);
int sd_store_boot_apps(void);
int sd_store_stage(const char *variant, const char *app_id, char slot);
int sd_store_activate(const char *app_id, char slot);
int sd_store_reload(const char *app_id);
int sd_store_mark_stable(const char *app_id);
int sd_store_on_crash_loop(const char *app_id);
int sd_store_data_read(const char *app_id, const char *key, void *buf, size_t len);
int sd_store_data_write(const char *app_id, const char *key, const void *buf, size_t len);
int sd_store_list(void (*cb)(const char *line, void *arg), void *arg);

/* ---- embedded packages (generated) ---- */
struct embedded_pkg {
	const char *name;
	const uint8_t *data;
	size_t len;
};
extern const struct embedded_pkg mcui_embedded_pkgs[];
extern const size_t mcui_embedded_pkgs_count;
const struct embedded_pkg *embedded_pkg_find(const char *name);

/* ---- supervisor main ---- */
uint32_t supervisor_state(void);
uint32_t supervisor_heartbeat_counter(void);

/* text_guard.c (CONFIG_MCUI_TEXT_GUARD): how many checks ran, how many pages changed */
void text_guard_status(uint32_t *out_checks, uint32_t *out_misses);

#endif /* MCUI_SUPERVISOR_H_ */

/* Phase 1: start the MCU R5F from this core via TISCI (r5_boot.c) */
int r5_boot_start(uintptr_t tcm_blob_pa);
bool r5_boot_is_running(void);

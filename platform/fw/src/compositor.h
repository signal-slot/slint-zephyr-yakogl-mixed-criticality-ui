/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The firmware's planes, presented through the hardware composition engine
 * (https://github.com/signal-slot/hwlayer-manager, composition_engine.h).
 *
 * The engine decides which plane shows which layer and tracks every buffer:
 * a buffer handed to the display is not drawn into again before the engine
 * releases it, and "on the panel" is reported only once the hardware latched
 * it. The display controller itself is behind a backend (ce_backend_ops),
 * hwlayer-manager's backends/twoplane for a two-plane display driver (the
 * AM62P DSS, the i.MX 95 DPU).
 *
 * One engine, used from several threads (the main loop, the link's RX
 * thread, the vsync thread): every call here takes the compositor's lock.
 * The engine learns about latches only when it is polled: call fw_comp_poll
 * at every vsync.
 */
#ifndef MCUI_FW_COMPOSITOR_H_
#define MCUI_FW_COMPOSITOR_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <composition_engine.h>
#include <ce_twoplane.h>
#include <zephyr/kernel.h>

/* A buffer the firmware presents: one of the safety layer's, or a frame of
 * the application on the A53. Its first members are the two-plane backend's
 * record of a buffer (<ce_twoplane.h>), which the backend reads through
 * `record`: the same storage under both names. */
struct fw_comp_buffer {
	union {
		struct ce_twoplane_record record;
		struct {
			uint32_t id;           /* the engine's buffer id, nonzero */
			uint32_t seq;          /* the producer's frame number (application frames) */
			uintptr_t pa;          /* first pixel, as the display controller reads it */
			uint32_t width;
			uint32_t height;
			uint32_t stride_bytes;
			uint32_t format;       /* CE_FORMAT_* */
		};
	};
	bool in_table;
};

/* Called by fw_comp_poll, with the compositor's lock held, for every event
 * of the engine, in order. tag: what fw_comp_present was given for the
 * event's submission (PRESENTED, DROPPED, LATCH_TIMEOUT), else 0. It may call
 * the functions below; it must not wait for a lock that is held around
 * fw_comp_present. */
typedef void (*fw_comp_event_cb)(const ce_event *e, uint64_t tag, void *user);

/* Creates the engine on the backend (ops and backend stay valid for good).
 * latch_timeout_ms: a submission not latched by then is reported once
 * (CE_EVENT_LATCH_TIMEOUT), 0 for never. */
int fw_comp_init(const ce_backend_ops *ops, void *backend, uint32_t latch_timeout_ms);

/* Takes every event the engine has, calling cb for each. Returns the
 * number taken, or a negative ce_status if the backend reported something
 * inconsistent (counted in the stats; the events before it were delivered). */
int fw_comp_poll(fw_comp_event_cb cb, void *user);

/* The buffer table. add registers the buffer with the engine; ready = true
 * for a buffer drawn elsewhere (an application frame): it may be presented
 * at once. The caller never gives one id to two different buffers. */
int fw_comp_add(const struct fw_comp_buffer *b, bool ready);
int fw_comp_remove(uint32_t id);
/* NULL if unknown. The pointer stays valid until fw_comp_remove. */
const struct fw_comp_buffer *fw_comp_get(uint32_t id);
/* The buffer registered at pa, or NULL. */
const struct fw_comp_buffer *fw_comp_find_pa(uintptr_t pa);
/* Updates the frame number of an application frame (it is drawn again). */
void fw_comp_set_seq(uint32_t id, uint32_t seq);

/* The producer protocol of composition_engine.h. */
int fw_comp_begin_write(uint32_t id);
int fw_comp_finish_write(uint32_t id);
int fw_comp_state(uint32_t id); /* CE_BUFFER_* */

/* Presents the complete content of the panel (output 0). tag is the
 * caller's description of the frame, handed back with its events. Negative
 * ce_status on failure (nothing changed). */
int fw_comp_present(const ce_layer *layers, size_t count, uint64_t tag);

/* Failures of fw_comp_present, the last one's details, and events. */
struct fw_comp_stats {
	uint32_t presents;
	uint32_t present_failures;
	ce_error_info last_error;
	uint32_t presented;
	uint32_t dropped;
	uint32_t latch_timeouts;
	uint32_t poll_errors;
	uint32_t tag_overruns; /* a tag forgotten before its last event */
};
void fw_comp_get_stats(struct fw_comp_stats *out);

#endif

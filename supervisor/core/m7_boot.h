/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Starting the M7 platform firmware from the Supervisor on the Verdin iMX8M
 * Plus (CONFIG_MCUI_M7_BOOT): the Zephyr half, m7_boot.c, as the frame-ring
 * link calls it. The decisions are m7_boot_core.c.
 */
#ifndef MCUI_M7_BOOT_H_
#define MCUI_M7_BOOT_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cluster/boot_timeline.h>
#include "link_ring_core.h"

/*
 * Load the M7 from the image the loader staged and release it. Once, on the
 * link's thread before its first pass: the ring is set up (it has this
 * boot's session) and the link's gate is closed, so nothing else looks at
 * `lr` or at the window while this runs (link_ring.c). It may sleep and map
 * memory; it is not called under the link's lock. Whatever happens, the
 * Supervisor goes on; a failure is logged here, once.
 */
void m7_boot_start(struct link_ring *lr);

/*
 * The link's thread, every pass, right after link_ring_core_poll() and under
 * the link's lock: returns m7_boot_core_poll()'s events. Then, with the lock
 * released, what those events ask for that may take time (the backlight).
 */
uint32_t m7_boot_poll_locked(uint32_t now_ms);
void m7_boot_poll_unlocked(uint32_t ev);

/* A frame from the rich UI, under the link's lock: kept until the panel runs
 * (the newest one; published by the poll that sees the panel running),
 * otherwise handed to the ring. */
bool m7_boot_send_frame_locked(const struct cluster_frame *f);

/* The sender's "shown" once the link's gate is open, under the link's lock:
 * the kept frame's seq while one is kept, the link's otherwise. */
uint32_t m7_boot_seq_shown_locked(void);

/* Frames handed over before the panel ran that never reached the ring
 * (replaced by a newer one, or given up with the M7). */
uint32_t m7_boot_panel_drops(void);

/* What happened, printed once from the Supervisor's main loop when the first
 * frame is on the panel or the start has failed (never from the link's
 * thread, which reports the vsyncs, or on the way to the first frame: a line
 * is 7 ms on the console). */
void m7_boot_report(void);

/*
 * The cold-start timeline both cores write (<cluster/boot_timeline.h>): stamp
 * an A53 stage on the system counter, the first time it is reached. Callable
 * from PRE_KERNEL_1 on and from any thread: until m7_boot_start() sets the
 * page up the stamps are kept, and copied in then.
 */
void m7_boot_tl_mark(enum cluster_tl_a53 stage);

/* The same for a step of the Supervisor's own timeline (enum sup_tl,
 * timeline.c calls it): the steps the page has a stage for. */
void m7_boot_tl_sup_mark(int sup_tl_point);

/* One line for `mcui stats`. */
void m7_boot_describe(char *buf, size_t len);

#endif /* MCUI_M7_BOOT_H_ */

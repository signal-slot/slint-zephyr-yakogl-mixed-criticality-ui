/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform link, frame-ring backend: the Supervisor as the producer of the
 * frame ring to the Cortex-M7 safety core (Verdin iMX8M Plus, "route 3").
 *
 * The M7 firmware (platform/fw_imx8mp) owns the panel. It takes the newest
 * frame the ring names, blends its safety layer into that buffer, flips the
 * LCDIF to it and writes the frame's sequence number back as `shown`
 * (<cluster/frame_ring.h>). Both cores see the M7's non-cacheable window in
 * DDR; there is no mailbox and no interrupt, so what the AM62P link receives
 * as messages this one reads from the window on a timer.
 *
 * This file is the Zephyr half: it maps the window, runs the thread that
 * looks at the M7, and is the platform_link_* API. What is published, what is
 * believed of the M7 and which frame counts as shown are link_ring_core.c,
 * which runs on the host against the M7's consumer (tests/link_ring).
 *
 * The AM62P link's messages and what they are here:
 *   HEARTBEAT   the ring's `a53_alive`, +1 per call (the Supervisor's main
 *               loop, every 100 ms). The count is all the M7 takes: the
 *               supervisor state and the uptime have no place in the ring.
 *   APP_STATUS  no counterpart. The M7 knows of the application only through
 *               `app_alive` in each frame, which the rich UI sets from the
 *               state of the slot; the id, the fault and restart counts go
 *               nowhere.
 *   FRAME       a slot of the ring: address, geometry, the ring's format
 *               code, app_alive. The ring numbers it; the sender's number is
 *               kept beside it for the answer to display_hw_seq_shown(). A
 *               frame with app_alive 0 and no buffer (the "hide") is
 *               published as it is and refused by the M7's address rule,
 *               which gives its fallback picture (link_ring_core.c, frame_ok).
 *   INPUTS      no counterpart: the M7's inputs are its own (its drive cycle,
 *               its control block). The shell's `plat` command is not built.
 *   SNAPSHOT    the M7's vehicle page, read here (link_ring_core.c has the
 *               field table). The scene, the patient's values and
 *               input_gen are not in the page and are reported absent.
 *   ECG_BLOCK   no counterpart: platform_link_ecg_read() never has a block.
 *   TOUCH       the M7 reads the controller and records each press and
 *               release in its status block (version 11); the poll thread
 *               hands them to display_push_touch() as link_ipm.c does the
 *               R5F's messages (link_ring_core.c, link_ring_core_touch).
 *   VSYNC       a change of the ring's `shown`: the M7 writes it when its
 *               flip to a frame of ours has latched, so each change is one
 *               panel vsync with a newer frame on it. Seen by the poll thread
 *               within MCUI_LINK_RING_POLL_US.
 *
 * The frame buffers are the ring's, not this image's: the A53's four in the
 * M7's carve-out (m7_mem.h, M7_FB_A53_ADDR). The rich UI asks for them
 * (platform_link_frame_buffers()) and gives their physical addresses to EGL,
 * which imports each as a render target: on the Vivante, YakoGL's
 * eglCreateWindowSurface maps a window's `phys` through the GPU driver's
 * gc_render_map_phys(), into the GPU's address space and, for read-back, as
 * Normal non-cacheable memory for the CPU. This is the mechanism yakogl's own
 * route-3 producer renders into the same buffers with. This file maps none of
 * them and never touches a pixel: a second CPU mapping with other attributes
 * would alias the driver's, and the GPU writes DDR directly, so there is
 * nothing in this core's caches to flush before a publish. The M7 blends into
 * a published buffer (`consumer_writes`), so a sender must redraw every frame
 * in full; the rich UI does.
 *
 * Without an M7 (none started, a dead one's remains in DDR, or one that runs
 * another map) nothing hangs: frames are dropped and counted, the snapshot is
 * invalid, every buffer is free, the heartbeat goes on, and `mcui stats`
 * says which of these it is.
 *
 * Starting the M7 and the panel are not this file's. With CONFIG_MCUI_M7_BOOT
 * (route3.conf) m7_boot.c is called from the three seams they have here:
 *   the thread        first of all, before its first look at the M7: the
 *                     load and the release (m7_boot_start()). The ring has
 *                     this boot's session by then (platform_link_init() set
 *                     it up), which the M7's control block takes before the
 *                     core is released. The link is then STARTING
 *                     (link_ring_core.h): a frame finished before the M7
 *                     beats is published, not dropped.
 *   the thread        after each look at the M7: has it come up, has the
 *                     panel, has either taken too long (the M7 is stopped).
 *   a frame           is kept until the panel runs (the newest one, its
 *                     buffer counted as the panel's), and the thread's
 *                     pass that sees the panel running publishes it: the
 *                     M7 flips to the first frame it finds, and a flip
 *                     reads the LCDIF.
 * Without the option nothing here starts an M7 or looks at a panel.
 *
 * Why the start is on the thread and not in platform_link_init(): the load
 * is 18 ms (1.5 MB copied into non-cacheable memory and its CRC, 2026-11-15)
 * and main() creates the rich UI's thread only after platform_link_init()
 * returns, so EGL's 30 ms began after the load instead of beside it, on
 * another of the four cores. Now platform_link_init() maps the window, sets
 * the ring up and returns, and the rule that used to hold because the
 * thread did not exist yet -- nothing but the start looks at the ring's
 * state or the window until the start is over -- is held by the gate
 * (link_ring_core.h, struct link_ring_gate), under the lock: a frame handed
 * over meanwhile is kept and handed over at the thread's first pass, after
 * that pass has looked at the M7 and the panel; the heartbeat, the snapshot
 * and `shown` do not touch the ring. The buffers are addresses and are
 * given out at any time. Without the option the gate opens in
 * platform_link_init() and nothing is ever held. The same
 * file writes the A53's stamps of the boot timeline page
 * (<cluster/boot_timeline.h>, inside the window mapped here), from the steps
 * timeline.c takes.
 *
 * Not here yet, and where each will hook in:
 *   an A53 restart    platform_link_init() always sets the ring up anew. A
 *                     restart under a running M7 has to adopt the ring it
 *                     finds (its counters and session), beat only after its
 *                     first publish, and render first into buffers the M7 is
 *                     not holding; link_ring_core_buffers() hands out all
 *                     four in order. The power page (<cluster/a53_power.h>)
 *                     is inside the window mapped here. m7_boot.c already
 *                     does its part: an M7 it finds running is left alone
 *                     and nothing is loaded or cleared.
 */
#include "supervisor.h"
#include "link_ring_core.h"
#if defined(CONFIG_MCUI_M7_BOOT)
#include "m7_boot.h"
#endif
#include <m7_mem.h>
#include <zephyr/kernel/mm.h>
#include <zephyr/logging/log.h>
#include <stdio.h>
#include <string.h>

LOG_MODULE_REGISTER(plat_ring, CONFIG_MCUI_LOG_LEVEL);

/* The ring is single-producer and the core's state has one owner at a time:
 * the heartbeat (main), the frames (rich UI), the snapshot (applications) and
 * the poll thread all go through this lock. Nothing under it blocks. */
static struct k_spinlock lock;
static struct link_ring L;
/* Closed while the thread starts the M7: L and the window are the start's
 * alone (the header comment). Under the lock. */
static struct link_ring_gate G;
static bool mapped;             /* the window is mapped and the ring set up */
static uint32_t unmapped_drops; /* frames handed over without a window */

static struct k_thread poll_thread;
#if defined(CONFIG_MCUI_M7_BOOT)
/* The M7's start runs on it: mappings, the blob's header on the stack, the log. */
static K_THREAD_STACK_DEFINE(poll_stack, 8192);
#else
static K_THREAD_STACK_DEFINE(poll_stack, 4096);
#endif

/* The M7's non-cacheable window: its status and control blocks, the ring and
 * its page. Normal non-cacheable, as the M7's MPU has it and as yakogl's
 * producer mapped it, so neither core flushes for the other. */
static void *map_window(void)
{
	uint8_t *va = NULL;

#ifdef K_MEM_ARM_NORMAL_NC
	k_mem_map_phys_bare(&va, M7_UNCACHED_BASE, M7_UNCACHED_SIZE,
			    K_MEM_ARM_NORMAL_NC | K_MEM_PERM_RW);
#else
	k_mem_map_phys_bare(&va, M7_UNCACHED_BASE, M7_UNCACHED_SIZE,
			    K_MEM_CACHE_NONE | K_MEM_PERM_RW);
#endif
	return va;
}

static void poll_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
#if defined(CONFIG_MCUI_M7_BOOT)
	/* The gate is closed: nothing else looks at L or at the window. */
	m7_boot_start(&L);
#endif
	for (;;) {
		k_spinlock_key_t key = k_spin_lock(&lock);
		const uint32_t now = k_uptime_get_32();
		const uint32_t ev = link_ring_core_poll(&L, now);
#if defined(CONFIG_MCUI_M7_BOOT)
		const uint32_t boot_ev = m7_boot_poll_locked(now);
		struct cluster_frame held;

		/* The first pass after the start: this pass has seen where the
		 * panel stands, which a frame is judged by. The frame the gate
		 * kept goes out now, like one handed over now. */
		if (link_ring_gate_open(&G, &held)) {
			(void)m7_boot_send_frame_locked(&held);
		}
#endif
		const enum link_ring_state state = L.state;
		const uint32_t shown = L.shown;
		struct link_ring_touch touch;
		const bool have_touch = link_ring_core_touch(&L, &touch);

		k_spin_unlock(&lock, key);
#if defined(CONFIG_MCUI_M7_BOOT)
		m7_boot_poll_unlocked(boot_ev);
#endif
		if ((ev & LINK_RING_EV_STATE) != 0u) {
			if (state == LINK_RING_UP) {
				LOG_INF("frame ring: %s", link_ring_state_str(state));
			} else {
				LOG_WRN("frame ring: %s", link_ring_state_str(state));
			}
		}
		if ((ev & LINK_RING_EV_SNAPSHOT) != 0u) {
			app_post_event_all(CLUSTER_EV_SENSOR);
		}
		if ((ev & LINK_RING_EV_VSYNC) != 0u) {
			display_vsync_notify(shown);
		}
		if (have_touch) {
			display_push_touch(touch.down ? CLUSTER_INPUT_TOUCH_DOWN
						      : CLUSTER_INPUT_TOUCH_UP,
					   touch.x, touch.y);
		}
		k_sleep(K_USEC(CONFIG_MCUI_LINK_RING_POLL_US));
	}
}

void platform_link_send_heartbeat(uint32_t counter, uint32_t sup_state)
{
	ARG_UNUSED(counter);
	ARG_UNUSED(sup_state);
	if (mapped) {
		k_spinlock_key_t key = k_spin_lock(&lock);

		if (G.open) {
			link_ring_core_heartbeat(&L);
		}
		k_spin_unlock(&lock, key);
	}
}

void platform_link_send_app_status(const struct cluster_app_status *st)
{
	ARG_UNUSED(st);
}

void platform_link_send_frame(const struct cluster_frame *f)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	if (!mapped) {
		unmapped_drops++;
	} else if (link_ring_gate_hold(&G, f)) {
		/* kept until the M7's start is over (the thread's first pass) */
	} else {
#if defined(CONFIG_MCUI_M7_BOOT)
		(void)m7_boot_send_frame_locked(f);
#else
		(void)link_ring_core_send_frame(&L, f);
#endif
	}
	k_spin_unlock(&lock, key);
}

uint32_t platform_link_frames_dropped(void)
{
#if defined(CONFIG_MCUI_M7_BOOT)
	return L.stats.dropped + unmapped_drops + G.replaced + m7_boot_panel_drops();
#else
	return L.stats.dropped + unmapped_drops + G.replaced;
#endif
}

uint32_t platform_link_ring_seq_shown(void)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
#if defined(CONFIG_MCUI_M7_BOOT)
	/* With a frame kept for the panel, that frame's: its buffer is not to
	 * be drawn into, it is the panel's first picture. */
	const uint32_t open_shown = m7_boot_seq_shown_locked();
#else
	const uint32_t open_shown = link_ring_core_seq_shown(&L);
#endif
	const uint32_t shown = !mapped ? UINT32_MAX
			       : !G.open ? link_ring_gate_seq_shown(&G)
					 : open_shown;

	k_spin_unlock(&lock, key);
	return shown;
}

int platform_link_frame_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max)
{
	const int n = link_ring_core_buffers(width, height, pa, max);

	return n < 0 ? -EINVAL : n;
}

void platform_link_get_snapshot(struct cluster_snapshot *out)
{
	k_spinlock_key_t key = k_spin_lock(&lock);

	if (mapped && G.open) {
		link_ring_core_snapshot(&L, out);
	} else {
		memset(out, 0, sizeof(*out));
	}
	k_spin_unlock(&lock, key);
}

int platform_link_ecg_read(uint32_t *cursor, struct cluster_ecg_block *out)
{
	ARG_UNUSED(cursor);
	ARG_UNUSED(out);
	return 0;
}

void platform_link_ring_describe(char *buf, size_t len)
{
	k_spinlock_key_t key = k_spin_lock(&lock);
	const bool open = mapped && G.open;
	const bool held = G.held;
	const struct link_ring_stats s = L.stats;
	const enum link_ring_state state = L.state;
	const uint32_t shown = open ? link_ring_core_seq_shown(&L) : UINT32_MAX;
	const uint32_t verdict = open ? link_ring_core_m7_verdict(&L) : 0u;

	k_spin_unlock(&lock, key);
	if (!mapped) {
		snprintf(buf, len, "link: frame ring NOT MAPPED, frames dropped=%u", unmapped_drops);
		return;
	}
	if (!open) {
		snprintf(buf, len, "link: frame ring, the M7's start is under way: %s",
			 held ? "one frame held for it" : "no frame handed over yet");
		return;
	}
	snprintf(buf, len,
		 "link: frame ring, %s: published=%u (hide=%u) dropped=%u (refused=%u ring-not-ours=%u) "
		 "shown=%u vsyncs=%u unknown-shown=%u m7-lost=%u beats=%u m7-verdict=%u "
		 "touch-edges=%u touch=%s",
		 link_ring_state_str(state), s.published, s.hidden, s.dropped, s.refused, s.foreign,
		 shown, s.vsyncs, s.shown_unknown, s.m7_lost, s.beats, verdict,
		 L.touch_seq, L.touch_down ? "down" : "up");
}

int platform_link_init(void)
{
	void *window = map_window();
	const uint64_t cycles = k_cycle_get_64();

	if (window == NULL) {
		LOG_ERR("frame ring: the M7's window 0x%x+0x%x did not map (KERNEL_VM_SIZE?); "
			"every frame is dropped",
			M7_UNCACHED_BASE, M7_UNCACHED_SIZE);
		return -ENOMEM;
	}
	link_ring_core_init(&L, window, (uint32_t)cycles ^ (uint32_t)(cycles >> 32));
	link_ring_gate_init(&G);
#if !defined(CONFIG_MCUI_M7_BOOT)
	/* Nothing is started here: the ring is everybody's from now. */
	(void)link_ring_gate_open(&G, NULL);
#endif
	/* From here the thread (with CONFIG_MCUI_M7_BOOT: the M7's start, then
	 * its loop) and the callers meet under the lock, at the gate. */
	mapped = true;
	k_thread_create(&poll_thread, poll_stack, K_THREAD_STACK_SIZEOF(poll_stack), poll_thread_fn,
			NULL, NULL, NULL, CONFIG_MCUI_LINK_RING_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&poll_thread, "link_ring");
	/* After the thread has its start: a line on the console is not in the
	 * M7's way. The session was set by link_ring_core_init() and stays. */
	LOG_INF("platform link: frame ring at 0x%x, session 0x%08x, %u buffers from 0x%x; %s",
		M7_RING_ADDR, L.session, (unsigned int)LINK_RING_BUFS, M7_FB_A53_ADDR,
		IS_ENABLED(CONFIG_MCUI_M7_BOOT) ? "the M7 is started on the link's thread"
						: "waiting for an M7 (this image starts none)");
	return 0;
}

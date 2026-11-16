/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The A53's side of the frame ring to the M7 (Verdin iMX8M Plus): the
 * producer, as a platform link backend. This header and link_ring_core.c are
 * the protocol half -- what is published, what is believed of the M7, which
 * frame counts as shown -- with no Zephyr, no mapping and no thread in them:
 * they are handed a pointer to the M7's non-cacheable window and a clock, so
 * the same code runs on native_sim against the M7's own consumer
 * (tests/link_ring) and on the board behind link_ring.c, which maps the
 * window and calls in.
 *
 * The protocol is <cluster/frame_ring.h>; the map is the M7 firmware's
 * platform/fw_imx8mp/src/m7_mem.h. Nothing here defines an address.
 *
 * Who writes what in the window:
 *   this side   the ring's producer fields (magic, version, slots, produced,
 *               the slots, a53_alive, session)
 *   the M7      the ring's consumer fields (consumed, shown, consumer_writes),
 *               its page (the vehicle state), its status block
 * This side reads the M7's fields and never writes them, with one exception
 * the ring's own header makes: cluster_frame_ring_init() clears `consumed`
 * and `shown` when the ring is set up.
 */
#ifndef MCUI_LINK_RING_CORE_H_
#define MCUI_LINK_RING_CORE_H_

#include <stdbool.h>
#include <stdint.h>
#include <cluster/frame_ring.h>
#include <cluster/ipc.h>

/* The A53's frame buffers in the M7's carve-out (m7_mem.h: M7_FB_A53_COUNT). */
#define LINK_RING_BUFS 4u

/*
 * What this side believes of the M7. Frames are published while it is UP,
 * LOST or STARTING and dropped (and counted) otherwise.
 */
enum link_ring_state {
	/*
	 * No M7 seen alive since this image started: no status block ('SAF7'),
	 * or one whose heartbeat has not moved while this side watched. The
	 * carve-out is DDR nobody clears, so a block left by an M7 of an
	 * earlier boot looks complete; what tells a running M7 from it is a
	 * counter that moves (the rule the M7 applies to this side's ring,
	 * app_frame.h).
	 */
	LINK_RING_NO_M7 = 0,
	/*
	 * An M7 runs, but not this map or not this ring: a status block older
	 * than the one that names the M7's page, another ring or page address,
	 * another panel, or a page that accepts another ring version. It owns
	 * the panel with its own picture; nothing of this side's goes there.
	 */
	LINK_RING_MISMATCH,
	/* An M7 with this map is alive: frames are published to it. */
	LINK_RING_UP,
	/*
	 * It was UP and its heartbeat stopped for CLUSTER_FRAME_RING_TIMEOUT_MS.
	 * The frame it showed last stays the one shown, because the LCDIF may
	 * still be scanning that buffer; frames go on being published until
	 * the sender has no buffer left (at most three more), so that an M7 that comes
	 * back finds a frame newer than the one it showed and frees them all
	 * by showing it. The snapshot is invalid.
	 */
	LINK_RING_LOST,
	/*
	 * This image has just released an M7 itself, with this ring's session
	 * in its control block (m7_boot_core.c), and it has not been seen
	 * beating yet. The one case where a frame is published to an M7 that
	 * has not shown it is alive: the M7 composites the newest frame it
	 * finds at its first look, so a frame that is finished before the M7
	 * is must be in the ring by then, not dropped. As in LOST, the sender
	 * gets no buffer back until the M7 shows a frame (at most four are
	 * handed over). Left for UP or MISMATCH when the M7 beats, or for
	 * NO_M7 when the start gives up on it (every buffer is free again).
	 */
	LINK_RING_STARTING,
};

/* link_ring_core_poll() reports what changed since the last call. */
#define LINK_RING_EV_VSYNC 0x1u    /* the M7 put a newer frame of ours on the panel */
#define LINK_RING_EV_SNAPSHOT 0x2u /* the snapshot changed: a new vehicle state, or
				    * it became valid or invalid */
#define LINK_RING_EV_STATE 0x4u    /* enum link_ring_state changed */

struct link_ring_stats {
	uint32_t published;      /* frames written to the ring */
	uint32_t dropped;        /* frames handed over and not published: no M7,
				  * an M7 of another map, or one of the next two */
	uint32_t refused;        /* of those: a frame the M7 would refuse (not one
				  * of the ring's buffers, another size or format) */
	uint32_t foreign;        /* of those: the ring no longer carried this
				  * boot's magic, version and session */
	uint32_t hidden;         /* of the published: "hide" frames (app_alive 0) */
	uint32_t vsyncs;         /* LINK_RING_EV_VSYNC reported */
	uint32_t shown_unknown;  /* the M7 reported a seq this side has no record of */
	uint32_t m7_lost;        /* UP -> LOST transitions */
	uint32_t beats;          /* heartbeats written */
};

/* How many published frames are remembered for the translation of `shown`.
 * The M7 shows the newest frame it finds, so the one on the panel is among
 * the last few published; a seq older than these is never reported. */
#define LINK_RING_SENT 8u

struct link_ring {
	/* the M7's non-cacheable window (M7_UNCACHED_BASE, M7_UNCACHED_SIZE) */
	volatile uint8_t *window;
	volatile struct cluster_frame_ring *ring;
	volatile struct cluster_m7_page *page;
	const volatile void *status; /* struct m7_status */

	enum link_ring_state state;
	uint32_t session; /* this boot's ring session (frame_ring.h) */

	/* the M7's heartbeat (its status block), by the rule of app_frame.h */
	bool m7_seeded;        /* looked once and recorded what was there */
	bool m7_moved;         /* ...and it has changed since */
	uint32_t m7_beat;      /* as last read */
	uint32_t m7_beat_ms;   /* when it last moved */

	/*
	 * Two numberings. The sender numbers its frames itself
	 * (cluster_frame.seq, as on the AM62P) and compares them with
	 * display_hw_seq_shown(); the ring numbers what is published
	 * (`produced`), and the two differ as soon as a frame is dropped. The
	 * last LINK_RING_SENT publishes are kept as pairs, and the M7's `shown`
	 * is translated back through them.
	 */
	struct {
		uint32_t ring_seq;
		uint32_t sender_seq;
	} sent[LINK_RING_SENT];
	unsigned int sent_count;  /* entries valid, up to LINK_RING_SENT */
	unsigned int sent_next;   /* where the next one goes */
	uint32_t ring_shown;      /* the ring's `shown` as last read */
	uint32_t shown;           /* the same frame in the sender's numbering */

	/* the vehicle state last read whole, and whether the snapshot is valid */
	struct cluster_vehicle_state vehicle;
	bool vehicle_valid;

	/* the M7's touch edges (its status block, version 11) */
	uint32_t touch_seq;      /* the M7's touch_seq as last taken */
	bool touch_down;         /* the state last handed on */

	struct link_ring_stats stats;
};

/* One touch edge from the M7: a press or a release, and where. */
struct link_ring_touch {
	bool down;
	int32_t x;
	int32_t y;
};

/*
 * Set the ring up in `window` (the M7's non-cacheable window, mapped by the
 * caller) and start in LINK_RING_NO_M7. `seed` is any value that differs from
 * boot to boot; the session is made from it (non-zero, and not the one the
 * ring carried before). Writes the ring's producer half and nothing else.
 */
void link_ring_core_init(struct link_ring *lr, void *window, uint32_t seed);

/*
 * This image released an M7 that was in reset, after link_ring_core_init()
 * and after giving it this ring's session: NO_M7 becomes STARTING. And the
 * way back when that M7 was stopped again or never came: STARTING becomes
 * NO_M7. Neither does anything in another state.
 */
void link_ring_core_m7_released(struct link_ring *lr);
void link_ring_core_m7_absent(struct link_ring *lr);

/*
 * The heartbeat: this core is alive. Call at least ten times per
 * CLUSTER_FRAME_RING_TIMEOUT_MS, whatever the M7 does: an M7 that starts
 * later must find a ring that beats.
 */
void link_ring_core_heartbeat(struct link_ring *lr);

/*
 * Look at the M7: is it alive, is it this map, has it put a newer frame on
 * the panel, has it published a newer vehicle state. `now_ms` is any
 * monotonic millisecond clock, the same one across calls. Returns
 * LINK_RING_EV_*. Reads the window; writes only `lr`.
 */
uint32_t link_ring_core_poll(struct link_ring *lr, uint32_t now_ms);

/*
 * Hand a frame over. Published when the M7 is UP (or LOST, or STARTING) and the frame is
 * one it can take, or the sender's "hide" (true); dropped and counted
 * otherwise (false). `f->seq` is the
 * sender's number and is what link_ring_core_seq_shown() answers in; the
 * ring's own number is assigned here. `f->format` is the sender's code
 * (CLUSTER_FRAME_FMT_XRGB8888) and is published as the ring's.
 */
bool link_ring_core_send_frame(struct link_ring *lr, const struct cluster_frame *f);

/*
 * The sender's seq of the frame the M7 last reported on the panel: a buffer
 * holding a frame with a seq below this is the sender's again (the ring's one
 * rule: "`shown` has moved past it"). UINT32_MAX until the first frame is
 * published: nothing of the sender's can be on a panel before that, so every
 * buffer is free.
 */
uint32_t link_ring_core_seq_shown(const struct link_ring *lr);

/*
 * The snapshot, from the M7's vehicle page. All zeroes -- every sensor
 * invalid -- unless the M7 is UP and has published a vehicle state.
 */
void link_ring_core_snapshot(const struct link_ring *lr, struct cluster_snapshot *out);

/*
 * The buffers frames are rendered into: the A53's four in the M7's carve-out.
 * Writes up to `max` physical addresses and returns how many, or -1 when the
 * geometry is not the one the M7 composites (M7_FB_W x M7_FB_H).
 */
int link_ring_core_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max);

/*
 * The gate in front of the ring while the link is being set up.
 *
 * With CONFIG_MCUI_M7_BOOT the link's own thread loads and releases the M7
 * (18 ms on the board, 2026-11-15) while the Supervisor's main thread goes
 * on and starts the rich UI, so that EGL comes up on another core during the
 * load instead of after it. Until that start is over the ring's state and
 * the window belong to the starting thread alone: nothing else publishes,
 * beats or reads. The gate is what every other caller meets in that time:
 *
 *   the buffers   are addresses, not state: link_ring_core_buffers() answers
 *                 before the gate opens (the rich UI asks first thing, for
 *                 EGL's surfaces)
 *   a frame       handed over while the gate is closed is held, not
 *                 dropped: the newest one, since the M7 shows only the
 *                 newest it finds. When the gate opens it is handed over as
 *                 if it had come then. Its buffer is not free in the
 *                 meantime; the buffers of older frames it replaced are
 *   the snapshot  is empty, the heartbeat is not written (the start beats
 *                 once itself before it releases the M7)
 *
 * No Zephyr and no lock in it: the caller serialises (link_ring.c: under its
 * spinlock). A link that starts nothing opens the gate at once.
 */
struct link_ring_gate {
	bool open;
	bool held;                  /* a frame waits for the gate */
	struct cluster_frame frame; /* the newest handed over while closed */
	uint32_t replaced;          /* older ones it took the place of: dropped */
};

/* Closed, nothing held. */
void link_ring_gate_init(struct link_ring_gate *g);
/* A frame from the sender. true: the gate is closed and kept it (in place of
 * an older one it held). false: the gate is open and the frame is the
 * caller's to hand over. */
bool link_ring_gate_hold(struct link_ring_gate *g, const struct cluster_frame *f);
/* Open the gate. true and *f: a frame was held, hand it over now. Once open
 * it stays open; a second call returns false. */
bool link_ring_gate_open(struct link_ring_gate *g, struct cluster_frame *f);
/* display_hw_seq_shown() while the gate is closed, by the rule of
 * link_ring_core_seq_shown(): UINT32_MAX with nothing held (every buffer is
 * free), else the held frame's seq (its buffer is not, older ones are). */
uint32_t link_ring_gate_seq_shown(const struct link_ring_gate *g);

/* For the log and `mcui stats`: one stable name per state. */
const char *link_ring_state_str(enum link_ring_state s);

/* The M7's verdict on the ring as it last wrote it to its status block (enum
 * app_frame_verdict), for the same two readers; 0 when no M7 is there. */
uint32_t link_ring_core_m7_verdict(const struct link_ring *lr);

/*
 * The touch, which on this SoC the M7 reads (platform/fw_imx8mp/src/
 * touch_m7.c) and leaves in its status block. True with the edge in `out`
 * when the M7 has recorded a change of state since the last call; false when
 * nothing changed, the M7 is not there or is older than version 11, or the
 * M7 was writing just then (the next call takes it). An edge that brings
 * back the state last handed on (a press and a release between two calls,
 * or an M7 that started again) is not reported.
 */
bool link_ring_core_touch(struct link_ring *lr, struct link_ring_touch *out);

#endif /* MCUI_LINK_RING_CORE_H_ */

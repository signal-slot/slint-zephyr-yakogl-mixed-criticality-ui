/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The Supervisor's frame-ring producer (supervisor/core/link_ring_core.c)
 * against the M7's consumer (platform/fw_imx8mp/src/app_frame.c and
 * frame_policy.c), over one block of memory standing in for the M7's
 * non-cacheable window.
 *
 * tests/frame_ring covers the protocol header both cores share and
 * tests/app_frame the consumer's rejection rules. Neither has a producer in
 * it: they publish with the header's functions. This suite is the two real
 * ends together, which is where the questions are that neither answers alone:
 * does the M7 take what the Supervisor publishes, does the Supervisor read
 * back as "shown" what the M7 put on the panel, and do the rules the rich UI
 * reuses its buffers by (supervisor/core/rich_ui.c) keep it out of a buffer
 * the M7 is blending into or the LCDIF is scanning -- including when one of
 * the two cores is not there.
 *
 * What stands in for what:
 *   - the window is `window_mem`; the producer gets its address as its base
 *     pointer, exactly what link_ring.c gives it after mapping the real one;
 *   - m7_boot() and m7_tick() are the M7's main() reduced to the calls it
 *     makes on the ring, in its order (main.c: status_init, the page, then
 *     per tick the heartbeat, app_frame_select(), frame_policy_next(), the
 *     composite, `consumed`, the flip, and `shown` only once the flip
 *     latched). The decisions are the firmware's own code; only the pixels
 *     and the LCDIF are absent, replaced by two addresses: the buffer last
 *     blended into and the buffer being scanned;
 *   - ui_vsync() is rich_ui.c's frame loop reduced to its buffer rules: hand
 *     over the frame rendered last, pick a buffer whose frame is below
 *     display_hw_seq_shown() (never the one being rendered), render into it;
 *   - `G` is link_ring.c's gate, and ui_send(), link_seq_shown() and
 *     link_gate_opens() are that file's use of it: a frame is held while the
 *     gate is closed, `shown` is the gate's until it opens, and the held
 *     frame is handed over when it does. The gate is open from setup(), as
 *     in an image that starts no M7; the tests of the start's order close
 *     it first.
 *
 * Nothing here runs on a board, and no pixel is drawn.
 */

#include <zephyr/ztest.h>
#include <string.h>

#include "app_frame.h"
#include "frame_policy.h"
#include "link_ring_core.h"
#include "m7_mem.h"

/* ------------------------------------------------------------ the window */

static uint32_t window_mem[M7_UNCACHED_SIZE / sizeof(uint32_t)];

#define AT(addr) ((uint8_t *)window_mem + ((addr) - M7_UNCACHED_BASE))
#define STATUS ((volatile struct m7_status *)AT(M7_STATUS_ADDR))
#define RING ((volatile struct cluster_frame_ring *)AT(M7_RING_ADDR))
#define PAGE ((volatile struct cluster_m7_page *)AT(M7_PAGE_ADDR))

static struct link_ring L;
static struct link_ring_gate G;
static uint32_t now_ms;

/* ------------------------------------------------------------------ the M7 */

#define M7_OWN_BUFFER M7_FB_SCANOUT0_ADDR /* "one of the M7's own" on the panel */

static struct {
	struct app_frame_state st;
	struct frame_policy pol;
	uint32_t scan_pa;   /* what the LCDIF scans */
	uint32_t blend_pa;  /* the A53 buffer last blended into */
	uint32_t blend_seq;
	uint32_t blends;
	uint32_t latches;   /* flips to an A53 frame that latched */
	enum app_frame_verdict verdict;
} M7;

/* main() up to its loop: the status block with the map, the page, the
 * consumer's state. The heartbeat does not count yet. */
static void m7_boot(void)
{
	volatile struct m7_status *s = STATUS;

	memset((void *)s, 0, sizeof(*s));
	s->version = M7_STATUS_VERSION;
	s->fb_w = M7_FB_W;
	s->fb_h = M7_FB_H;
	s->ring_addr = M7_RING_ADDR;
	s->page_addr = M7_PAGE_ADDR;
	s->magic = M7_STATUS_MAGIC;
	cluster_m7_page_init(PAGE);

	memset(&M7, 0, sizeof(M7));
	app_frame_state_init(&M7.st);
	frame_policy_init(&M7.pol);
	M7.scan_pa = M7_OWN_BUFFER;
}

/* One turn of main()'s loop. `latch`: does the LCDIF take the flip this
 * tick (a missed vblank is a flip that does not). */
static void m7_tick(bool latch)
{
	struct frame_policy_in in = {
		.ui_up = true, .inplace_knob = true, .takeover = true, .render_due = true,
	};
	struct app_frame_pick pick;

	STATUS->heartbeat++;
	app_frame_select(RING, now_ms, &M7.st, &pick);
	M7.verdict = pick.verdict;
	STATUS->ring_verdict = (uint32_t)pick.verdict;
	in.have_frame = pick.verdict == APP_FRAME_OK;
	in.seq = pick.seq;

	switch (frame_policy_next(&in, &M7.pol)) {
	case FRAME_INPLACE:
		M7.blend_pa = pick.pa;
		M7.blend_seq = pick.seq;
		M7.blends++;
		frame_policy_composited(&M7.pol, pick.seq);
		cluster_frame_ring_consumed(RING, pick.seq);
		__fallthrough;
	case FRAME_REFLIP:
		if (latch) {
			M7.scan_pa = pick.pa;
			M7.latches++;
			frame_policy_flipped(&M7.pol);
			cluster_frame_ring_set_shown(RING, pick.seq);
		}
		break;
	case FRAME_FALLBACK:
		if (latch) {
			M7.scan_pa = M7_OWN_BUFFER;
		}
		break;
	default:
		break;
	}
}

/* ---------------------------------------------------------- the rich UI */

#define UI_BUFS 4

static struct {
	uint64_t pa[UI_BUFS];
	int nbufs;
	uint32_t seq_of[UI_BUFS];
	uint32_t seq;
	int rendering;
	uint32_t drawn, skipped;
} UI;

static void ui_init(void)
{
	memset(&UI, 0, sizeof(UI));
	UI.rendering = -1;
	UI.nbufs = link_ring_core_buffers(M7_FB_W, M7_FB_H, UI.pa, UI_BUFS);
}

/* rich_ui.c, send_frame(). Returns whether the link published it. */
static bool ui_send(int buf, bool alive)
{
	const struct cluster_frame f = {
		.pa = buf >= 0 ? UI.pa[buf] : 0,
		.width = M7_FB_W,
		.height = M7_FB_H,
		.stride_bytes = M7_FB_W * 4,
		.format = CLUSTER_FRAME_FMT_XRGB8888,
		.seq = ++UI.seq,
		.app_alive = alive,
	};

	if (buf >= 0) {
		UI.seq_of[buf] = f.seq;
	}
	/* link_ring.c, platform_link_send_frame() */
	if (link_ring_gate_hold(&G, &f)) {
		return false;
	}
	return link_ring_core_send_frame(&L, &f);
}

/* link_ring.c, platform_link_ring_seq_shown(). */
static uint32_t link_seq_shown(void)
{
	return G.open ? link_ring_core_seq_shown(&L) : link_ring_gate_seq_shown(&G);
}

/* link_ring.c, the thread's first pass after the start: the held frame, if
 * any, is handed over. Returns whether one was and was published. */
static bool link_gate_opens(void)
{
	struct cluster_frame f;

	return link_ring_gate_open(&G, &f) && link_ring_core_send_frame(&L, &f);
}

/* rich_ui.c, pick_buffer(). */
static int ui_pick(void)
{
	const uint32_t shown = link_seq_shown();

	for (int i = 0; i < UI.nbufs; i++) {
		if (i == UI.rendering) {
			continue;
		}
		if (UI.seq_of[i] == 0 || UI.seq_of[i] < shown) {
			return i;
		}
	}
	return -1;
}

/*
 * The pacing contract, as the one assertion the rest follows from: a buffer
 * the rich UI is about to draw into is neither the one the LCDIF scans nor
 * the one the M7 blended its layer into and has not got onto the panel yet.
 */
static void assert_buffer_is_nobodys(int buf)
{
	zassert_not_equal(UI.pa[buf], M7.scan_pa, "frame %u would be drawn into the buffer on the panel",
			  UI.seq + 1u);
	if (M7.pol.composited_seq != M7.pol.flipped_seq) {
		zassert_not_equal(UI.pa[buf], M7.blend_pa,
				  "frame %u would be drawn into the buffer the M7 is blending into",
				  UI.seq + 1u);
	}
}

/* One wake-up of rich_ui.c's loop with the application running. Returns
 * whether a frame was drawn. */
static bool ui_vsync(void)
{
	int buf;

	if (UI.rendering >= 0) {
		(void)ui_send(UI.rendering, true);
		UI.rendering = -1;
	}
	buf = ui_pick();
	if (buf < 0) {
		UI.skipped++;
		return false;
	}
	assert_buffer_is_nobodys(buf);
	UI.rendering = buf;
	UI.drawn++;
	return true;
}

/* ------------------------------------------------------------- the clock */

#define PERIOD_MS 16u

/* One panel period: the Supervisor's heartbeat, a turn of the M7's loop if
 * it runs, then the link's look at the window. */
static uint32_t period(bool m7_runs, bool latch)
{
	now_ms += PERIOD_MS;
	link_ring_core_heartbeat(&L);
	if (m7_runs) {
		m7_tick(latch);
	}
	return link_ring_core_poll(&L, now_ms);
}

static void setup(void *unused)
{
	ARG_UNUSED(unused);
	memset(window_mem, 0, sizeof(window_mem));
	memset(&M7, 0, sizeof(M7));
	M7.scan_pa = M7_OWN_BUFFER;
	now_ms = 1000u;
	link_ring_core_init(&L, window_mem, 0x1234u);
	link_ring_gate_init(&G);
	(void)link_ring_gate_open(&G, NULL);
	ui_init();
}

/* An M7 that boots and is seen to beat. */
static void m7_comes_up(void)
{
	m7_boot();
	(void)link_ring_core_poll(&L, now_ms); /* the block is there; nothing moved */
	zassert_not_equal(L.state, LINK_RING_UP, "a status block alone is not an M7");
	(void)period(true, true);
	(void)period(true, true);
	zassert_equal(L.state, LINK_RING_UP, "an M7 of this map that beats is UP, not %s",
		      link_ring_state_str(L.state));
}

/* ================================================================ the map */

ZTEST(link_ring, test_the_buffers_are_the_ones_the_m7_admits)
{
	uint64_t pa[8];

	zassert_equal(link_ring_core_buffers(M7_FB_W, M7_FB_H, pa, 8), (int)LINK_RING_BUFS,
		      "four buffers, however many are asked for");
	for (unsigned int i = 0; i < LINK_RING_BUFS; i++) {
		zassert_equal(pa[i], (uint64_t)M7_FB_A53_ADDR + i * M7_FB_STRIDE);
		zassert_true(app_frame_addr_ok(pa[i], M7_FB_H, M7_FB_W * 4u),
			     "the M7 refuses buffer %u at 0x%llx", i, pa[i]);
		zassert_true(pa[i] + M7_FB_BYTES <= M7_FB_BG_ADDR, "buffer %u reaches the background",
			     i);
	}
	zassert_equal(link_ring_core_buffers(M7_FB_W, M7_FB_H, pa, 2), 2, "no more than asked for");
	zassert_true(link_ring_core_buffers(1024, 600, pa, 4) < 0,
		     "the M7 composites one geometry; another panel gets no buffers");
}

ZTEST(link_ring, test_init_sets_up_a_ring_of_this_boot)
{
	uint32_t first;

	zassert_true(cluster_frame_ring_attached(RING), "the ring is set up");
	zassert_not_equal(RING->session, 0u, "with a session");
	zassert_equal(RING->session, L.session);
	zassert_equal(RING->produced, 0u);
	first = L.session;

	/* A ring an earlier boot left: its counters, and its session. */
	RING->produced = 77u;
	RING->shown = 70u;
	RING->a53_alive = 5000u;
	link_ring_core_init(&L, window_mem, first);
	zassert_true(cluster_frame_ring_attached(RING));
	zassert_equal(RING->produced, 0u, "the last boot's frames are gone");
	zassert_equal(RING->shown, 0u);
	zassert_equal(RING->a53_alive, 0u);
	zassert_not_equal(RING->session, first, "the same seed does not give the last boot's session");
	zassert_not_equal(RING->session, 0u);

	link_ring_core_init(&L, window_mem, 0u);
	zassert_not_equal(RING->session, 0u, "a zero seed still gives a session");
}

/* ============================================================== no M7 */

/*
 * The window is DDR nobody wrote: no status block, no page. The Supervisor
 * must go on -- its frames dropped and counted, every buffer free, the
 * snapshot invalid -- and keep beating, so that an M7 that starts later finds
 * a live ring.
 */
ZTEST(link_ring, test_without_an_m7_frames_are_dropped_and_counted_and_nothing_stalls)
{
	struct cluster_snapshot snap;
	struct cluster_snapshot zero;

	memset(&zero, 0, sizeof(zero));
	for (unsigned int i = 0; i < 200u; i++) {
		zassert_equal(period(false, false) & LINK_RING_EV_VSYNC, 0u, "nobody shows a frame");
		zassert_true(ui_vsync(), "vsync %u: the rich UI found no buffer with no M7", i);
	}
	zassert_equal(L.state, LINK_RING_NO_M7);
	zassert_equal(L.stats.published, 0u);
	zassert_equal(L.stats.dropped, 199u, "every frame handed over is counted");
	zassert_equal(UI.skipped, 0u);
	zassert_equal(link_ring_core_seq_shown(&L), UINT32_MAX, "every buffer is free");
	zassert_equal(RING->produced, 0u, "nothing was published");
	zassert_equal(RING->a53_alive, 200u, "the heartbeat goes on without an M7");
	zassert_equal(link_ring_core_m7_verdict(&L), 0u);

	memset(&snap, 0xff, sizeof(snap));
	link_ring_core_snapshot(&L, &snap);
	zassert_mem_equal(&snap, &zero, sizeof(snap), "the snapshot is all invalid");
}

/*
 * The carve-out survives a reset: a complete status block and page from an
 * M7 that ran before this boot. Its heartbeat is a number that does not
 * move, and that is all that tells it from a running one.
 */
ZTEST(link_ring, test_a_dead_m7s_remains_are_not_an_m7)
{
	m7_boot();
	STATUS->heartbeat = 123456u;
	for (unsigned int i = 0; i < 300u; i++) {
		(void)period(false, false);
		zassert_equal(L.state, LINK_RING_NO_M7, "believed a status block that does not move");
	}
	zassert_false(ui_send(0, true), "nothing is published to it");
	zassert_equal(L.stats.dropped, 1u);
}

ZTEST(link_ring, test_an_m7_that_starts_later_is_found_and_gets_the_next_frame)
{
	/* frames 1..5 are dropped: no M7 */
	for (unsigned int i = 0; i < 6u; i++) {
		(void)period(false, false);
		(void)ui_vsync();
	}
	zassert_equal(L.stats.dropped, 5u);

	m7_comes_up();
	for (unsigned int i = 0; i < 6u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_equal(M7.verdict, APP_FRAME_OK, "the M7 takes the Supervisor's frames: %s",
		      app_frame_verdict_str(M7.verdict));
	zassert_true(M7.latches >= 4u, "and shows them");
	zassert_equal(L.stats.dropped, 5u, "no more drops once it is up");
	/* The sender is 5 frames ahead of the ring's numbering. */
	zassert_equal(RING->shown + 5u, link_ring_core_seq_shown(&L),
		      "shown is reported in the sender's numbering");
}

/* ======================================================= publish and shown */

ZTEST(link_ring, test_the_m7_takes_what_is_published_as_it_expects_it)
{
	struct cluster_frame f = { 0 };

	m7_comes_up();
	zassert_true(ui_send(2, true));
	zassert_equal(L.stats.published, 1u);
	zassert_true(cluster_frame_ring_take(RING, &f));
	zassert_equal(f.pa, UI.pa[2]);
	zassert_equal(f.width, M7_FB_W);
	zassert_equal(f.height, M7_FB_H);
	zassert_equal(f.stride_bytes, M7_FB_W * 4u);
	zassert_equal(f.format, CLUSTER_FRAME_RING_FMT_XRGB8888,
		      "the ring's format code, not the AM62P DSS's (0x%x)", CLUSTER_FRAME_FMT_XRGB8888);
	zassert_equal(f.app_alive, 1u);
	zassert_equal(f.seq, 1u, "the ring numbers the frame");

	(void)period(true, true);
	zassert_equal(M7.verdict, APP_FRAME_OK, "%s", app_frame_verdict_str(M7.verdict));
	zassert_equal(M7.blend_pa, (uint32_t)UI.pa[2], "blended into the buffer that was rendered");
	zassert_equal(M7.scan_pa, (uint32_t)UI.pa[2], "and that buffer is on the panel");
	zassert_equal(RING->consumed, 1u);
	zassert_equal(RING->shown, 1u);
}

/*
 * What rich_ui.c reads as display_hw_seq_shown(): UINT32_MAX until anything
 * was published, then the first published frame's own seq (it is not free,
 * everything dropped before it is), then whatever the M7 latched -- and
 * never a frame it only composited.
 */
ZTEST(link_ring, test_shown_is_what_the_m7_latched_in_the_senders_numbering)
{
	uint32_t ev;

	zassert_equal(link_ring_core_seq_shown(&L), UINT32_MAX);
	zassert_false(ui_send(0, true), "seq 1: dropped, no M7");
	zassert_false(ui_send(1, true), "seq 2: dropped, no M7");
	m7_comes_up();
	zassert_equal(link_ring_core_seq_shown(&L), UINT32_MAX, "still nothing published");

	zassert_true(ui_send(0, true), "seq 3: published as the ring's 1");
	zassert_equal(link_ring_core_seq_shown(&L), 3u,
		      "the first published frame is not below `shown`: its buffer is held");

	/* The M7 composites it and the flip does not latch. */
	ev = period(true, false);
	zassert_equal(RING->consumed, 1u);
	zassert_equal(ev & LINK_RING_EV_VSYNC, 0u, "composited is not shown: no vsync");
	zassert_equal(L.stats.vsyncs, 0u);

	zassert_true(ui_send(1, true), "seq 4");
	ev = period(true, false);
	zassert_equal(ev & LINK_RING_EV_VSYNC, 0u);
	zassert_equal(link_ring_core_seq_shown(&L), 3u);

	/* Now it latches: the newest frame, the ring's 2, the sender's 4. */
	ev = period(true, true);
	zassert_not_equal(ev & LINK_RING_EV_VSYNC, 0u, "a latched flip to a new frame is the vsync");
	zassert_equal(RING->shown, 2u);
	zassert_equal(link_ring_core_seq_shown(&L), 4u);

	/* Nothing new published: the M7 flips nothing, and no vsync is made up. */
	for (unsigned int i = 0; i < 5u; i++) {
		zassert_equal(period(true, true) & LINK_RING_EV_VSYNC, 0u);
	}
	zassert_equal(L.stats.vsyncs, 1u, "one vsync per frame put on the panel");
	zassert_equal(M7.blends, 2u, "and one blend per published frame");
}

/* ===================================================== the pacing contract */

/*
 * The steady state rich_ui.c was written for: a frame per vsync, the M7
 * latching every flip. Four buffers are then enough for the loop never to
 * find none free, and no frame is drawn into a buffer the M7 or the panel
 * holds (ui_vsync() asserts it for every frame).
 */
ZTEST(link_ring, test_pacing_a_frame_per_vsync_and_never_into_a_held_buffer)
{
	m7_comes_up();
	for (unsigned int i = 0; i < 600u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_equal(UI.skipped, 0u, "the loop found no free buffer %u times", UI.skipped);
	zassert_equal(UI.drawn, 600u);
	zassert_equal(L.stats.published, 599u, "every frame but the one in flight was published");
	zassert_equal(L.stats.dropped, 0u);
	zassert_true(M7.latches >= 598u, "and shown: %u", M7.latches);
	zassert_equal(M7.st.rejected, 0u, "the M7 refused none");
	zassert_equal(L.stats.shown_unknown, 0u);
}

/*
 * The same with the two things a board adds: flips that miss their vblank,
 * and a sender that misses a vsync. Frames are skipped; the rule is not
 * broken (the assertion in ui_vsync()), the loop does not stop, and the M7
 * never blends twice into one frame.
 */
ZTEST(link_ring, test_pacing_survives_missed_vblanks_and_a_slow_sender)
{
	uint32_t lcg = 12345u;
	uint32_t longest_gap = 0u, gap = 0u;

	m7_comes_up();
	for (unsigned int i = 0; i < 5000u; i++) {
		bool latch, draw;

		lcg = lcg * 1664525u + 1013904223u;
		latch = ((lcg >> 16) % 4u) != 0u; /* one flip in four does not latch */
		draw = ((lcg >> 24) % 5u) != 0u;  /* the sender misses one vsync in five */
		if (draw && ui_vsync()) {
			gap = 0u;
		} else {
			gap++;
			longest_gap = MAX(longest_gap, gap);
		}
		(void)period(true, latch);
	}
	zassert_true(UI.drawn > 3000u, "the loop kept drawing: %u frames in 5000 vsyncs", UI.drawn);
	zassert_true(longest_gap < 12u, "it went %u vsyncs without a frame", longest_gap);
	zassert_true(M7.blends <= L.stats.published, "a frame was blended into twice");
	zassert_true(M7.latches > 2000u, "frames reached the panel: %u", M7.latches);
	zassert_equal(M7.st.rejected, 0u);
	zassert_equal(L.stats.dropped, 0u);
}

/*
 * The sender's "hide" (rich_ui.c when the application slot is not RUNNING):
 * app_alive 0 and no buffer. The M7 has no plane to turn off; it refuses the
 * address and paints the screen itself, in a buffer of its own.
 */
ZTEST(link_ring, test_the_hide_frame_gives_the_m7s_own_picture_and_frees_every_buffer)
{
	m7_comes_up();
	for (unsigned int i = 0; i < 10u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_equal(M7.verdict, APP_FRAME_OK);
	zassert_not_equal(M7.scan_pa, M7_OWN_BUFFER, "an A53 buffer is on the panel");

	/* rich_ui.c: nothing in flight, then the hide. */
	UI.rendering = -1;
	zassert_true(ui_send(-1, false), "the hide is published");
	zassert_equal(L.stats.hidden, 1u);
	(void)period(true, true);
	zassert_equal(M7.verdict, APP_FRAME_BAD_ADDRESS, "the M7 refuses a frame with no buffer: %s",
		      app_frame_verdict_str(M7.verdict));
	zassert_equal(M7.scan_pa, M7_OWN_BUFFER, "and shows its own picture");
	for (unsigned int i = 0; i < 20u; i++) {
		zassert_equal(period(true, true) & LINK_RING_EV_VSYNC, 0u,
			      "no frame of ours is shown while hidden");
	}

	/* The application is back. */
	for (unsigned int i = 0; i < 10u; i++) {
		zassert_true(ui_vsync(), "vsync %u after the hide: no buffer", i);
		(void)period(true, true);
	}
	zassert_equal(M7.verdict, APP_FRAME_OK);
	zassert_not_equal(M7.scan_pa, M7_OWN_BUFFER);
	zassert_equal(L.stats.dropped, 0u);
}

/* ========================================================== heartbeat loss */

/* The A53's side stops (the Supervisor's main loop no longer runs): the M7
 * must drop its frame after CLUSTER_FRAME_RING_TIMEOUT_MS, and take the
 * frames again when the beat returns. */
ZTEST(link_ring, test_the_m7_drops_a_supervisor_that_stops_beating)
{
	m7_comes_up();
	for (unsigned int i = 0; i < 5u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_equal(M7.verdict, APP_FRAME_OK);

	/* No heartbeat: only the M7 and the clock move. */
	for (uint32_t t = 0; t < CLUSTER_FRAME_RING_TIMEOUT_MS - PERIOD_MS; t += PERIOD_MS) {
		now_ms += PERIOD_MS;
		m7_tick(true);
		zassert_not_equal(M7.verdict, APP_FRAME_GONE, "gone %u ms early", 1500u - t);
	}
	now_ms += 2u * PERIOD_MS;
	m7_tick(true);
	zassert_equal(M7.verdict, APP_FRAME_GONE, "a silent Supervisor is still believed: %s",
		      app_frame_verdict_str(M7.verdict));
	m7_tick(true);
	zassert_equal(M7.scan_pa, M7_OWN_BUFFER, "its last frame is off the panel");

	/* It beats again and publishes. */
	for (unsigned int i = 0; i < 6u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_equal(M7.verdict, APP_FRAME_OK);
	zassert_not_equal(M7.scan_pa, M7_OWN_BUFFER);
}

/*
 * The M7 stops. The Supervisor must notice (its state, its snapshot), must
 * not hang, and must not draw into the buffer the dead M7 left on the panel.
 * When the M7 runs again it finds a frame newer than the one it showed, and
 * showing it gives every buffer back.
 */
ZTEST(link_ring, test_the_supervisor_survives_an_m7_that_stops_and_returns)
{
	struct cluster_vehicle_state v = { .speed_kmh_x10 = 500, .valid = CLUSTER_VEHICLE_VALID_SPEED };
	struct cluster_snapshot snap;
	uint32_t shown_at_loss, ev = 0u;
	uint32_t panel;
	unsigned int drawn_while_lost = 0u;

	m7_comes_up();
	cluster_vehicle_publish(PAGE, &v);
	for (unsigned int i = 0; i < 10u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	link_ring_core_snapshot(&L, &snap);
	zassert_equal(snap.sensors[CLUSTER_SENSOR_SPEED_KMH_X10].flags, CLUSTER_SENSOR_VALID);
	shown_at_loss = link_ring_core_seq_shown(&L);
	panel = M7.scan_pa;

	/* The M7 is gone; the Supervisor's loop goes on. */
	for (uint32_t t = 0; t + PERIOD_MS < CLUSTER_FRAME_RING_TIMEOUT_MS; t += PERIOD_MS) {
		ev = period(false, false);
		zassert_equal(L.state, LINK_RING_UP, "lost %u ms early", 1500u - t);
		drawn_while_lost += ui_vsync() ? 1u : 0u;
	}
	ev = period(false, false);
	ev |= period(false, false);
	zassert_equal(L.state, LINK_RING_LOST, "an M7 that stopped is still UP");
	zassert_not_equal(ev & LINK_RING_EV_STATE, 0u);
	zassert_not_equal(ev & LINK_RING_EV_SNAPSHOT, 0u, "the snapshot's validity changed");
	zassert_equal(L.stats.m7_lost, 1u);
	link_ring_core_snapshot(&L, &snap);
	zassert_equal(snap.sensors[CLUSTER_SENSOR_SPEED_KMH_X10].flags, 0u,
		      "a lost M7's values are not valid");

	for (unsigned int i = 0; i < 500u; i++) {
		(void)period(false, false);
		drawn_while_lost += ui_vsync() ? 1u : 0u; /* asserts: never the panel's buffer */
	}
	zassert_equal(link_ring_core_seq_shown(&L), shown_at_loss,
		      "`shown` stays at the frame the dead M7 left on the panel");
	zassert_equal(M7.scan_pa, panel);
	zassert_true(drawn_while_lost <= 3u,
		     "three buffers are not the panel's; %u frames were drawn", drawn_while_lost);
	zassert_true(UI.skipped > 500u, "the loop skips, it does not stop");
	zassert_equal(L.stats.dropped, 0u, "the frames are in the ring for an M7 that returns");

	/* The M7 restarts (its status block and page are written anew). */
	m7_boot();
	M7.scan_pa = panel; /* the LCDIF keeps scanning until the M7 flips */
	for (unsigned int i = 0; i < 8u; i++) {
		(void)period(true, true);
		(void)ui_vsync();
	}
	zassert_equal(L.state, LINK_RING_UP);
	zassert_equal(M7.verdict, APP_FRAME_OK, "%s", app_frame_verdict_str(M7.verdict));
	zassert_true(link_ring_core_seq_shown(&L) > shown_at_loss, "`shown` moves again");
	UI.skipped = 0u;
	for (unsigned int i = 0; i < 50u; i++) {
		(void)period(true, true);
		(void)ui_vsync();
	}
	zassert_equal(UI.skipped, 0u, "and the loop has its buffers back");
}

/*
 * The case in which frames are handed over while the M7 is known to be lost:
 * the application was down when the M7 stopped (so no buffer was in flight
 * and the ring's newest frame is the hide, which has no buffer) and comes
 * back before the M7 does. Its frames must be in the ring when the M7
 * returns; were they dropped, the M7 would find only the hide, show nothing
 * of ours, and the buffers those frames were drawn into would never be free.
 */
ZTEST(link_ring, test_frames_handed_over_while_the_m7_is_lost_are_not_stranded)
{
	m7_comes_up();
	for (unsigned int i = 0; i < 10u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	UI.rendering = -1;
	zassert_true(ui_send(-1, false));
	(void)period(true, true);
	(void)period(true, true);
	zassert_equal(M7.scan_pa, M7_OWN_BUFFER);

	for (uint32_t t = 0; t < CLUSTER_FRAME_RING_TIMEOUT_MS + 100u; t += PERIOD_MS) {
		(void)period(false, false);
	}
	zassert_equal(L.state, LINK_RING_LOST);

	/* The application is back; the M7 is not. */
	for (unsigned int i = 0; i < 30u; i++) {
		(void)period(false, false);
		(void)ui_vsync();
	}
	zassert_true(UI.skipped > 20u, "with nobody showing frames the loop runs out of buffers");
	zassert_equal(L.stats.dropped, 0u, "the frames are in the ring");

	m7_boot();
	UI.skipped = 0u;
	for (unsigned int i = 0; i < 30u; i++) {
		(void)period(true, true);
		(void)ui_vsync();
	}
	zassert_equal(L.state, LINK_RING_UP);
	zassert_equal(M7.verdict, APP_FRAME_OK, "%s", app_frame_verdict_str(M7.verdict));
	zassert_not_equal(M7.scan_pa, M7_OWN_BUFFER, "a frame of ours is on the panel again");
	zassert_true(UI.skipped <= 4u, "the loop did not get its buffers back: %u skips", UI.skipped);
}

/* ============================================================ another map */

static void expect_mismatch(const char *what)
{
	for (unsigned int i = 0; i < 4u; i++) {
		(void)period(true, true);
	}
	zassert_equal(L.state, LINK_RING_MISMATCH, "%s: %s", what, link_ring_state_str(L.state));
	zassert_false(ui_send(0, true), "%s: a frame was published", what);
	zassert_equal(RING->produced, 0u, "%s", what);
	zassert_equal(link_ring_core_seq_shown(&L), UINT32_MAX,
		      "%s: its own buffers are on the panel, ours are free", what);
}

ZTEST(link_ring, test_an_m7_of_an_older_status_block_is_not_published_to)
{
	m7_boot();
	STATUS->version = 9u; /* before the page */
	expect_mismatch("status version 9");
}

ZTEST(link_ring, test_an_m7_of_another_panel_is_not_published_to)
{
	m7_boot();
	STATUS->fb_w = 1024u;
	STATUS->fb_h = 600u;
	expect_mismatch("a 1024x600 M7");
}

ZTEST(link_ring, test_an_m7_with_the_ring_elsewhere_is_not_published_to)
{
	m7_boot();
	STATUS->ring_addr = M7_RING_ADDR + 0x1000u;
	expect_mismatch("another ring address");
}

/* The M7 says in its page which ring version it accepts. One built against
 * another frame_ring.h must not be fed frames it would refuse one by one. */
ZTEST(link_ring, test_an_m7_that_accepts_another_ring_version_is_not_published_to)
{
	struct cluster_snapshot snap;

	m7_boot();
	PAGE->ring_version = CLUSTER_FRAME_RING_VERSION - 1u;
	expect_mismatch("ring version - 1");
	link_ring_core_snapshot(&L, &snap);
	zassert_equal(snap.gen, 0u, "and its page is not read as a vehicle state");

	m7_boot();
	PAGE->magic = 0u;
	expect_mismatch("no page");
}

/*
 * The ring's own header spoiled under a running pair (the window is memory a
 * debugger, or a second producer, can write). The M7 names what it sees; the
 * Supervisor stops publishing into a ring that is not this boot's and counts
 * it, and goes on when the ring is its own again.
 */
ZTEST(link_ring, test_a_ring_of_the_wrong_version_magic_or_session_is_not_published_into)
{
	const uint32_t session = RING->session;
	uint32_t produced;

	m7_comes_up();
	zassert_true(ui_send(0, true));
	(void)period(true, true);
	zassert_equal(M7.verdict, APP_FRAME_OK);
	produced = RING->produced;

	RING->version = CLUSTER_FRAME_RING_VERSION - 1u;
	(void)period(true, true);
	zassert_equal(M7.verdict, APP_FRAME_OLD_PRODUCER, "%s", app_frame_verdict_str(M7.verdict));
	zassert_false(ui_send(1, true), "published into a ring of another version");
	zassert_equal(L.stats.foreign, 1u);
	RING->version = CLUSTER_FRAME_RING_VERSION;

	RING->magic = 0u;
	(void)period(true, true);
	zassert_equal(M7.verdict, APP_FRAME_NO_RING, "%s", app_frame_verdict_str(M7.verdict));
	zassert_false(ui_send(2, true), "published into a ring without its magic");
	RING->magic = CLUSTER_FRAME_RING_MAGIC;

	RING->session = session + 1u;
	zassert_false(ui_send(3, true), "published into another boot's ring");
	RING->session = session;

	zassert_equal(L.stats.foreign, 3u);
	zassert_equal(L.stats.dropped, 3u);
	zassert_equal(RING->produced, produced, "nothing reached the ring meanwhile");
	zassert_true(ui_send(1, true), "the ring is this boot's again");
	(void)period(true, true);
	(void)period(true, true);
	zassert_equal(M7.verdict, APP_FRAME_OK, "%s", app_frame_verdict_str(M7.verdict));
}

/* A frame the M7 would refuse is not published: it would never be shown and
 * its buffer would never come back. */
ZTEST(link_ring, test_a_frame_the_m7_would_refuse_is_refused_here)
{
	struct cluster_frame f = {
		.pa = M7_FB_A53_ADDR, .width = M7_FB_W, .height = M7_FB_H,
		.stride_bytes = M7_FB_W * 4, .format = CLUSTER_FRAME_FMT_XRGB8888,
		.seq = 1, .app_alive = 1,
	};
	struct cluster_frame bad;

	m7_comes_up();

	bad = f;
	bad.pa = M7_FB_BG_ADDR; /* the background picture */
	zassert_false(link_ring_core_send_frame(&L, &bad));
	bad.pa = M7_FB_SCANOUT0_ADDR;
	zassert_false(link_ring_core_send_frame(&L, &bad));
	bad.pa = M7_FB_A53_ADDR + 4u;
	zassert_false(link_ring_core_send_frame(&L, &bad));
	bad.pa = 0x48000000u; /* the Supervisor's own RAM, as the AM62P link takes it */
	zassert_false(link_ring_core_send_frame(&L, &bad));
	bad = f;
	bad.width = 1024;
	zassert_false(link_ring_core_send_frame(&L, &bad));
	bad = f;
	bad.stride_bytes = M7_FB_W * 2;
	bad.format = CLUSTER_FRAME_FMT_RGB565; /* the software compositor's frames */
	zassert_false(link_ring_core_send_frame(&L, &bad));
	bad = f;
	bad.format = CLUSTER_FRAME_RING_FMT_XRGB8888; /* the sender speaks ipc.h's codes */
	zassert_false(link_ring_core_send_frame(&L, &bad));

	zassert_equal(L.stats.refused, 7u);
	zassert_equal(L.stats.dropped, 7u);
	zassert_equal(RING->produced, 0u);
	zassert_true(link_ring_core_send_frame(&L, &f), "and the right one goes out");
}

/* An M7 of another map takes over from one of this map and hands back (two
 * reloads of the M7 under one Supervisor). The frames dropped in between
 * hold their buffers only until the first frame published after it is
 * shown. */
ZTEST(link_ring, test_frames_dropped_under_another_map_do_not_hold_their_buffers)
{
	m7_comes_up();
	for (unsigned int i = 0; i < 6u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	STATUS->fb_w = 1024u;
	M7.scan_pa = M7_OWN_BUFFER; /* it shows its own picture */
	for (unsigned int i = 0; i < 20u; i++) {
		(void)period(true, true);
		zassert_true(ui_vsync(), "a buffer was held under an M7 of another map");
	}
	zassert_equal(L.state, LINK_RING_MISMATCH);
	zassert_true(L.stats.dropped >= 19u);

	STATUS->fb_w = M7_FB_W;
	UI.skipped = 0u;
	for (unsigned int i = 0; i < 20u; i++) {
		(void)period(true, true);
		(void)ui_vsync();
	}
	zassert_equal(L.state, LINK_RING_UP);
	zassert_equal(M7.verdict, APP_FRAME_OK);
	zassert_true(UI.skipped <= 2u, "the loop did not get its buffers back: %u skips", UI.skipped);
}

/* ============================================================ wrap-around */

/*
 * The ring's counter wraps after 2^32 frames (two years at 60 a second; an
 * A53 restart that adopts a ring will inherit whatever it holds). Sequence 0
 * is the protocol's "nothing published", so the frame that lands on it is
 * never taken -- one frame, during which the M7 shows its own picture -- and
 * everything after it must work as before: frames taken, `shown` translated,
 * buffers coming back.
 */
ZTEST(link_ring, test_the_rings_sequence_numbers_wrap)
{
	uint32_t latches;

	m7_comes_up();
	RING->produced = 0xfffffffau; /* the producer's own counter, six frames short */
	for (unsigned int i = 0; i < 5u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_equal(M7.verdict, APP_FRAME_OK);
	zassert_true(RING->shown >= 0xfffffffbu, "shown 0x%x", RING->shown);
	zassert_equal(UI.skipped, 0u);

	latches = M7.latches;
	for (unsigned int i = 0; i < 40u; i++) {
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_true(RING->produced < 100u, "the counter wrapped: 0x%x", RING->produced);
	zassert_equal(M7.verdict, APP_FRAME_OK, "%s", app_frame_verdict_str(M7.verdict));
	zassert_true(RING->shown > 30u && RING->shown < 100u, "shown %u", RING->shown);
	zassert_true(M7.latches - latches >= 37u, "frames were lost at the wrap: %u of 40 shown",
		     M7.latches - latches);
	zassert_true(UI.skipped <= 2u, "the loop lost its buffers at the wrap: %u skips", UI.skipped);
	/* the sender's own numbering never wrapped: 45 frames, 44 handed over */
	zassert_equal(link_ring_core_seq_shown(&L), 44u);
	zassert_equal(L.stats.shown_unknown, 0u);
}

/* ============================================================ the snapshot */

static const struct cluster_vehicle_state driving = {
	.time_ms = 123456u,
	.speed_kmh_x10 = 873,
	.engine_rpm = 2950,
	.gear = 4,
	.fuel_ml = 31200,
	.fuel_tank_ml = 45000,
	.odometer_m = 1234567,
	.trip_m = 8900,
	.valid = CLUSTER_VEHICLE_VALID_SPEED | CLUSTER_VEHICLE_VALID_RPM | CLUSTER_VEHICLE_VALID_GEAR |
		 CLUSTER_VEHICLE_VALID_FUEL | CLUSTER_VEHICLE_VALID_TANK |
		 CLUSTER_VEHICLE_VALID_ODOMETER | CLUSTER_VEHICLE_VALID_TRIP |
		 CLUSTER_VEHICLE_VALID_INDICATOR,
	.lamps = CLUSTER_VEHICLE_LAMP_TURN_RIGHT | CLUSTER_VEHICLE_LAMP_BLINK_ON |
		 CLUSTER_VEHICLE_LAMP_LOW_BEAM | CLUSTER_VEHICLE_ENGINE_RUNNING | CLUSTER_VEHICLE_IGNITION,
	.warnings = CLUSTER_WARN_FUEL_LOW,
	.source = CLUSTER_VEHICLE_SOURCE_DEMO,
};

static void expect_sensor(const struct cluster_snapshot *s, int id, int32_t value)
{
	zassert_equal(s->sensors[id].flags, CLUSTER_SENSOR_VALID, "sensor %d is not valid", id);
	zassert_equal(s->sensors[id].value, value, "sensor %d: %d, not %d", id, s->sensors[id].value,
		      value);
	zassert_equal(s->sensors[id].timestamp_ms, driving.time_ms, "sensor %d: the M7's clock", id);
}

ZTEST(link_ring, test_the_vehicle_page_becomes_the_snapshot)
{
	struct cluster_snapshot s;
	uint32_t ev;

	m7_comes_up();
	link_ring_core_snapshot(&L, &s);
	zassert_equal(s.gen, 0u, "an M7 that has published no vehicle state gives no values");
	zassert_equal(s.sensors[CLUSTER_SENSOR_SPEED_KMH_X10].flags, 0u);

	cluster_vehicle_publish(PAGE, &driving);
	ev = period(true, true);
	zassert_not_equal(ev & LINK_RING_EV_SNAPSHOT, 0u, "a new vehicle state is an event");
	zassert_equal(period(true, true) & LINK_RING_EV_SNAPSHOT, 0u, "and only one");

	link_ring_core_snapshot(&L, &s);
	zassert_equal(s.gen, 1u, "the first publish");
	zassert_equal(s.warnings, CLUSTER_WARN_FUEL_LOW);
	expect_sensor(&s, CLUSTER_SENSOR_SPEED_KMH_X10, 873);
	expect_sensor(&s, CLUSTER_SENSOR_ENGINE_RPM, 2950);
	expect_sensor(&s, CLUSTER_SENSOR_GEAR, 4);
	expect_sensor(&s, CLUSTER_SENSOR_FUEL_ML, 31200);
	expect_sensor(&s, CLUSTER_SENSOR_FUEL_TANK_ML, 45000);
	expect_sensor(&s, CLUSTER_SENSOR_ODOMETER_M, 1234567);
	expect_sensor(&s, CLUSTER_SENSOR_TRIP_SINCE_REFUEL_M, 8900);
	expect_sensor(&s, CLUSTER_SENSOR_INDICATOR, 2); /* the switch: right */

	/* What the page does not carry is absent, not invented. */
	zassert_equal(s.input_gen, 0u);
	zassert_equal(s.safety_frame, 0u);
	zassert_equal(s.safety_bg_opaque, 0u);
	zassert_equal(s.a53_alive, 0u);
	zassert_equal(s.scene, 0u, "the page has no scene: the meter cluster");
	zassert_equal(s.sensors[CLUSTER_SENSOR_HEART_RATE_BPM].flags, 0u);
	zassert_equal(s.sensors[CLUSTER_SENSOR_SPO2_PCT].flags, 0u);
	zassert_equal(s.sensors[CLUSTER_SENSOR_RESP_RATE].flags, 0u);
	zassert_equal(s.sensors[CLUSTER_SENSOR_LEAD_STATUS].flags, 0u);
	zassert_equal(s.sensors[CLUSTER_SENSOR_HEART_RATE_BPM].value, 0);
}

ZTEST(link_ring, test_a_value_the_m7_does_not_vouch_for_is_invalid)
{
	struct cluster_vehicle_state v = driving;
	struct cluster_snapshot s;

	m7_comes_up();
	/* Ignition off, as lib/platform_core publishes it: the tank and the
	 * odometer stay valid, the rest does not -- and the numbers are still
	 * in the page. */
	v.valid = CLUSTER_VEHICLE_VALID_TANK | CLUSTER_VEHICLE_VALID_ODOMETER;
	cluster_vehicle_publish(PAGE, &v);
	(void)period(true, true);
	link_ring_core_snapshot(&L, &s);

	expect_sensor(&s, CLUSTER_SENSOR_FUEL_TANK_ML, 45000);
	expect_sensor(&s, CLUSTER_SENSOR_ODOMETER_M, 1234567);
	for (int id = 0; id < CLUSTER_SENSOR_COUNT; id++) {
		if (id == CLUSTER_SENSOR_FUEL_TANK_ML || id == CLUSTER_SENSOR_ODOMETER_M) {
			continue;
		}
		zassert_equal(s.sensors[id].flags, 0u, "sensor %d reads valid", id);
		zassert_equal(s.sensors[id].value, 0, "sensor %d carries a number it may not show", id);
	}
}

/* The M7 is another core that does not wait: a record it is half-way through
 * writing must not replace the last whole one. */
ZTEST(link_ring, test_a_vehicle_state_being_written_keeps_the_last_whole_one)
{
	struct cluster_snapshot s;

	m7_comes_up();
	cluster_vehicle_publish(PAGE, &driving);
	(void)period(true, true);

	PAGE->vehicle.gen |= 1u; /* the writer is in the middle of the next one */
	PAGE->vehicle.speed_kmh_x10 = 9999;
	zassert_equal(period(true, true) & LINK_RING_EV_SNAPSHOT, 0u);
	link_ring_core_snapshot(&L, &s);
	expect_sensor(&s, CLUSTER_SENSOR_SPEED_KMH_X10, 873);

	PAGE->vehicle.gen += 1u; /* ...and done */
	zassert_not_equal(period(true, true) & LINK_RING_EV_SNAPSHOT, 0u);
	link_ring_core_snapshot(&L, &s);
	zassert_equal(s.sensors[CLUSTER_SENSOR_SPEED_KMH_X10].value, 9999);
	zassert_equal(s.gen, 2u);
}

/* ============================================ before the link is ready */

/*
 * With CONFIG_MCUI_M7_BOOT the rich UI's thread runs while the link's thread
 * still loads the M7 (link_ring.c): EGL wants its buffers at once, and the
 * ring's state is not to be touched yet.
 */
ZTEST(link_ring, test_the_buffers_are_given_out_before_the_link_is_ready)
{
	const uint32_t produced = RING->produced, alive = RING->a53_alive;
	uint64_t pa[UI_BUFS];

	link_ring_gate_init(&G); /* closed: the start is under way */
	zassert_equal(link_ring_core_buffers(M7_FB_W, M7_FB_H, pa, UI_BUFS), UI_BUFS,
		      "the buffers are addresses: no state, no window");
	for (int i = 0; i < UI_BUFS; i++) {
		zassert_equal(pa[i], (uint64_t)M7_FB_A53_ADDR + (uint64_t)i * M7_FB_STRIDE);
	}
	zassert_equal(link_seq_shown(), UINT32_MAX, "nothing handed over: every buffer is free");
	ui_init();
	zassert_equal(ui_pick(), 0);
	zassert_equal(RING->produced, produced, "the ring was not written");
	zassert_equal(RING->a53_alive, alive);
	zassert_equal(L.stats.published + L.stats.dropped, 0u);
}

/*
 * The frame is finished before the M7's start is: held, its buffer not
 * given out again, and handed over when the gate opens, where it is the
 * M7's first picture.
 */
ZTEST(link_ring, test_a_frame_finished_before_the_link_is_ready_is_held_and_shown)
{
	const uint32_t produced = RING->produced;

	link_ring_gate_init(&G);
	UI.rendering = ui_pick();
	zassert_equal(UI.rendering, 0);
	zassert_false(ui_send(0, true), "not published yet");
	UI.rendering = -1;
	zassert_true(G.held);
	zassert_equal(RING->produced, produced, "the ring is the start's: nothing was written");
	zassert_equal(L.stats.published + L.stats.dropped, 0u, "neither published nor dropped");
	zassert_equal(link_seq_shown(), 1u, "the held frame's buffer is not free");
	zassert_equal(ui_pick(), 1, "the next frame is drawn into another one");

	/* the start: the M7 is released, STARTING (m7_boot_core.c) */
	link_ring_core_m7_released(&L);
	zassert_true(link_gate_opens(), "the held frame is published at the first pass");
	zassert_false(G.held);
	zassert_equal(RING->produced, produced + 1u);
	zassert_equal(L.stats.published, 1u);
	zassert_equal(link_seq_shown(), 1u, "still held, now by the ring's rule");
	zassert_false(link_gate_opens(), "once");

	/* The M7 of this suite has no session from a control block (that is
	 * tests/m7_boot): it believes the ring once it has seen it beat. */
	m7_boot();
	for (int i = 0; i < 4 && M7.latches == 0u; i++) {
		(void)period(true, true);
	}
	zassert_equal(M7.blend_pa, (uint32_t)UI.pa[0], "the M7 takes the frame that was held");
	zassert_equal(M7.scan_pa, (uint32_t)UI.pa[0], "and it is on the panel");
	(void)period(true, true);
	zassert_true(L.stats.vsyncs != 0u, "reported as a vsync");
	zassert_equal(L.shown, 1u);
	for (int i = 0; i < 20; i++) { /* and the loop goes on from there */
		(void)ui_vsync();
		(void)period(true, true);
	}
	zassert_true(UI.drawn >= 18u, "%u frames drawn in 20 periods", UI.drawn);
	zassert_equal(L.stats.dropped, 0u);
}

/* More than one frame before the gate opens: the M7 shows only the newest it
 * finds, so the newest is kept; the older ones' buffers are free again. */
ZTEST(link_ring, test_of_the_frames_held_the_newest_is_handed_over)
{
	link_ring_gate_init(&G);
	zassert_false(ui_send(0, true));
	zassert_false(ui_send(1, true));
	zassert_false(ui_send(2, true));
	zassert_equal(G.replaced, 2u, "two older frames gave way: counted");
	zassert_equal(link_seq_shown(), 3u);
	zassert_equal(ui_pick(), 0, "the buffers of the replaced frames are free");
	UI.seq_of[0] = 0;
	UI.seq_of[1] = 0;
	zassert_equal(ui_pick(), 0);

	link_ring_core_m7_released(&L);
	zassert_true(link_gate_opens());
	zassert_equal(L.stats.published, 1u);
	m7_boot();
	for (int i = 0; i < 4 && M7.latches == 0u; i++) {
		(void)period(true, true);
	}
	zassert_equal(M7.scan_pa, (uint32_t)UI.pa[2], "the newest frame is the one shown");
	zassert_equal(M7.blends, 1u, "and the only one the M7 was given");
	(void)period(true, true);
	zassert_equal(link_seq_shown(), 3u);
}

/* The start ended without an M7 (nothing staged, a refusal): the held frame
 * is dropped like any frame without an M7, counted, and holds no buffer. */
ZTEST(link_ring, test_a_frame_held_for_a_start_that_fails_is_dropped_and_counted)
{
	link_ring_gate_init(&G);
	zassert_false(ui_send(0, true));
	zassert_equal(link_seq_shown(), 1u);
	zassert_false(link_gate_opens(), "NO_M7: handed over and not published");
	zassert_equal(L.stats.dropped, 1u);
	zassert_equal(L.stats.published, 0u);
	zassert_equal(link_seq_shown(), UINT32_MAX, "every buffer is free");
	zassert_false(ui_send(1, true));
	zassert_equal(L.stats.dropped, 2u, "the gate is open: frames go to the link");
}

/* A link that starts nothing opens the gate at once: nothing is ever held. */
ZTEST(link_ring, test_an_open_gate_holds_nothing)
{
	struct cluster_frame f = { .seq = 7u };
	struct cluster_frame out = { .seq = 99u };

	link_ring_gate_init(&G);
	zassert_false(link_ring_gate_open(&G, &out), "nothing was held");
	zassert_equal(out.seq, 99u, "and nothing is given back");
	zassert_false(link_ring_gate_hold(&G, &f), "open: the frame is the caller's to hand over");
	zassert_false(G.held);
	zassert_equal(G.replaced, 0u);
	zassert_equal(link_ring_gate_seq_shown(&G), UINT32_MAX);
	zassert_false(link_ring_gate_open(&G, &out));
}

ZTEST_SUITE(link_ring, NULL, NULL, setup, NULL, NULL);

/* ------------------------------------------------------------- the touch */

/* What the M7's touch_publish() does: the state first, the number last. */
static void m7_touch(bool down, int32_t x, int32_t y)
{
	volatile struct m7_status *s = STATUS;

	s->touch_x = x;
	s->touch_y = y;
	s->touch_down = down ? 1u : 0u;
	s->touch_seq++;
}

ZTEST(link_ring, test_the_m7s_touch_edges_are_handed_on_once_each)
{
	struct link_ring_touch t;

	zassert_false(link_ring_core_touch(&L, &t), "no M7: no touch");
	m7_comes_up();
	zassert_false(link_ring_core_touch(&L, &t), "an M7 nobody touched");

	m7_touch(true, 612, 377);
	zassert_true(link_ring_core_touch(&L, &t), "a press");
	zassert_true(t.down);
	zassert_equal(t.x, 612);
	zassert_equal(t.y, 377);
	zassert_false(link_ring_core_touch(&L, &t), "and only once");

	m7_touch(false, 615, 380);
	zassert_true(link_ring_core_touch(&L, &t), "the release");
	zassert_false(t.down);
	zassert_equal(t.x, 615);

	/* A press and a release between two looks: nothing changed. */
	m7_touch(true, 10, 20);
	m7_touch(false, 10, 20);
	zassert_false(link_ring_core_touch(&L, &t), "no edge back to the same state");

	m7_touch(true, 30, 40);
	zassert_true(link_ring_core_touch(&L, &t));
	zassert_true(t.down);
}

ZTEST(link_ring, test_an_m7_without_touch_fields_gives_no_touch)
{
	struct link_ring_touch t;

	m7_comes_up();
	STATUS->version = M7_STATUS_WITH_TOUCH - 1u;
	m7_touch(true, 1, 2);
	zassert_false(link_ring_core_touch(&L, &t), "version 10 has no touch fields");
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The Supervisor's M7 start (supervisor/core/m7_boot_core.c) on the host.
 *
 * What is real: m7_boot_core.c; the frame-ring link's protocol half it works
 * through (link_ring_core.c); the M7 firmware's consumer (app_frame.c,
 * frame_policy.c), reduced to its calls on the ring as in tests/link_ring;
 * and the staged image, which sdk/tools/m7split.py wrote when this suite was
 * built (gen_fixture.py), together with what the ELF it was made from asks a
 * loader to write.
 *
 * What stands in for the hardware, behind struct m7_boot_ops:
 *   - the M7's memory: its ITCM and DTCM as arrays of words with a mark for
 *     every word written, and its DDR from 0x8000_0000 to the end of its
 *     non-cacheable window as bytes, filled with a pattern, so that a write
 *     outside a record shows;
 *   - the release and the stop: flags, and a log of every call in order,
 *     with what the window held at the release;
 *   - the panel: a state the test sets;
 *   - the M7 itself: m7_model_boot() and m7_tick(), the firmware's main()
 *     as far as it touches the window. It starts a set time after the
 *     release, reads the session from its control block as main.c does,
 *     writes its status block and beats every 10 ms (or every millisecond,
 *     as main.c's 100 us rest while a handed-over start waits, where a test
 *     asks). A flip latches at once, or, where a test gives the panel a
 *     period, at the first vblank after the composite, with `shown` written
 *     only then and the M7 busy until then, as panel_show() blocks;
 *   - the pixels: each buffer remembers the frame last drawn into it, and a
 *     flip checks that the buffer still holds the frame the M7 took.
 *
 * The order of the Zephyr half is modelled too (link_ring.c with
 * CONFIG_MCUI_M7_BOOT): the start runs on the link's thread with the link's
 * gate closed, the rich UI's frames meet the gate, and the thread's first
 * pass after the start opens it. `G` is that gate, open from setup() so
 * that every test which calls start() and then hands frames over is the
 * state after that first pass; the tests of the order close it.
 *
 * What this cannot say: whether TF-A releases the core, whether the TCM
 * takes the stores, how long any of it takes. Nothing here ran on a board.
 */

#include <zephyr/ztest.h>
#include <string.h>

#include "app_frame.h"
#include "frame_policy.h"
#include "link_ring_core.h"
#include "m7_boot_core.h"
#include "m7_mem.h"
#include "m7_fixture.h"

/* ------------------------------------------------------------ the window */

static uint32_t window_mem[M7_UNCACHED_SIZE / sizeof(uint32_t)];

#define AT(addr) ((uint8_t *)window_mem + ((addr) - M7_UNCACHED_BASE))
#define STATUS ((volatile struct m7_status *)AT(M7_STATUS_ADDR))
#define CONTROL ((volatile struct m7_control *)AT(M7_CTRL_ADDR))
#define RING ((volatile struct cluster_frame_ring *)AT(M7_RING_ADDR))
#define PAGE ((volatile struct cluster_m7_page *)AT(M7_PAGE_ADDR))
#define TLPAGE ((volatile struct cluster_boot_timeline *)AT(CLUSTER_BOOT_TIMELINE_ADDR))

static struct link_ring L;
static struct link_ring_gate G;
static struct m7_boot MB;
static struct m7_boot_tl TL;
static uint32_t now_ms;
static uint64_t counter; /* the system counter: 8 ticks a microsecond, as on the board */

/* ----------------------------------------------------- the M7's memory */

#define TCM_WORDS (M7_TCM_SIZE / 4u)
#define DDR_SPAN (M7_UNCACHED_BASE + M7_UNCACHED_SIZE - M7_CACHEABLE_BASE)
#define FILL 0xa5u

static uint32_t itcm[TCM_WORDS], dtcm[TCM_WORDS];
static uint8_t itcm_written[TCM_WORDS], dtcm_written[TCM_WORDS];
static uint8_t ddr[DDR_SPAN];

/* What the hardware is told to do, in order. */
enum {
	EV_DDR = 1, EV_TCM_W, EV_TCM_R, EV_RELEASE, EV_STOP, EV_STARTED_Q,
	EV_MARK = 0x40, /* + the stage stamped */
};
static uint8_t calls[64];
static unsigned int ncalls;

static void call(uint8_t what)
{
	/* runs of the same call count once: the order is what is asked about */
	if (ncalls == 0u || calls[ncalls - 1u] != what) {
		zassert_true(ncalls < ARRAY_SIZE(calls), "the call log is full");
		calls[ncalls++] = what;
	}
}

static struct {
	bool already_running; /* an M7 ran before this image */
	int ddr_rc, tcm_rc, release_rc;
	uint32_t tcm_flip_at; /* a TCM address that reads back with a bit wrong (1: none) */
	enum m7_boot_panel panel;
	bool has_panel_op;
	/* observed */
	bool released;
	unsigned int releases, stops;
	uint32_t released_at;
	/* the window as it was when the core was released */
	uint32_t session_at_release, ring_session_at_release, beat_at_release, status_at_release;
	bool ring_attached_at_release;
	uint32_t produced_at_release;
	/* and the timeline page */
	uint32_t tl_magic_at_release, tl_version_at_release, tl_cntfrq_at_release;
	uint64_t tl_entry_at_release, tl_loaded_at_release, tl_m7_at_release;
} HW;

static bool op_started(void *ctx)
{
	ARG_UNUSED(ctx);
	call(EV_STARTED_Q);
	return HW.already_running;
}

static int op_ddr_load(void *ctx, uint32_t dest, const uint8_t *src, uint32_t filesz, uint32_t memsz)
{
	ARG_UNUSED(ctx);
	call(EV_DDR);
	zassert_false(HW.released, "the M7's DDR is written while the M7 runs");
	if (HW.ddr_rc != 0) {
		return HW.ddr_rc;
	}
	zassert_true(dest >= M7_CACHEABLE_BASE && (uint64_t)dest + memsz <= M7_CACHEABLE_BASE + DDR_SPAN,
		     "a DDR load at 0x%08x + 0x%x is outside the M7's carve-out", dest, memsz);
	memcpy(&ddr[dest - M7_CACHEABLE_BASE], src, filesz);
	memset(&ddr[dest - M7_CACHEABLE_BASE + filesz], 0, memsz - filesz);
	return 0;
}

static uint32_t *tcm_word(uint32_t addr, uint8_t **written)
{
	zassert_equal(addr & 3u, 0u, "a TCM access at 0x%08x is not a whole word", addr);
	if (addr - M7_ITCM_BASE < M7_TCM_SIZE) {
		*written = &itcm_written[(addr - M7_ITCM_BASE) / 4u];
		return &itcm[(addr - M7_ITCM_BASE) / 4u];
	}
	zassert_true(addr - M7_DTCM_BASE < M7_TCM_SIZE, "0x%08x is in neither TCM", addr);
	*written = &dtcm_written[(addr - M7_DTCM_BASE) / 4u];
	return &dtcm[(addr - M7_DTCM_BASE) / 4u];
}

static int op_tcm_write(void *ctx, uint32_t addr, uint32_t word)
{
	uint8_t *written;
	uint32_t *w = tcm_word(addr, &written);

	ARG_UNUSED(ctx);
	call(EV_TCM_W);
	zassert_false(HW.released, "a TCM is written while the M7 runs");
	if (HW.tcm_rc != 0) {
		return HW.tcm_rc;
	}
	*w = word;
	*written = 1u;
	return 0;
}

static int op_tcm_read(void *ctx, uint32_t addr, uint32_t *word)
{
	uint8_t *written;
	const uint32_t *w = tcm_word(addr, &written);

	ARG_UNUSED(ctx);
	call(EV_TCM_R);
	/* ECC memory: a word never written does not read */
	zassert_equal(*written, 1u, "TCM word 0x%08x is read back and was never written", addr);
	*word = addr == HW.tcm_flip_at ? *w ^ 0x00010000u : *w;
	return 0;
}

static int op_release(void *ctx)
{
	ARG_UNUSED(ctx);
	call(EV_RELEASE);
	if (HW.release_rc != 0) {
		return HW.release_rc;
	}
	HW.released = true;
	HW.releases++;
	HW.released_at = now_ms;
	HW.session_at_release = CONTROL->a53_session;
	HW.ring_session_at_release = RING->session;
	HW.ring_attached_at_release = cluster_frame_ring_attached(RING);
	HW.beat_at_release = RING->a53_alive;
	HW.status_at_release = STATUS->magic;
	HW.produced_at_release = RING->produced;
	HW.tl_magic_at_release = TLPAGE->magic;
	HW.tl_version_at_release = TLPAGE->version;
	HW.tl_cntfrq_at_release = TLPAGE->cntfrq;
	HW.tl_entry_at_release = TLPAGE->a53[CLUSTER_TL_A53_ENTRY];
	HW.tl_loaded_at_release = TLPAGE->a53[CLUSTER_TL_A53_WINDOW];
	HW.tl_m7_at_release = TLPAGE->m7[CLUSTER_TL_M7_MAIN] | TLPAGE->m7[CLUSTER_TL_M7_BACKLIGHT];
	return 0;
}

static void op_stop(void *ctx)
{
	ARG_UNUSED(ctx);
	call(EV_STOP);
	HW.released = false;
	HW.stops++;
}

static void op_mark(void *ctx, enum cluster_tl_a53 stage)
{
	ARG_UNUSED(ctx);
	call((uint8_t)(EV_MARK + stage));
	counter += 8u;
	m7_boot_tl_mark_at(&TL, stage, counter);
}

static enum m7_boot_panel op_panel(void *ctx)
{
	ARG_UNUSED(ctx);
	return HW.panel;
}

static struct m7_boot_ops ops;

/* ------------------------------------------------------------------ the M7 */

#define M7_OWN_BUFFER M7_FB_SCANOUT0_ADDR
#define M7_TICK_MS 10u

static struct {
	bool up;            /* its main() has run */
	uint32_t boot_ms;   /* how long after its release main() runs */
	uint32_t fb_w;      /* the panel width it publishes (another map: not M7_FB_W) */
	bool silent;        /* it writes its status block and then never beats */
	struct app_frame_state st;
	struct frame_policy pol;
	uint32_t scan_pa;
	uint32_t latches;
	uint32_t first_tick_seq; /* the frame its first look at the ring gave it */
	bool looked;
	enum app_frame_verdict first_verdict;
	enum app_frame_verdict verdict;
	bool lcdif_touched; /* it flipped: it read the LCDIF */
	uint32_t tick_ms;   /* its loop's period (setup: M7_TICK_MS) */
	/* The panel's timing, in microseconds of the test's clock (now_ms * 1000);
	 * vblank_us 0: a flip latches at once. */
	uint32_t vblank_us, vblank_phase_us, compose_us;
	uint32_t busy_until_us;   /* a flip waits for its vblank until then */
	uint32_t pending_shown;   /* written into the ring when it latches */
	uint32_t pending_pixels;  /* the sender's frame in the buffer it flipped to */
	uint32_t first_latch_us;  /* the first latch, 0: none yet */
	uint32_t first_latch_seq;
} M7;

/* the sender's buffers' contents: the seq of the frame last drawn into each */
static uint32_t pixels_of[LINK_RING_BUFS];

/* The sender's seq of the frame the ring numbered `ring_seq` (the link's
 * record of its last publishes); 0: none. */
static uint32_t sender_seq_of_ring(uint32_t ring_seq)
{
	for (unsigned int i = 0; i < L.sent_count; i++) {
		if (L.sent[i].ring_seq == ring_seq) {
			return L.sent[i].sender_seq;
		}
	}
	return 0u;
}

static int buffer_of(uint64_t pa)
{
	for (int i = 0; i < (int)LINK_RING_BUFS; i++) {
		if ((uint64_t)M7_FB_A53_ADDR + (uint64_t)i * M7_FB_STRIDE == pa) {
			return i;
		}
	}
	return -1;
}

/* main() up to its loop (platform/fw_imx8mp/src/main.c): the status block,
 * the page, and the session an A53 that started it left in the control
 * block, read once and cleared. */
static void m7_model_boot(void)
{
	volatile struct m7_status *s = STATUS;

	memset((void *)s, 0, sizeof(*s));
	s->version = M7_STATUS_VERSION;
	s->fb_w = M7.fb_w;
	s->fb_h = M7_FB_H;
	s->ring_addr = M7_RING_ADDR;
	s->page_addr = M7_PAGE_ADDR;
	s->build_id = FX_BUILD_ID;
	s->magic = M7_STATUS_MAGIC;
	cluster_m7_page_init(PAGE);
	TLPAGE->m7[CLUSTER_TL_M7_MAIN] = counter + 1u; /* boot_tl_mark(), its first line */
	app_frame_state_init(&M7.st);
	M7.st.session = CONTROL->a53_session;
	CONTROL->a53_session = 0u;
	frame_policy_init(&M7.pol);
	M7.scan_pa = M7_OWN_BUFFER;
	M7.up = true;
}

static void m7_tick(void)
{
	struct frame_policy_in in = {
		.ui_up = true, .inplace_knob = true, .takeover = true, .render_due = true,
	};
	struct app_frame_pick pick;

	const uint32_t now_us = now_ms * 1000u;

	if (M7.silent) {
		return;
	}
	if (M7.busy_until_us != 0u) {
		if (now_us < M7.busy_until_us) {
			return; /* in panel_show(), waiting for the vblank */
		}
		M7.busy_until_us = 0u;
		zassert_equal(pixels_of[buffer_of(M7.scan_pa)], M7.pending_pixels,
			      "frame %u was drawn over between its composite and its vblank",
			      M7.pending_pixels);
		cluster_frame_ring_set_shown(RING, M7.pending_shown);
	}
	STATUS->heartbeat++;
	app_frame_select(RING, now_ms, &M7.st, &pick);
	M7.verdict = pick.verdict;
	if (!M7.looked) {
		M7.looked = true;
		M7.first_verdict = pick.verdict;
		M7.first_tick_seq = pick.verdict == APP_FRAME_OK ? pick.seq : 0u;
	}
	STATUS->ring_verdict = (uint32_t)pick.verdict;
	in.have_frame = pick.verdict == APP_FRAME_OK;
	in.seq = pick.seq;
	switch (frame_policy_next(&in, &M7.pol)) {
	case FRAME_INPLACE:
		frame_policy_composited(&M7.pol, pick.seq);
		cluster_frame_ring_consumed(RING, pick.seq);
		__fallthrough;
	case FRAME_REFLIP:
		/* a flip: the M7 reads and writes the LCDIF */
		M7.lcdif_touched = true;
		zassert_equal(HW.panel, M7_BOOT_PANEL_RUNNING,
			      "the M7 flips to frame %u and the panel does not run: a bus fault",
			      pick.seq);
		{
			const int b = buffer_of(pick.pa);

			zassert_true(b >= 0, "the M7 flips to 0x%x, not a buffer of the ring",
				     (uint32_t)pick.pa);
			zassert_equal(pixels_of[b], sender_seq_of_ring(pick.seq),
				      "buffer %d holds frame %u, the M7 took frame %u (ring %u): drawn "
				      "into before it reached the panel",
				      b, pixels_of[b], sender_seq_of_ring(pick.seq), pick.seq);
			M7.pending_pixels = pixels_of[b];
		}
		M7.scan_pa = pick.pa;
		M7.latches++;
		frame_policy_flipped(&M7.pol);
		if (M7.vblank_us == 0u) {
			if (M7.first_latch_us == 0u) {
				M7.first_latch_us = now_us;
				M7.first_latch_seq = pick.seq;
			}
			cluster_frame_ring_set_shown(RING, pick.seq);
			break;
		}
		{
			/* the composite, then the first vblank after it */
			const uint32_t ready = now_us + M7.compose_us;
			const uint32_t k = (ready - M7.vblank_phase_us + M7.vblank_us - 1u) / M7.vblank_us;
			const uint32_t latch = M7.vblank_phase_us + k * M7.vblank_us;

			if (M7.first_latch_us == 0u) {
				M7.first_latch_us = latch;
				M7.first_latch_seq = pick.seq;
			}
			M7.busy_until_us = latch;
			M7.pending_shown = pick.seq;
		}
		break;
	default:
		break;
	}
}

/* ---------------------------------------------------------- the rich UI */

static struct {
	uint64_t pa[LINK_RING_BUFS];
	uint32_t seq_of[LINK_RING_BUFS];
	uint32_t seq;
} UI;

static int ui_pick(void)
{
	/* link_ring.c, platform_link_ring_seq_shown() with CONFIG_MCUI_M7_BOOT */
	const uint32_t shown = G.open ? m7_boot_core_seq_shown(&MB) : link_ring_gate_seq_shown(&G);

	for (int i = 0; i < (int)LINK_RING_BUFS; i++) {
		if (UI.seq_of[i] == 0 || UI.seq_of[i] < shown) {
			return i;
		}
	}
	return -1;
}

/* Render into a free buffer and hand the frame over, as rich_ui.c does.
 * -1: no buffer was free; 0: handed over and not published; 1: published;
 * 2: held by the gate (the M7's start is under way). */
static int ui_frame(void)
{
	const int buf = ui_pick();
	struct cluster_frame f = {
		.width = M7_FB_W, .height = M7_FB_H, .stride_bytes = M7_FB_W * 4,
		.format = CLUSTER_FRAME_FMT_XRGB8888, .app_alive = 1,
	};

	if (buf < 0) {
		return -1;
	}
	f.pa = UI.pa[buf];
	f.seq = ++UI.seq;
	UI.seq_of[buf] = f.seq;
	pixels_of[buf] = f.seq; /* drawn */
	/* link_ring.c, platform_link_send_frame() */
	if (link_ring_gate_hold(&G, &f)) {
		return 2;
	}
	return m7_boot_core_send_frame(&MB, &f) ? 1 : 0;
}

/* The link's thread's first pass after m7_boot_start() (link_ring.c): the
 * link's look, the start's (it learns where the panel stands), then the gate
 * opens and the frame it held is handed over like one that comes now.
 * -1: nothing was held; 0: handed over and not published; 1: published. */
static int link_first_pass(void)
{
	struct cluster_frame f;

	(void)link_ring_core_poll(&L, now_ms);
	(void)m7_boot_core_poll(&MB, now_ms);
	if (!link_ring_gate_open(&G, &f)) {
		return -1;
	}
	return m7_boot_core_send_frame(&MB, &f) ? 1 : 0;
}

/* ------------------------------------------------------------- the clock */

/* `ms` milliseconds: the M7 model's start and its ticks, the Supervisor's
 * heartbeat every 100 ms, and the link's thread once a millisecond (the
 * link's look, then the start's, as link_ring.c orders them). The events of
 * the start's polls, ORed. */
static uint32_t run(uint32_t ms)
{
	uint32_t ev = 0u;

	for (uint32_t i = 0; i < ms; i++) {
		now_ms++;
		counter += 8000u;
		if (HW.released && !M7.up && now_ms - HW.released_at >= M7.boot_ms) {
			m7_model_boot();
		}
		if (HW.released && M7.up && (now_ms - HW.released_at) % M7.tick_ms == 0u) {
			m7_tick();
		}
		if (now_ms % 100u == 0u) {
			link_ring_core_heartbeat(&L);
		}
		(void)link_ring_core_poll(&L, now_ms);
		ev |= m7_boot_core_poll(&MB, now_ms);
	}
	return ev;
}

static enum m7_boot_state start_with(const void *blob, size_t avail)
{
	MB.m7_wait_ms = 3000u;
	MB.panel_wait_ms = 1000u;
	MB.tl = &TL;
	MB.cntfrq = 8000000u;
	return m7_boot_core_start(&MB, &L, &ops, NULL, blob, avail, now_ms);
}

static enum m7_boot_state start(void)
{
	return start_with(fx_blob, sizeof(fx_blob));
}

static void setup(void *unused)
{
	ARG_UNUSED(unused);
	memset(window_mem, 0, sizeof(window_mem));
	memset(itcm, 0, sizeof(itcm));
	memset(dtcm, 0, sizeof(dtcm));
	memset(itcm_written, 0, sizeof(itcm_written));
	memset(dtcm_written, 0, sizeof(dtcm_written));
	memset(ddr, FILL, sizeof(ddr));
	memset(&HW, 0, sizeof(HW));
	memset(&M7, 0, sizeof(M7));
	memset(&UI, 0, sizeof(UI));
	memset(&MB, 0, sizeof(MB));
	memset(&TL, 0, sizeof(TL));
	counter = 4000000u; /* half a second after SPL started it */
	ncalls = 0u;
	HW.tcm_flip_at = 1u;
	HW.panel = M7_BOOT_PANEL_RUNNING;
	M7.boot_ms = 120u;
	M7.fb_w = M7_FB_W;
	M7.tick_ms = M7_TICK_MS;
	memset(pixels_of, 0, sizeof(pixels_of));
	ops = (struct m7_boot_ops){
		.started = op_started, .ddr_load = op_ddr_load, .tcm_write = op_tcm_write,
		.tcm_read = op_tcm_read, .release = op_release, .stop = op_stop, .panel = op_panel,
		.mark = op_mark,
	};
	now_ms = 500u;
	link_ring_core_init(&L, window_mem, 0x1234u);
	link_ring_gate_init(&G);
	(void)link_ring_gate_open(&G, NULL);
	zassert_equal(link_ring_core_buffers(M7_FB_W, M7_FB_H, UI.pa, LINK_RING_BUFS),
		      (int)LINK_RING_BUFS);
}

/* Nothing of the M7's memory was written, and the core was never released. */
static void assert_m7_untouched(const char *why)
{
	uint32_t i;

	for (i = 0; i < TCM_WORDS && (itcm_written[i] | dtcm_written[i]) == 0u; i++) {
	}
	zassert_equal(i, TCM_WORDS, "%s: TCM word %u was written", why, i);
	for (i = 0; i < DDR_SPAN && ddr[i] == FILL; i++) {
	}
	zassert_equal(i, DDR_SPAN, "%s: the M7's DDR at +0x%x was written", why, i);
	zassert_equal(HW.releases, 0u, "%s: the M7 was released", why);
}

/* A blob with header words changed and its header CRC put right again. */
static uint8_t scratch[sizeof(fx_blob) + 64] __aligned(8);

static const uint8_t *resealed(uint32_t off, uint32_t value)
{
	struct m7_blob_header h;

	memcpy(scratch, fx_blob, sizeof(fx_blob));
	memcpy(scratch + off, &value, 4);
	memcpy(&h, scratch, sizeof(h));
	h.header_crc32 = 0u;
	h.header_crc32 = m7_boot_crc32(0u, (const uint8_t *)&h, sizeof(h));
	memcpy(scratch, &h, sizeof(h));
	return scratch;
}

#define REC(i, field) (offsetof(struct m7_blob_header, rec) + (i) * sizeof(struct m7_blob_record) + \
		       offsetof(struct m7_blob_record, field))

/* ============================================================== the blob */

ZTEST(m7_boot, test_crc32_is_zlibs)
{
	zassert_equal(m7_boot_crc32(0u, (const uint8_t *)"123456789", 9), 0xcbf43926u);
	zassert_equal(m7_boot_crc32(m7_boot_crc32(0u, (const uint8_t *)"1234", 4),
				    (const uint8_t *)"56789", 5),
		      0xcbf43926u, "in two parts");
	zassert_equal(m7_boot_crc32(0u, NULL, 0), 0u);
}

ZTEST(m7_boot, test_the_splitters_blob_is_accepted)
{
	struct m7_blob_header h;
	uint32_t total = 0, bad = 99;

	zassert_equal(m7_blob_header_check(fx_blob, M7_BLOB_HEADER_BYTES, &total), M7_BOOT_OK);
	zassert_equal(total, sizeof(fx_blob), "the header says how much to map");
	zassert_equal(m7_blob_check(fx_blob, sizeof(fx_blob), &h, &bad), M7_BOOT_OK, "record %u", bad);
	zassert_equal(h.count, ARRAY_SIZE(fx_segs), "one record per loadable segment");
	zassert_equal(h.entry, FX_ENTRY);
	zassert_equal(h.build_id, FX_BUILD_ID);
	/* more memory than the blob (whole pages are mapped) changes nothing */
	memcpy(scratch, fx_blob, sizeof(fx_blob));
	memset(scratch + sizeof(fx_blob), 0xff, sizeof(scratch) - sizeof(fx_blob));
	zassert_equal(m7_blob_check(scratch, sizeof(scratch), &h, &bad), M7_BOOT_OK);
}

/*
 * The round trip: the blob placed gives what the ELF it was made from asks
 * for, byte for byte -- the file's bytes, then zeros up to memsz -- and
 * nothing else of the M7's memory is written.
 */
ZTEST(m7_boot, test_placing_gives_what_the_elf_loads_and_nothing_else)
{
	static uint8_t expect_ddr[DDR_SPAN];
	static uint8_t expect_tcm_written[2][TCM_WORDS];

	memset(expect_ddr, FILL, sizeof(expect_ddr));
	zassert_equal(start(), M7_BOOT_STARTING, "%s", m7_boot_reason_str(MB.reason));

	for (unsigned int i = 0; i < ARRAY_SIZE(fx_segs); i++) {
		const struct fx_seg *s = &fx_segs[i];
		const bool is_itcm = s->paddr - M7_ITCM_BASE < M7_TCM_SIZE;
		const bool is_dtcm = s->paddr - M7_DTCM_BASE < M7_TCM_SIZE;

		if (!is_itcm && !is_dtcm) {
			memcpy(&expect_ddr[s->paddr - M7_CACHEABLE_BASE], s->bytes, s->filesz);
			memset(&expect_ddr[s->paddr - M7_CACHEABLE_BASE + s->filesz], 0,
			       s->memsz - s->filesz);
			continue;
		}
		for (uint32_t k = 0; k < ROUND_UP(s->memsz, 4u); k++) {
			const uint32_t off = (s->paddr & (M7_TCM_SIZE - 1u)) + k;
			const uint32_t word = (is_itcm ? itcm : dtcm)[off / 4u];
			const uint8_t got = (uint8_t)(word >> (8u * (off & 3u)));
			const uint8_t want = k < s->filesz ? s->bytes[k] : 0u;

			zassert_equal(got, want, "segment %u at 0x%08x: byte +0x%x is 0x%02x, the ELF has 0x%02x",
				      i, s->paddr, k, got, want);
			expect_tcm_written[is_itcm ? 0 : 1][off / 4u] = 1u;
		}
	}
	zassert_mem_equal(ddr, expect_ddr, sizeof(ddr),
			  "the M7's DDR is not what the ELF's segments give (or more was written)");
	zassert_mem_equal(itcm_written, expect_tcm_written[0], sizeof(itcm_written),
			  "ITCM words outside the segments were written, or some inside were not");
	zassert_mem_equal(dtcm_written, expect_tcm_written[1], sizeof(dtcm_written));
	zassert_equal(MB.blob_bytes, sizeof(fx_blob));
	zassert_equal(MB.blob_build_id, FX_BUILD_ID);
	zassert_equal(MB.blob_records, ARRAY_SIZE(fx_segs));
}

ZTEST(m7_boot, test_a_missing_or_damaged_blob_is_refused_before_anything_is_written)
{
	static uint8_t zeros[4096] __aligned(8);
	static uint8_t cut[sizeof(fx_blob)] __aligned(8);
	static uint8_t flipped[sizeof(fx_blob)] __aligned(8);
	struct {
		const char *what;
		const void *blob;
		size_t avail;
		enum m7_boot_reason why;
	} cases[32];
	unsigned int n = 0;

	memcpy(cut, fx_blob, sizeof(fx_blob));
	memcpy(flipped, fx_blob, sizeof(fx_blob));
	flipped[sizeof(fx_blob) - 9] ^= 0x80u;

#define CASE(w, b, a, r) cases[n++] = (__typeof__(cases[0])){ (w), (b), (a), (r) }
	CASE("nothing could be mapped", NULL, 0, M7_BOOT_NO_BLOB);
	CASE("RAM the loader never wrote", zeros, sizeof(zeros), M7_BOOT_NO_BLOB);
	CASE("less than a header", fx_blob, M7_BLOB_HEADER_BYTES - 1u, M7_BOOT_NO_BLOB);
	CASE("cut short", cut, sizeof(fx_blob) - 4u, M7_BOOT_BAD_HEADER);
	CASE("a bit of the data", flipped, sizeof(flipped), M7_BOOT_BAD_DATA);
#undef CASE
	for (unsigned int i = 0; i < n; i++) {
		setup(NULL);
		STATUS->magic = M7_STATUS_MAGIC; /* a dead M7's remains */
		zassert_equal(start_with(cases[i].blob, cases[i].avail), M7_BOOT_HELD, "%s", cases[i].what);
		zassert_equal(MB.reason, cases[i].why, "%s: %s", cases[i].what,
			      m7_boot_reason_str(MB.reason));
		assert_m7_untouched(cases[i].what);
		zassert_equal(L.state, LINK_RING_NO_M7, "%s: the link must say there is no M7", cases[i].what);
		zassert_equal(STATUS->magic, 0u, "%s: a dead M7's status block still reads as one",
			      cases[i].what);
		zassert_equal(CONTROL->a53_session, 0u);
	}

	/* header words changed, the header's CRC right again */
	static const struct {
		const char *what;
		uint32_t off, value;
		enum m7_boot_reason why;
	} edits[] = {
		{ "another version", offsetof(struct m7_blob_header, version), 2u, M7_BOOT_BAD_HEADER },
		{ "another header size", offsetof(struct m7_blob_header, header_bytes), 128u, M7_BOOT_BAD_HEADER },
		{ "a total that is not whole words", offsetof(struct m7_blob_header, total_bytes),
		  sizeof(fx_blob) - 2u, M7_BOOT_BAD_HEADER },
		{ "a total past what is there", offsetof(struct m7_blob_header, total_bytes),
		  sizeof(fx_blob) + 4096u, M7_BOOT_BAD_HEADER },
		{ "no records", offsetof(struct m7_blob_header, count), 0u, M7_BOOT_BAD_HEADER },
		{ "too many records", offsetof(struct m7_blob_header, count), 14u, M7_BOOT_BAD_HEADER },
		{ "a reserved word", offsetof(struct m7_blob_header, reserved), 1u, M7_BOOT_BAD_HEADER },
		{ "the header's tail", offsetof(struct m7_blob_header, reserved2) + 4u, 1u, M7_BOOT_BAD_HEADER },
		{ "an unused record", REC(12, dest), 0x80001000u, M7_BOOT_BAD_HEADER },
		{ "a record into the status block", REC(1, dest), M7_STATUS_ADDR, M7_BOOT_BAD_RECORD },
		{ "a record into the control block", REC(3, dest), M7_CTRL_ADDR, M7_BOOT_BAD_RECORD },
		{ "a record into the frame ring", REC(3, dest), M7_RING_ADDR, M7_BOOT_BAD_RECORD },
		{ "a record into the timeline page", REC(3, dest), 0x81007000u, M7_BOOT_BAD_RECORD },
		{ "a record into a frame buffer", REC(3, dest), M7_FB_A53_ADDR, M7_BOOT_BAD_RECORD },
		{ "a record into the A53's RAM", REC(3, dest), 0x48000000u, M7_BOOT_BAD_RECORD },
		{ "a record out of the ITCM's end", REC(3, dest), M7_TCM_SIZE - 4u, M7_BOOT_BAD_RECORD },
		{ "a record that wraps", REC(3, dest), 0xfffffffcu, M7_BOOT_BAD_RECORD },
		{ "a TCM record off a word", REC(6, dest), M7_DTCM_BASE + 0x102u, M7_BOOT_BAD_RECORD },
		{ "a record over another", REC(2, dest), M7_CACHEABLE_BASE + 0x10u, M7_BOOT_BAD_RECORD },
		{ "a .bss over another record", REC(4, dest), M7_CACHEABLE_BASE + 0x1000u, M7_BOOT_BAD_RECORD },
		{ "bytes outside the blob", REC(1, offset), sizeof(fx_blob), M7_BOOT_BAD_RECORD },
		{ "bytes in the header", REC(1, offset), 64u, M7_BOOT_BAD_RECORD },
		{ "bytes at an odd offset", REC(3, offset), M7_BLOB_HEADER_BYTES + 2u, M7_BOOT_BAD_RECORD },
		{ "filesz over memsz", REC(3, memsz), 0x10u, M7_BOOT_BAD_RECORD },
		{ "nothing to load", REC(4, memsz), 0u, M7_BOOT_BAD_RECORD },
		{ "no vector table", REC(0, dest), 0x100u, M7_BOOT_BAD_RECORD },
		{ "a vector table of one word", REC(0, filesz), 4u, M7_BOOT_BAD_RECORD },
	};

	for (unsigned int i = 0; i < ARRAY_SIZE(edits); i++) {
		setup(NULL);
		zassert_equal(start_with(resealed(edits[i].off, edits[i].value), sizeof(scratch)),
			      M7_BOOT_HELD, "%s", edits[i].what);
		zassert_equal(MB.reason, edits[i].why, "%s: %s", edits[i].what,
			      m7_boot_reason_str(MB.reason));
		assert_m7_untouched(edits[i].what);
		zassert_equal(L.state, LINK_RING_NO_M7);
	}
	/* and the same edit made without resealing is caught by the header's CRC */
	setup(NULL);
	memcpy(scratch, fx_blob, sizeof(fx_blob));
	scratch[offsetof(struct m7_blob_header, entry)] ^= 1u;
	zassert_equal(start_with(scratch, sizeof(scratch)), M7_BOOT_HELD);
	zassert_equal(MB.reason, M7_BOOT_BAD_HEADER);
	assert_m7_untouched("a header bit");
}

ZTEST(m7_boot, test_a_tcm_word_that_reads_back_wrong_holds_the_m7)
{
	HW.tcm_flip_at = M7_ITCM_BASE + 0x40u;
	zassert_equal(start(), M7_BOOT_HELD);
	zassert_equal(MB.reason, M7_BOOT_TCM_MISMATCH);
	zassert_equal(MB.fail_at, M7_ITCM_BASE + 0x40u, "the address is reported");
	zassert_equal(MB.fail_want ^ MB.fail_got, 0x00010000u, "with what was written and what was read");
	zassert_equal(HW.releases, 0u, "an M7 whose vector table did not take is not released");
	zassert_equal(CONTROL->a53_session, 0u);
	zassert_equal(L.state, LINK_RING_NO_M7);

	/* the DTCM too */
	setup(NULL);
	HW.tcm_flip_at = M7_DTCM_BASE + 0x100u + 0x7cu; /* in the segment's cleared tail */
	zassert_equal(start(), M7_BOOT_HELD);
	zassert_equal(MB.reason, M7_BOOT_TCM_MISMATCH);
	zassert_equal(HW.releases, 0u);

	/* The Supervisor goes on: frames are dropped, nothing stalls. */
	(void)run(5000);
	zassert_equal(MB.state, M7_BOOT_HELD);
	zassert_equal(HW.stops, 0u, "an M7 that was never released is not stopped");
	for (unsigned int i = 0; i < 20u; i++) {
		zassert_equal(ui_frame(), 0, "frame %u: dropped, with a buffer to draw it in", i);
	}
	zassert_equal(L.stats.published, 0u);
}

ZTEST(m7_boot, test_memory_that_cannot_be_written_holds_the_m7)
{
	HW.ddr_rc = -ENOMEM;
	zassert_equal(start(), M7_BOOT_HELD);
	zassert_equal(MB.reason, M7_BOOT_DDR_FAILED);
	zassert_equal(HW.releases, 0u);

	setup(NULL);
	HW.tcm_rc = -ENOMEM;
	zassert_equal(start(), M7_BOOT_HELD);
	zassert_equal(MB.reason, M7_BOOT_TCM_FAILED);
	zassert_equal(HW.releases, 0u);

	setup(NULL);
	HW.release_rc = -EIO;
	zassert_equal(start(), M7_BOOT_HELD);
	zassert_equal(MB.reason, M7_BOOT_RELEASE_FAILED);
	zassert_equal(CONTROL->a53_session, 0u, "a session is not left for an M7 nobody started");
	zassert_equal(L.state, LINK_RING_NO_M7);
}

ZTEST(m7_boot, test_an_m7_that_already_runs_is_left_alone)
{
	HW.already_running = true;
	STATUS->magic = M7_STATUS_MAGIC;
	STATUS->heartbeat = 4242u;
	cluster_m7_page_init(PAGE);
	zassert_equal(start(), M7_BOOT_FOREIGN);
	zassert_equal(MB.reason, M7_BOOT_RUNNING_ALREADY);
	assert_m7_untouched("a running M7");
	zassert_equal(STATUS->magic, M7_STATUS_MAGIC, "a running M7's status block is not cleared");
	zassert_true(cluster_m7_page_ok(PAGE), "nor its page");
	zassert_equal(CONTROL->a53_session, 0u);
	zassert_equal(ncalls, 1u, "only the question was asked");
	(void)run(5000);
	zassert_equal(HW.stops, 0u, "it is not stopped either");
}

/* ============================================================== the order */

/*
 * What the hardware is asked for, in order, and what the window holds at the
 * moment the core is released: every byte placed and read back, the ring set
 * up with this boot's session, that session in the M7's control block, one
 * beat, and no status block from an earlier life.
 */
ZTEST(m7_boot, test_the_release_comes_last_with_the_ring_and_the_session_ready)
{
	static const uint8_t want[] = { EV_STARTED_Q, EV_TCM_W, EV_TCM_R, EV_DDR, EV_TCM_W, EV_TCM_R,
					EV_MARK + CLUSTER_TL_A53_WINDOW, EV_RELEASE,
					EV_MARK + CLUSTER_TL_A53_M7_RELEASED };

	STATUS->magic = M7_STATUS_MAGIC; /* the last boot's */
	STATUS->heartbeat = 99u;
	cluster_m7_page_init(PAGE);
	zassert_equal(start(), M7_BOOT_STARTING);

	zassert_equal(ncalls, ARRAY_SIZE(want), "%u calls", ncalls);
	zassert_mem_equal(calls, want, sizeof(want), "the order of the hardware calls");
	zassert_equal(HW.releases, 1u);
	zassert_true(HW.ring_attached_at_release, "the ring is set up before the M7 runs");
	zassert_not_equal(HW.session_at_release, 0u, "the M7 is given a session");
	zassert_equal(HW.session_at_release, HW.ring_session_at_release, "the ring's");
	zassert_equal(HW.session_at_release, L.session);
	zassert_not_equal(HW.beat_at_release, 0u, "the ring has beaten once: alive at the M7's first look");
	zassert_equal(HW.status_at_release, 0u, "the last boot's status block is gone before the release");
	zassert_false(cluster_m7_page_ok(PAGE), "and its page");
	zassert_equal(HW.produced_at_release, 0u, "no frame is needed for the release");
	zassert_equal(L.state, LINK_RING_STARTING);
	zassert_equal(MB.released_ms, now_ms);
}

/* ============================================================ the timeline */

/*
 * The page both cores stamp. The A53 sets it up before the release: cleared
 * (the last boot's stamps, the M7's among them), its header, the stamps this
 * image took before the window was mapped and the loader's, the magic. After
 * that the A53 writes its own stages only, each once.
 */
ZTEST(m7_boot, test_the_timeline_page_is_this_boots_when_the_m7_is_released)
{
	static const uint64_t loader[M7_BOOT_TL_LOADER_STAMPS] = { 11, 12, 13, 14, 15, 16, 17, 0 };

	/* the last boot's page */
	TLPAGE->magic = CLUSTER_BOOT_TIMELINE_MAGIC;
	TLPAGE->a53[CLUSTER_TL_A53_FIRST_SHOWN] = 0xdead;
	TLPAGE->m7[CLUSTER_TL_M7_MAIN] = 0xdead;
	TLPAGE->m7[CLUSTER_TL_M7_BACKLIGHT] = 0xdead;

	/* stamps taken before there is a window */
	m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_ENTRY, 1000u);
	m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_PANEL_START, 0u); /* a counter at 0 is still a stamp */
	m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_ENTRY, 2000u);    /* once */
	m7_boot_tl_mark_at(&TL, (enum cluster_tl_a53)CLUSTER_BOOT_TIMELINE_SLOTS, 5u); /* no such stage */
	m7_boot_tl_loader(&TL, loader);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_ENTRY], 0u, "nothing reaches the page before the attach");

	zassert_equal(start(), M7_BOOT_STARTING);
	zassert_equal(HW.tl_magic_at_release, CLUSTER_BOOT_TIMELINE_MAGIC, "the page is whole at the release");
	zassert_equal(HW.tl_version_at_release, CLUSTER_BOOT_TIMELINE_VERSION);
	zassert_equal(HW.tl_cntfrq_at_release, 8000000u);
	zassert_equal(HW.tl_entry_at_release, 1000u, "with the stamps taken before the window was mapped");
	zassert_not_equal(HW.tl_loaded_at_release, 0u, "and \"M7 loaded\"");
	zassert_equal(HW.tl_m7_at_release, 0u, "the last boot's M7 stamps are gone before this M7 runs");

	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_ENTRY], 1000u, "the first stamp of a stage stays");
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_PANEL_START], 1u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_FIRST_SHOWN], 0u, "the last boot's are gone");
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_ENTRY], 11u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_MAIN], 12u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_READ], 13u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_UNPACKED], 14u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_JUMP], 15u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_STORED_OK], 16u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_DECODED], 17u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_LOADER_ZEROED], 0u, "a stage the loader did not reach");
	zassert_true(TLPAGE->a53[CLUSTER_TL_A53_M7_RELEASED] > TLPAGE->a53[CLUSTER_TL_A53_WINDOW],
		     "released after loaded");

	/* a stage reached after the attach goes straight to the page */
	m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_FRAME1, 777u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_APP_FRAME1], 777u, "the stamp the M7 acts on");
	m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_APP_FRAME1, 999u);
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_APP_FRAME1], 777u);

	/* the M7 comes up: its stamp is its own, ours for it follows */
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_M7_UP], 0u);
	(void)run(200);
	zassert_not_equal(TLPAGE->m7[CLUSTER_TL_M7_MAIN], 0u);
	zassert_true(TLPAGE->a53[CLUSTER_TL_A53_M7_UP] > TLPAGE->m7[CLUSTER_TL_M7_MAIN],
		     "the status block is seen after the M7's main() wrote it");
	zassert_equal(TLPAGE->magic, CLUSTER_BOOT_TIMELINE_MAGIC);
}

ZTEST(m7_boot, test_the_timeline_page_of_a_running_m7_is_not_cleared)
{
	HW.already_running = true;
	TLPAGE->magic = CLUSTER_BOOT_TIMELINE_MAGIC;
	TLPAGE->m7[CLUSTER_TL_M7_BACKLIGHT] = 4242u;
	m7_boot_tl_mark_at(&TL, CLUSTER_TL_A53_ENTRY, 1000u);
	zassert_equal(start(), M7_BOOT_FOREIGN);
	zassert_equal(TLPAGE->m7[CLUSTER_TL_M7_BACKLIGHT], 4242u, "its stamps are its own");
	zassert_equal(TLPAGE->a53[CLUSTER_TL_A53_ENTRY], 0u, "and this image writes none into its page");
	zassert_is_null(TL.page);

	/* without a timeline at all the start is the same */
	setup(NULL);
	ops.mark = NULL;
	MB.m7_wait_ms = 3000u;
	MB.panel_wait_ms = 1000u;
	zassert_equal(m7_boot_core_start(&MB, &L, &ops, NULL, fx_blob, sizeof(fx_blob), now_ms),
		      M7_BOOT_STARTING);
	zassert_equal(TLPAGE->magic, 0u);
	(void)run(300);
	zassert_equal(MB.state, M7_BOOT_UP);
}

/* ====================================================== the M7 comes up */

ZTEST(m7_boot, test_the_m7_comes_up_and_shows_the_first_frame)
{
	uint32_t ev;

	zassert_equal(start(), M7_BOOT_STARTING);
	ev = run(110);
	zassert_equal(ev & (M7_BOOT_EV_STATUS | M7_BOOT_EV_STATE), 0u, "nothing before the M7's main()");
	zassert_equal(MB.state, M7_BOOT_STARTING);

	ev = run(15); /* main() at +120 ms: the status block */
	zassert_true((ev & M7_BOOT_EV_STATUS) != 0u, "the status block is reported");
	zassert_true(MB.status_seen);
	zassert_within(MB.status_ms, 120u, 2u);
	zassert_equal(CONTROL->a53_session, 0u, "the M7 took the session");
	zassert_equal(M7.st.session, L.session);

	ev |= run(40); /* it beats: its first tick moves the heartbeat this side watched */
	zassert_true((ev & M7_BOOT_EV_STATE) != 0u);
	zassert_equal(MB.state, M7_BOOT_UP, "%s", m7_boot_state_str(MB.state));
	zassert_equal(L.state, LINK_RING_UP);
	zassert_true(MB.up_ms >= 120u && MB.up_ms <= 160u, "up %u ms after the release", MB.up_ms);
	zassert_equal(HW.stops, 0u);
	zassert_equal(M7.first_verdict, APP_FRAME_NO_FRAME,
		      "the M7's first look: an attached, live ring with no frame yet (verdict %d)",
		      M7.first_verdict);

	/* the rich UI's first frame, later */
	(void)run(200);
	zassert_false(MB.first_shown);
	zassert_equal(ui_frame(), 1, "published");
	ev = run(30);
	zassert_true((ev & M7_BOOT_EV_FIRST_SHOWN) != 0u, "the first frame on the panel is reported");
	zassert_true(MB.first_shown);
	zassert_equal(M7.latches, 1u);
	zassert_equal(M7.scan_pa, (uint32_t)UI.pa[0]);
	ev = run(1000);
	zassert_equal(ev & M7_BOOT_EV_FIRST_SHOWN, 0u, "once");
	zassert_equal(MB.state, M7_BOOT_UP);
}

/*
 * The frame is finished before the M7 is: it is in the ring when the M7
 * first looks, the M7 believes the ring at that look (the session it was
 * handed) and its first tick takes the frame. The sender meanwhile gets no
 * buffer back.
 */
ZTEST(m7_boot, test_a_frame_finished_before_the_m7_is_up_is_its_first_picture)
{
	M7.boot_ms = 400u;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(50);
	zassert_equal(L.state, LINK_RING_STARTING);
	zassert_equal(ui_frame(), 1, "a frame handed over while the M7 starts is published");
	zassert_equal(RING->produced, 1u);
	zassert_equal(link_ring_core_seq_shown(&L), 1u, "and its buffer is held");
	/* three more, then nothing to draw into until the M7 shows one */
	zassert_equal(ui_frame(), 1);
	zassert_equal(ui_frame(), 1);
	zassert_equal(ui_frame(), 1);
	zassert_equal(ui_frame(), -1, "four buffers, none back before the M7 shows a frame");
	(void)run(300);
	zassert_equal(ui_frame(), -1);
	zassert_false(M7.lcdif_touched);

	(void)run(70); /* main() at +400, first tick at +410 */
	zassert_true(M7.looked);
	zassert_equal(M7.first_verdict, APP_FRAME_OK,
		      "the M7's first look must find a live ring and a frame (verdict %d)", M7.first_verdict);
	zassert_equal(M7.first_tick_seq, 4u, "the newest frame published");
	(void)run(30);
	zassert_equal(MB.state, M7_BOOT_UP);
	zassert_true(MB.first_shown);
	zassert_equal(link_ring_core_seq_shown(&L), 4u);
	zassert_equal(ui_frame(), 1, "the buffers are back");
}

/*
 * Before the panel runs nothing is published (the M7 would flip to it and
 * read an LCDIF without power). The newest frame is kept, the one it replaces
 * gives its buffer back, the kept one's buffer is never drawn into, and the
 * pass that sees the panel running publishes it: the first picture is the
 * newest frame finished before the panel, not the next one after it.
 */
ZTEST(m7_boot, test_no_frame_is_published_before_the_panel_runs)
{
	uint32_t ev;

	HW.panel = M7_BOOT_PANEL_PENDING;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(300); /* the M7 is up and waits for a frame */
	zassert_equal(MB.state, M7_BOOT_UP);
	for (unsigned int i = 0; i < 10u; i++) {
		const int buf = ui_pick();

		zassert_true(buf >= 0, "frame %u: a buffer to draw into", i + 1u);
		zassert_true(i == 0u || UI.seq_of[buf] != i,
			     "frame %u is drawn into the buffer of frame %u, which is kept", i + 1u, i);
		zassert_equal(ui_frame(), 0, "frame %u: kept, not published", i + 1u);
		zassert_true(MB.panel_held);
		zassert_equal(m7_boot_core_seq_shown(&MB), i + 1u, "its buffer is counted as the panel's");
		(void)run(16);
	}
	zassert_equal(MB.panel_drops, 9u, "the nine it replaced are counted");
	zassert_equal(RING->produced, 0u, "nothing reached the ring");
	zassert_false(M7.lcdif_touched, "so the M7 flipped nothing");

	HW.panel = M7_BOOT_PANEL_RUNNING;
	ev = run(1);
	zassert_true((ev & M7_BOOT_EV_PANEL) != 0u);
	zassert_equal(RING->produced, 1u, "the kept frame is published in the pass that saw the panel");
	zassert_false(MB.panel_held);
	zassert_true(MB.panel_kept);
	zassert_equal(L.stats.published, 1u);
	(void)run(30);
	zassert_true(M7.lcdif_touched);
	zassert_equal(sender_seq_of_ring(M7.first_latch_seq), 10u,
		      "the first picture is the newest frame before the panel");
	zassert_true(MB.first_shown);
	zassert_equal(ui_frame(), 1, "and the frames after it are published as they come");
	zassert_equal(HW.stops, 0u);
}

/*
 * The board's order of 2026-11-15 (eMMC boot, microseconds of the system
 * counter): the M7 released at 474.2 ms and up at once, the rich UI's frame 1
 * finished at 523.5 ms, the panel up at 532.5 ms, its vblanks every 16.51 ms
 * (60.57 Hz) on a phase that put one at 527.28 ms (the M7 latched at 560.30,
 * two periods later), the M7's composite of a frame 1.25 ms. Then frame 1 was
 * dropped and frame 2, handed over at 554.4 ms, was the first picture at
 * 560.3. Now frame 1 is kept and published in the link's pass that sees the
 * panel, and is on the panel at the first vblank after its composite: within
 * one panel period of the panel coming up. The link's thread looks once a
 * millisecond here (500 us on the board), the M7 once a millisecond (100 us).
 */
ZTEST(m7_boot, test_a_frame_finished_before_the_panel_is_on_it_within_one_period)
{
	const uint32_t panel_on_us = 532528u, period_us = 16510u;
	uint32_t ev;

	HW.panel = M7_BOOT_PANEL_PENDING;
	M7.boot_ms = 1u;
	M7.tick_ms = 1u;
	M7.vblank_us = period_us;
	M7.vblank_phase_us = 527277u - 31u * period_us; /* a vblank at 527.277 ms */
	M7.compose_us = 1250u;
	now_ms = 474u;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(523u - 474u);
	zassert_equal(MB.state, M7_BOOT_UP, "%s", m7_boot_state_str(MB.state));

	zassert_equal(ui_frame(), 0, "frame 1 at 523 ms: kept for the panel");
	zassert_equal(RING->produced, 0u);
	zassert_equal(m7_boot_core_seq_shown(&MB), 1u, "its buffer is not the rich UI's");
	zassert_not_equal(ui_pick(), 0, "frame 2 goes into another buffer");
	(void)run(532u - 523u);
	zassert_equal(RING->produced, 0u, "nothing published before the panel runs");
	zassert_false(M7.lcdif_touched);

	HW.panel = M7_BOOT_PANEL_RUNNING; /* up at 532.528 */
	ev = run(1);
	zassert_true((ev & M7_BOOT_EV_PANEL) != 0u);
	zassert_equal(RING->produced, 1u, "frame 1 published at %u ms", now_ms);
	ev = run(554u - now_ms); /* to 554 ms, where frame 2 came on the board */
	zassert_true((ev & M7_BOOT_EV_FIRST_SHOWN) != 0u);
	zassert_equal(sender_seq_of_ring(M7.first_latch_seq), 1u, "the first picture is frame 1");
	zassert_equal(M7.scan_pa, (uint32_t)UI.pa[0]);
	zassert_true(M7.first_latch_us > panel_on_us, "never before the panel");
	zassert_true(M7.first_latch_us - panel_on_us <= period_us,
		     "lit %u us after the panel came up, more than a period", M7.first_latch_us - panel_on_us);
	zassert_equal(M7.first_latch_us, 527277u + period_us, "the vblank at 543.787 ms");
	zassert_true(MB.panel_kept);
	zassert_equal(MB.panel_drops, 0u);

	/* frame 2 (554 ms on the board) is published and follows at the next vblank */
	zassert_equal(ui_frame(), 1);
	(void)run(30);
	zassert_equal(M7.latches, 2u);
	zassert_equal(link_ring_core_seq_shown(&L), 2u);
}

/* Kept for the panel, given up on with the M7: the frame is dropped and
 * counted, its buffer is the rich UI's again. */
ZTEST(m7_boot, test_a_frame_kept_for_a_panel_that_fails_is_dropped_and_counted)
{
	HW.panel = M7_BOOT_PANEL_PENDING;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(300);
	zassert_equal(ui_frame(), 0);
	zassert_true(MB.panel_held);
	HW.panel = M7_BOOT_PANEL_FAILED;
	(void)run(2);
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_false(MB.panel_held);
	zassert_false(MB.panel_kept);
	zassert_equal(MB.panel_drops, 1u);
	zassert_equal(m7_boot_core_seq_shown(&MB), UINT32_MAX, "every buffer is the sender's");
	zassert_equal(RING->produced, 0u);
	zassert_false(M7.lcdif_touched);
	/* and nothing is kept after the stop */
	zassert_equal(ui_frame(), 0);
	zassert_false(MB.panel_held);
	zassert_equal(MB.panel_drops, 2u);
}

/* ===================================== the rich UI runs beside the start */

/*
 * The order since the start moved to the link's thread: the rich UI's thread
 * exists while the M7 is being loaded. It asks for its buffers and finishes
 * a frame before the start is over. The frame is held, the start does not
 * see it (the ring is as the start expects it at the release: no frame),
 * and the first pass after the start publishes it: the M7's first look
 * finds it.
 */
ZTEST(m7_boot, test_a_frame_finished_during_the_start_is_held_and_is_the_first_picture)
{
	uint64_t pa[LINK_RING_BUFS];

	link_ring_gate_init(&G); /* platform_link_init(): the gate is closed */
	zassert_equal(link_ring_core_buffers(M7_FB_W, M7_FB_H, pa, LINK_RING_BUFS), (int)LINK_RING_BUFS,
		      "the buffers before the start is over");
	zassert_mem_equal(pa, UI.pa, sizeof(pa));
	zassert_equal(ui_frame(), 2, "held");
	zassert_equal(RING->produced, 0u, "nothing in the ring while the start runs");
	zassert_equal(L.stats.published + L.stats.dropped + MB.panel_drops, 0u);

	zassert_equal(start(), M7_BOOT_STARTING);
	zassert_equal(HW.produced_at_release, 0u, "the start released the M7 over an empty ring");
	zassert_equal(RING->produced, 0u);
	zassert_true(G.held, "the start does not open the gate: the thread's first pass does");
	zassert_equal(ui_frame(), 2, "a second frame before that pass takes the first one's place");
	zassert_equal(G.replaced, 1u);

	zassert_equal(link_first_pass(), 1, "published: STARTING, the panel runs");
	zassert_equal(RING->produced, 1u);
	zassert_equal(link_ring_core_seq_shown(&L), 2u, "the newest frame, and its buffer is held");
	zassert_equal(link_first_pass(), -1, "once");
	zassert_equal(ui_frame(), 1, "the gate is open: frames go to the ring");

	(void)run(160); /* main() at +120 ms, its first tick at +130 */
	zassert_true(M7.looked);
	zassert_equal(M7.first_verdict, APP_FRAME_OK, "the M7's first look finds a frame (verdict %d)",
		      M7.first_verdict);
	zassert_equal(M7.first_tick_seq, 2u, "the newest in the ring");
	zassert_equal(MB.state, M7_BOOT_UP);
	zassert_true(MB.first_shown);
	zassert_equal(MB.panel_drops, 0u);
	zassert_equal(L.stats.dropped, 0u);
}

/* The same with the panel still coming up at the first pass: the held frame
 * meets the rule every frame meets then (not published before the panel
 * runs: the M7 would flip to it), is kept there, and is the first picture
 * once the panel is up; a frame after it takes its place. */
ZTEST(m7_boot, test_a_frame_held_for_the_start_still_waits_for_the_panel)
{
	HW.panel = M7_BOOT_PANEL_PENDING;
	link_ring_gate_init(&G);
	zassert_equal(ui_frame(), 2);
	zassert_equal(start(), M7_BOOT_STARTING);
	zassert_equal(link_first_pass(), 0, "handed over, kept for the panel");
	zassert_true(MB.panel_held);
	zassert_equal(MB.panel_drops, 0u);
	zassert_equal(RING->produced, 0u);
	zassert_equal(ui_frame(), 0, "the next frame is kept in its place");
	zassert_equal(MB.panel_drops, 1u, "the one replaced is counted");
	zassert_equal(m7_boot_core_seq_shown(&MB), 2u);

	HW.panel = M7_BOOT_PANEL_RUNNING;
	(void)run(2);
	zassert_equal(RING->produced, 1u, "published when the panel came up");
	(void)run(200);
	zassert_true(MB.first_shown);
	zassert_equal(sender_seq_of_ring(M7.first_latch_seq), 2u);
	zassert_equal(HW.stops, 0u);
}

/* The start refuses (nothing staged): the M7 stays in reset, the held frame
 * is dropped by the link like any frame without an M7, and the rich UI has
 * every buffer. */
ZTEST(m7_boot, test_a_frame_held_for_a_start_that_refuses_is_dropped_and_counted)
{
	link_ring_gate_init(&G);
	zassert_equal(ui_frame(), 2);
	zassert_equal(start_with(NULL, 0), M7_BOOT_HELD);
	zassert_equal(link_first_pass(), 0);
	zassert_equal(L.stats.dropped, 1u);
	zassert_equal(RING->produced, 0u);
	assert_m7_untouched("a refused start with a frame held");
	for (unsigned int i = 0; i < 8u; i++) {
		zassert_equal(ui_frame(), 0, "frame %u: dropped, never out of buffers", i);
	}
}

/* ================================================= the M7 does not come up */

ZTEST(m7_boot, test_an_m7_that_never_comes_up_is_stopped_and_the_supervisor_goes_on)
{
	uint32_t ev;

	M7.boot_ms = UINT32_MAX; /* released, and silent for ever */
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(1);
	zassert_equal(ui_frame(), 1);
	ev = run(2989);
	zassert_equal(ev & M7_BOOT_EV_STATE, 0u, "not given up on before its time");
	zassert_equal(MB.state, M7_BOOT_STARTING);
	zassert_equal(HW.stops, 0u);

	ev = run(20);
	zassert_true((ev & M7_BOOT_EV_STATE) != 0u, "said once");
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_equal(MB.reason, M7_BOOT_ABSENT);
	zassert_equal(HW.stops, 1u, "put back in reset");
	zassert_false(MB.status_seen);
	zassert_equal(L.state, LINK_RING_NO_M7, "the link says there is no M7");
	zassert_equal(link_ring_core_seq_shown(&L), UINT32_MAX, "every buffer is the sender's again");

	ev = 0u;
	for (unsigned int i = 0; i < 200u; i++) {
		zassert_equal(ui_frame(), 0, "frame %u: dropped, never without a buffer", i);
		ev |= run(16);
	}
	zassert_equal(ev, 0u, "nothing more is reported");
	zassert_equal(HW.stops, 1u, "stopped once");
	zassert_equal(HW.releases, 1u, "and not started again");
	zassert_true(RING->a53_alive > 30u, "the heartbeat goes on");
}

ZTEST(m7_boot, test_an_m7_that_writes_its_status_block_and_stops_there_is_stopped)
{
	M7.silent = true; /* main() ran; its loop never did */
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(2995);
	zassert_true(MB.status_seen, "the block was seen");
	zassert_equal(MB.state, M7_BOOT_STARTING, "and is not an M7 to publish to as UP");
	(void)run(10);
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_equal(MB.reason, M7_BOOT_ABSENT);
	zassert_equal(HW.stops, 1u);
	zassert_equal(L.state, LINK_RING_NO_M7);
}

ZTEST(m7_boot, test_an_m7_that_comes_up_late)
{
	/* just inside its time: taken */
	M7.boot_ms = 2900u;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(3100);
	zassert_equal(MB.state, M7_BOOT_UP, "an M7 up after %u ms is inside the wait", MB.up_ms);
	zassert_equal(HW.stops, 0u);

	/* past it: stopped before it gets there, and it stays stopped */
	setup(NULL);
	M7.boot_ms = 3200u;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(6000);
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_equal(MB.reason, M7_BOOT_ABSENT);
	zassert_equal(HW.stops, 1u);
	zassert_false(M7.up, "the core was in reset again before its main() ran");
	zassert_equal(L.state, LINK_RING_NO_M7);
}

ZTEST(m7_boot, test_an_m7_of_another_map_keeps_the_panel_and_gets_no_frame)
{
	M7.fb_w = 1024u;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(400);
	zassert_equal(MB.state, M7_BOOT_MISMATCH);
	zassert_equal(L.state, LINK_RING_MISMATCH);
	zassert_equal(HW.stops, 0u, "a safety layer of another build is not taken off the panel");
	zassert_equal(ui_frame(), 0, "nothing is published to it");
	(void)run(5000);
	zassert_equal(MB.state, M7_BOOT_MISMATCH);
	zassert_equal(HW.stops, 0u);
}

ZTEST(m7_boot, test_an_m7_that_dies_after_coming_up_is_the_links_to_report)
{
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(300);
	zassert_equal(MB.state, M7_BOOT_UP);
	M7.silent = true;
	(void)run(3000);
	zassert_equal(L.state, LINK_RING_LOST);
	zassert_equal(MB.state, M7_BOOT_UP, "the start has done its part");
	zassert_equal(HW.stops, 0u, "and does not stop an M7 that was up");
}

/* ============================================================== the panel */

ZTEST(m7_boot, test_a_panel_that_fails_stops_the_m7_before_it_flips)
{
	uint32_t ev;

	HW.panel = M7_BOOT_PANEL_PENDING;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(60);
	zassert_equal(ui_frame(), 0);
	HW.panel = M7_BOOT_PANEL_FAILED;
	ev = run(2);
	zassert_true((ev & M7_BOOT_EV_STATE) != 0u);
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_equal(MB.reason, M7_BOOT_NO_PANEL);
	zassert_equal(HW.stops, 1u);
	zassert_false(M7.up, "stopped before its main() ran");
	zassert_equal(L.state, LINK_RING_NO_M7);
	for (unsigned int i = 0; i < 50u; i++) {
		zassert_equal(ui_frame(), 0);
		(void)run(16);
	}
	zassert_equal(RING->produced, 0u, "no frame ever reaches the ring");
	zassert_false(M7.lcdif_touched);

	/* failed after the M7 came up: stopped all the same */
	setup(NULL);
	HW.panel = M7_BOOT_PANEL_PENDING;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(300);
	zassert_equal(MB.state, M7_BOOT_UP);
	HW.panel = M7_BOOT_PANEL_FAILED;
	(void)run(2);
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_equal(MB.reason, M7_BOOT_NO_PANEL);
	zassert_equal(HW.stops, 1u);
	zassert_false(M7.lcdif_touched);
}

/*
 * A bring-up that never finishes: the M7 would put its layer up by itself
 * after its own deadline (2 s of its uptime) and read the LCDIF to do it.
 * It is stopped well before.
 */
ZTEST(m7_boot, test_a_panel_that_never_comes_up_stops_the_m7_before_its_own_deadline)
{
	HW.panel = M7_BOOT_PANEL_PENDING;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(990);
	zassert_equal(MB.state, M7_BOOT_UP, "the M7 is up and waiting");
	zassert_equal(HW.stops, 0u);
	(void)run(20);
	zassert_equal(MB.state, M7_BOOT_STOPPED);
	zassert_equal(MB.reason, M7_BOOT_NO_PANEL);
	zassert_equal(HW.stops, 1u);
	zassert_true(now_ms - HW.released_at < 2000u,
		     "stopped before the M7's first-frame deadline, had its main() run at the release");
	zassert_false(M7.lcdif_touched);

	/* a panel that is slow and inside the wait is no failure */
	setup(NULL);
	HW.panel = M7_BOOT_PANEL_PENDING;
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(900);
	HW.panel = M7_BOOT_PANEL_RUNNING;
	(void)run(500);
	zassert_equal(MB.state, M7_BOOT_UP);
	zassert_equal(HW.stops, 0u);
	zassert_equal(ui_frame(), 1);
}

ZTEST(m7_boot, test_an_image_that_does_not_bring_the_panel_up_takes_it_as_running)
{
	ops.panel = NULL;
	HW.panel = M7_BOOT_PANEL_RUNNING; /* for the model's flip check: somebody brought it up */
	zassert_equal(start(), M7_BOOT_STARTING);
	zassert_equal(ui_frame(), 0, "before the first look nothing is known: kept");
	(void)run(1);
	zassert_equal(RING->produced, 1u, "and published at the first look");
	zassert_equal(ui_frame(), 1);
	(void)run(3000);
	zassert_equal(MB.state, M7_BOOT_UP);
	zassert_equal(HW.stops, 0u);
}

/* ===================================================== the link's new state */

ZTEST(m7_boot, test_starting_is_entered_and_left_only_as_documented)
{
	/* not from another state */
	link_ring_core_m7_absent(&L);
	zassert_equal(L.state, LINK_RING_NO_M7);
	link_ring_core_m7_released(&L);
	zassert_equal(L.state, LINK_RING_STARTING);
	zassert_str_equal(link_ring_state_str(L.state), "M7 starting");
	/* a poll with no M7 leaves it */
	(void)link_ring_core_poll(&L, now_ms);
	(void)link_ring_core_poll(&L, now_ms + 5000u);
	zassert_equal(L.state, LINK_RING_STARTING, "only a beat or the start's verdict ends it");
	link_ring_core_m7_released(&L);
	zassert_equal(L.state, LINK_RING_STARTING);
	link_ring_core_m7_absent(&L);
	zassert_equal(L.state, LINK_RING_NO_M7);
	/* and neither call disturbs an M7 that is up */
	zassert_equal(start(), M7_BOOT_STARTING);
	(void)run(300);
	zassert_equal(L.state, LINK_RING_UP);
	link_ring_core_m7_absent(&L);
	link_ring_core_m7_released(&L);
	zassert_equal(L.state, LINK_RING_UP);
}

ZTEST(m7_boot, test_the_names_exist)
{
	for (int s = M7_BOOT_OFF; s <= M7_BOOT_STOPPED; s++) {
		zassert_not_equal(m7_boot_state_str((enum m7_boot_state)s)[0], '?', "state %d", s);
	}
	for (int r = M7_BOOT_OK; r <= M7_BOOT_NO_PANEL; r++) {
		zassert_not_equal(m7_boot_reason_str((enum m7_boot_reason)r)[0], '?', "reason %d", r);
	}
}

ZTEST_SUITE(m7_boot, NULL, NULL, setup, NULL, NULL);

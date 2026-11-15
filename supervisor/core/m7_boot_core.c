/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Starting the M7 from the Supervisor: the decisions (m7_boot_core.h says
 * why they are in a file of their own).
 *
 * What the working code did before this (yakogl's board layer for route 3,
 * board_route3.c: m7_load, m7_start, m7_release, m7_check, m7_give_up) and
 * what is kept from it, with its reasons:
 *
 * - The M7 is loaded as Linux's remoteproc loads it: every loadable segment
 *   at its physical address, the file's bytes copied and the rest of the
 *   segment cleared. The TCMs are written in whole 32-bit words (they are
 *   ECC memory: a partial-word store is a read-modify-write of a word that
 *   was never written).
 * - What an earlier boot's M7 left in DDR must not read as this boot's: its
 *   status magic and its page's magic are cleared before the load. The M7
 *   writes both again when it starts. (The ring is new already: the link set
 *   it up with a session the last boot did not use.)
 * - The ring's session goes into the M7's control block before the release,
 *   and the ring beats once: the M7 then believes the ring at its first look
 *   instead of waiting for the heartbeat to move, and knows this is a cold
 *   start whose first picture is the producer's frame (it flips nothing and
 *   keeps the panel dark until that frame, or until its own deadline).
 * - The core is released as soon as it is loaded, not after the first frame
 *   and not after the panel: its start, its first render of the safety layer
 *   and its wait for a frame then run beside this core's GPU bring-up and
 *   first render. Released after frame 1 it was 463 ms later than it had to
 *   be, with its 290 ms to the first flip on the critical path; released
 *   after the panel, its first render (33 ms) stood between the panel and
 *   the first picture (yakogl's timelines of 2026-10-29). It is safe before
 *   the panel runs because the M7 touches the display only to flip, and on
 *   such a start flips nothing before it has a frame, and a frame is
 *   published only once the panel runs (m7_boot_core_send_frame()).
 *
 * - A frame finished before the panel runs is kept, not dropped, and the
 *   poll that first sees the panel running publishes it. Dropped, as it was
 *   until 2026-11-15, the first picture waited for the rich UI's next frame:
 *   frame 1 was finished 9 ms before the panel (523.5 and 532.5 ms on the
 *   board), the rich UI, which saw every buffer free again, drew frame 2
 *   into frame 1's buffer on the display loop's plain timer (no vsync
 *   reports come before a frame is on the panel) and handed it over at the
 *   tick after, and the M7 found that one at 554.4 ms and latched it at
 *   560.3, two panel periods after the vblank frame 1 could have made. The
 *   kept frame's buffer stays the sender's to leave alone
 *   (m7_boot_core_seq_shown()); a newer frame takes its place and frees it.
 * - An M7 that does not come up is stopped again, so that it cannot start
 *   flipping minutes later under an image that has stopped expecting it.
 *
 * What is different here:
 *
 * - The image is not an ELF inside this one but a blob the loader staged
 *   (sdk/tools/m7split.py), checked whole before a byte of the M7's memory is
 *   written, and its TCM words are read back.
 * - "Up" is the frame-ring link's judgement (a heartbeat that moves, and the
 *   map and ring version of this build), not the status block's magic alone:
 *   a block with the magic and a core that then stops in its start-up is not
 *   an M7 to publish to. The magic's first appearance is still recorded.
 * - There is no fallback picture. yakogl's image flipped its own windows when
 *   the M7 was absent; the Supervisor has no path to the panel of its own and
 *   is not given one: without an M7 it runs, says so once, drops its frames
 *   and the link reports "no M7".
 * - The M7's own deadline for the first frame is its Kconfig
 *   (MCUI_M7_FIRST_FRAME_WAIT_MS, 2 s of its uptime): past it the M7 puts its
 *   layer up over black and so reads the LCDIF. `panel_wait_ms` must be well
 *   below that: a panel that is not running by then never will be, and the
 *   M7 is stopped before it can touch a display block that has no power.
 */
#include <string.h>

#include "m7_boot_core.h"
#include "m7_mem.h"

_Static_assert(sizeof(struct m7_blob_header) == M7_BLOB_HEADER_BYTES, "the blob's header is 256 bytes");
_Static_assert(sizeof(struct m7_blob_record) == 16, "a blob record is four words");
_Static_assert(M7_CTRL_ADDR >= M7_UNCACHED_BASE &&
		       M7_CTRL_ADDR + sizeof(struct m7_control) <= M7_RAMLOG_ADDR,
	       "the M7's control block is in the window, below its console ring");
_Static_assert(M7_RAMLOG_ADDR + M7_RAMLOG_SIZE <= M7_RING_ADDR,
	       "the console ring ends below the frame ring");

_Static_assert(CLUSTER_BOOT_TIMELINE_ADDR >= M7_A53_FAULT_ADDR + M7_A53_FAULT_SIZE &&
		       CLUSTER_BOOT_TIMELINE_ADDR + sizeof(struct cluster_boot_timeline) <=
			       M7_UNCACHED_BASE + M7_UNCACHED_SIZE,
	       "the timeline page is in the M7's non-cacheable window, after the fault page");

/* ---- CRC-32 ------------------------------------------------------------- */

uint32_t m7_boot_crc32(uint32_t crc, const uint8_t *data, size_t len)
{
	static uint32_t table[256];

	if (table[1] == 0u) {
		for (uint32_t i = 0; i < 256u; i++) {
			uint32_t c = i;

			for (int k = 0; k < 8; k++) {
				c = (c & 1u) != 0u ? 0xedb88320u ^ (c >> 1) : c >> 1;
			}
			table[i] = c;
		}
	}
	crc = ~crc;
	for (size_t i = 0; i < len; i++) {
		crc = table[(crc ^ data[i]) & 0xffu] ^ (crc >> 8);
	}
	return ~crc;
}

/* ---- the blob ------------------------------------------------------------ */

enum region {
	REGION_NONE = 0,
	REGION_TCM,
	REGION_DDR,
};

static bool within(uint32_t dest, uint32_t memsz, uint32_t lo, uint32_t hi)
{
	return dest >= lo && (uint64_t)dest + memsz <= hi;
}

/* Where a record may go (m7split.py, REGIONS): the two TCMs, the M7's code
 * and data in DDR up to its non-cacheable window, and its console ring.
 * Nothing else: not the blocks and pages of the window this side has written
 * by the time it loads, and not a frame buffer. */
static enum region region_of(uint32_t dest, uint32_t memsz)
{
	if (within(dest, memsz, M7_ITCM_BASE, M7_ITCM_BASE + M7_TCM_SIZE) ||
	    within(dest, memsz, M7_DTCM_BASE, M7_DTCM_BASE + M7_TCM_SIZE)) {
		return REGION_TCM;
	}
	if (within(dest, memsz, M7_CACHEABLE_BASE, M7_UNCACHED_BASE) ||
	    within(dest, memsz, M7_RAMLOG_ADDR, M7_RAMLOG_ADDR + M7_RAMLOG_SIZE)) {
		return REGION_DDR;
	}
	return REGION_NONE;
}

static enum m7_boot_reason header_check(const void *blob, size_t avail, struct m7_blob_header *h)
{
	struct m7_blob_header z;

	if (blob == NULL || avail < sizeof(*h)) {
		return M7_BOOT_NO_BLOB;
	}
	memcpy(h, blob, sizeof(*h));
	if (h->magic != M7_BLOB_MAGIC) {
		return M7_BOOT_NO_BLOB;
	}
	z = *h;
	z.header_crc32 = 0u;
	if (m7_boot_crc32(0u, (const uint8_t *)&z, sizeof(z)) != h->header_crc32) {
		return M7_BOOT_BAD_HEADER;
	}
	if (h->version != M7_BLOB_VERSION || h->header_bytes != M7_BLOB_HEADER_BYTES ||
	    (h->total_bytes & 3u) != 0u || h->total_bytes < M7_BLOB_HEADER_BYTES ||
	    h->reserved != 0u || h->reserved2[0] != 0u || h->reserved2[1] != 0u || h->count == 0u ||
	    h->count > M7_BLOB_MAX_RECORDS) {
		return M7_BOOT_BAD_HEADER;
	}
	for (uint32_t i = h->count; i < M7_BLOB_MAX_RECORDS; i++) {
		const struct m7_blob_record *r = &h->rec[i];

		if ((r->dest | r->offset | r->filesz | r->memsz) != 0u) {
			return M7_BOOT_BAD_HEADER;
		}
	}
	return M7_BOOT_OK;
}

enum m7_boot_reason m7_blob_header_check(const void *blob, size_t avail, uint32_t *total)
{
	struct m7_blob_header h;
	const enum m7_boot_reason why = header_check(blob, avail, &h);

	if (why == M7_BOOT_OK && total != NULL) {
		*total = h.total_bytes;
	}
	return why;
}

enum m7_boot_reason m7_blob_check(const void *blob, size_t avail, struct m7_blob_header *out,
				  uint32_t *bad)
{
	struct m7_blob_header h;
	enum m7_boot_reason why = header_check(blob, avail, &h);
	bool vectors = false;

	if (why != M7_BOOT_OK) {
		return why;
	}
	if (h.total_bytes > avail) {
		return M7_BOOT_BAD_HEADER;
	}
	for (uint32_t i = 0; i < h.count; i++) {
		const struct m7_blob_record *r = &h.rec[i];
		const enum region where = r->memsz != 0u ? region_of(r->dest, r->memsz) : REGION_NONE;

		if (bad != NULL) {
			*bad = i;
		}
		if (where == REGION_NONE || r->filesz > r->memsz ||
		    (where == REGION_TCM && (r->dest & 3u) != 0u) || (r->offset & 3u) != 0u ||
		    r->offset < M7_BLOB_HEADER_BYTES ||
		    (uint64_t)r->offset + r->filesz > h.total_bytes) {
			return M7_BOOT_BAD_RECORD;
		}
		for (uint32_t j = 0; j < i; j++) {
			const struct m7_blob_record *o = &h.rec[j];

			if (r->dest < (uint64_t)o->dest + o->memsz &&
			    o->dest < (uint64_t)r->dest + r->memsz) {
				return M7_BOOT_BAD_RECORD;
			}
		}
		/* The M7's first two words: its stack pointer and reset vector. */
		if (r->dest == M7_ITCM_BASE && r->filesz >= 8u) {
			vectors = true;
		}
	}
	if (!vectors) {
		if (bad != NULL) {
			*bad = h.count;
		}
		return M7_BOOT_BAD_RECORD;
	}
	if (m7_boot_crc32(0u, (const uint8_t *)blob + M7_BLOB_HEADER_BYTES,
			  h.total_bytes - M7_BLOB_HEADER_BYTES) != h.data_crc32) {
		return M7_BOOT_BAD_DATA;
	}
	if (out != NULL) {
		*out = h;
	}
	return M7_BOOT_OK;
}

/* One record into a TCM, in whole words, then every word read back. */
static enum m7_boot_reason place_tcm(struct m7_boot *mb, const struct m7_blob_record *r,
				     const uint8_t *src)
{
	const uint32_t words = (r->memsz + 3u) / 4u;

	for (int pass = 0; pass < 2; pass++) {
		for (uint32_t i = 0; i < words; i++) {
			const uint32_t addr = r->dest + i * 4u;
			uint32_t want = 0u, got = 0u;

			for (uint32_t b = 0; b < 4u; b++) {
				const uint32_t at = i * 4u + b;

				if (at < r->filesz) {
					want |= (uint32_t)src[at] << (8u * b);
				}
			}
			if (pass == 0) {
				if (mb->ops->tcm_write(mb->ctx, addr, want) != 0) {
					return M7_BOOT_TCM_FAILED;
				}
				continue;
			}
			if (mb->ops->tcm_read(mb->ctx, addr, &got) != 0) {
				return M7_BOOT_TCM_FAILED;
			}
			if (got != want) {
				mb->fail_at = addr;
				mb->fail_want = want;
				mb->fail_got = got;
				return M7_BOOT_TCM_MISMATCH;
			}
		}
	}
	return M7_BOOT_OK;
}

static enum m7_boot_reason place(struct m7_boot *mb, const struct m7_blob_header *h,
				 const uint8_t *blob)
{
	for (uint32_t i = 0; i < h->count; i++) {
		const struct m7_blob_record *r = &h->rec[i];
		enum m7_boot_reason why = M7_BOOT_OK;

		mb->fail_at = i;
		if (region_of(r->dest, r->memsz) == REGION_TCM) {
			why = place_tcm(mb, r, blob + r->offset);
		} else if (mb->ops->ddr_load(mb->ctx, r->dest, blob + r->offset, r->filesz,
					     r->memsz) != 0) {
			why = M7_BOOT_DDR_FAILED;
		}
		if (why != M7_BOOT_OK) {
			return why;
		}
	}
	mb->fail_at = 0u;
	return M7_BOOT_OK;
}

/* ---- the timeline ---------------------------------------------------------- */

void m7_boot_tl_mark_at(struct m7_boot_tl *tl, enum cluster_tl_a53 stage, uint64_t counter)
{
	if ((unsigned int)stage >= CLUSTER_BOOT_TIMELINE_SLOTS || tl->a53[stage] != 0u) {
		return;
	}
	/* 0 is "not reached": a counter that reads 0 is stamped as 1 */
	tl->a53[stage] = counter != 0u ? counter : 1u;
	if (tl->page != NULL) {
		tl->page->a53[stage] = tl->a53[stage];
	}
}

void m7_boot_tl_attach(struct m7_boot_tl *tl, void *window, uint32_t cntfrq)
{
	volatile struct cluster_boot_timeline *page =
		(volatile struct cluster_boot_timeline *)((uint8_t *)window +
							 (CLUSTER_BOOT_TIMELINE_ADDR -
							  M7_UNCACHED_BASE));
	volatile uint32_t *w = (volatile uint32_t *)page;

	/* The last boot's page stops being one first, then goes. */
	page->magic = 0u;
	CLUSTER_FRAME_RING_BARRIER();
	for (size_t i = 0; i < sizeof(*page) / 4u; i++) {
		w[i] = 0u;
	}
	page->version = CLUSTER_BOOT_TIMELINE_VERSION;
	page->cntfrq = cntfrq;
	/*
	 * From here a stamp goes to the page as well. Set before the copy:
	 * a stage stamped on another thread during it is either in a53[]
	 * when the copy gets there or finds the page and writes it itself.
	 */
	tl->page = page;
	for (unsigned int i = 0; i < CLUSTER_BOOT_TIMELINE_SLOTS; i++) {
		if (tl->a53[i] != 0u) {
			page->a53[i] = tl->a53[i];
		}
	}
	CLUSTER_FRAME_RING_BARRIER();
	page->magic = CLUSTER_BOOT_TIMELINE_MAGIC;
}

void m7_boot_tl_loader(struct m7_boot_tl *tl, const uint64_t t[M7_BOOT_TL_LOADER_STAMPS])
{
	static const enum cluster_tl_a53 at[M7_BOOT_TL_LOADER_STAMPS] = {
		CLUSTER_TL_A53_LOADER_ENTRY,     CLUSTER_TL_A53_LOADER_MAIN,
		CLUSTER_TL_A53_LOADER_READ,      CLUSTER_TL_A53_LOADER_UNPACKED,
		CLUSTER_TL_A53_LOADER_JUMP,      CLUSTER_TL_A53_LOADER_STORED_OK,
		CLUSTER_TL_A53_LOADER_DECODED,   CLUSTER_TL_A53_LOADER_ZEROED,
	};

	for (unsigned int i = 0; i < M7_BOOT_TL_LOADER_STAMPS; i++) {
		if (t[i] != 0u) {
			m7_boot_tl_mark_at(tl, at[i], t[i]);
		}
	}
}

static void mark(const struct m7_boot *mb, enum cluster_tl_a53 stage)
{
	if (mb->ops->mark != NULL) {
		mb->ops->mark(mb->ctx, stage);
	}
}

/* ---- the start ------------------------------------------------------------ */

static volatile struct m7_control *control_of(const struct m7_boot *mb)
{
	return (volatile struct m7_control *)(mb->lr->window + (M7_CTRL_ADDR - M7_UNCACHED_BASE));
}

static enum m7_boot_state held(struct m7_boot *mb, enum m7_boot_reason why)
{
	mb->state = M7_BOOT_HELD;
	mb->reason = why;
	return mb->state;
}

enum m7_boot_state m7_boot_core_start(struct m7_boot *mb, struct link_ring *lr,
				      const struct m7_boot_ops *ops, void *ctx, const void *blob,
				      size_t avail, uint32_t now_ms)
{
	const uint32_t m7_wait_ms = mb->m7_wait_ms, panel_wait_ms = mb->panel_wait_ms;
	struct m7_boot_tl *const tl = mb->tl;
	const uint32_t cntfrq = mb->cntfrq;
	struct m7_blob_header h;
	enum m7_boot_reason why;

	memset(mb, 0, sizeof(*mb));
	mb->m7_wait_ms = m7_wait_ms;
	mb->panel_wait_ms = panel_wait_ms;
	mb->tl = tl;
	mb->cntfrq = cntfrq;
	mb->ops = ops;
	mb->ctx = ctx;
	mb->lr = lr;

	/*
	 * An M7 that runs already was started by something before this image
	 * (a debugger, another boot stage; one day this image's own earlier
	 * life). Loading over a running core's code, or clearing its status
	 * block, is not a way to adopt it: it is left as it is, and the link
	 * finds it by its heartbeat as it finds any M7.
	 */
	if (ops->started(ctx)) {
		mb->state = M7_BOOT_FOREIGN;
		mb->reason = M7_BOOT_RUNNING_ALREADY;
		return mb->state;
	}

	/* DDR keeps its contents over a warm reset, and the M7 is in reset:
	 * whatever status block and page are there are a dead M7's. */
	((volatile struct m7_status *)lr->status)->magic = 0u;
	lr->page->magic = 0u;
	/* And the timeline page is this boot's: the M7 writes its half of it
	 * from its first instruction of main(), so before the release, and
	 * only now that no M7 runs (the attach clears the M7's stamps). */
	if (tl != NULL) {
		m7_boot_tl_attach(tl, (void *)lr->window, cntfrq);
	}

	why = m7_blob_check(blob, avail, &h, &mb->fail_at);
	if (why != M7_BOOT_OK) {
		return held(mb, why);
	}
	mb->blob_bytes = h.total_bytes;
	mb->blob_build_id = h.build_id;
	mb->blob_entry = h.entry;
	mb->blob_records = h.count;

	why = place(mb, &h, (const uint8_t *)blob);
	if (why != M7_BOOT_OK) {
		return held(mb, why);
	}
	mark(mb, CLUSTER_TL_A53_WINDOW);

	/* The session, then one beat, then the release: at the M7's first
	 * look the ring is this boot's and alive. */
	control_of(mb)->a53_session = lr->session;
	link_ring_core_heartbeat(lr);
	if (ops->release(ctx) != 0) {
		control_of(mb)->a53_session = 0u;
		return held(mb, M7_BOOT_RELEASE_FAILED);
	}
	mark(mb, CLUSTER_TL_A53_M7_RELEASED);
	link_ring_core_m7_released(lr);
	mb->released_ms = now_ms;
	mb->state = M7_BOOT_STARTING;
	return mb->state;
}

/* The kept frame never reaches the ring: counted with the frames before the
 * panel that did not, and its buffer is the sender's again. */
static void discard_kept(struct m7_boot *mb)
{
	if (mb->panel_held) {
		mb->panel_held = false;
		mb->panel_drops++;
	}
}

static uint32_t give_up(struct m7_boot *mb, enum m7_boot_reason why)
{
	discard_kept(mb);
	mb->ops->stop(mb->ctx);
	link_ring_core_m7_absent(mb->lr);
	mb->state = M7_BOOT_STOPPED;
	mb->reason = why;
	return M7_BOOT_EV_STATE;
}

uint32_t m7_boot_core_poll(struct m7_boot *mb, uint32_t now_ms)
{
	const enum m7_boot_panel panel =
		mb->ops->panel != NULL ? mb->ops->panel(mb->ctx) : M7_BOOT_PANEL_RUNNING;
	const uint32_t since = now_ms - mb->released_ms;
	uint32_t ev = 0u;

	if (!mb->panel_running && panel == M7_BOOT_PANEL_RUNNING) {
		mb->panel_running = true;
		ev |= M7_BOOT_EV_PANEL;
	}

	if (mb->state == M7_BOOT_STARTING) {
		const volatile struct m7_status *st = (const volatile struct m7_status *)mb->lr->status;

		if (!mb->status_seen && st->magic == M7_STATUS_MAGIC) {
			mb->status_seen = true;
			mb->status_ms = since;
			mark(mb, CLUSTER_TL_A53_M7_UP);
			ev |= M7_BOOT_EV_STATUS;
		}
		if (mb->lr->state == LINK_RING_UP) {
			mb->state = M7_BOOT_UP;
			mb->up_ms = since;
			ev |= M7_BOOT_EV_STATE;
		} else if (mb->lr->state == LINK_RING_MISMATCH) {
			/* It runs and owns the panel with its own picture; the
			 * link publishes nothing to it. Not stopped: a safety
			 * layer of another build is still a safety layer. */
			mb->state = M7_BOOT_MISMATCH;
			discard_kept(mb);
			ev |= M7_BOOT_EV_STATE;
		} else if (since >= mb->m7_wait_ms) {
			ev |= give_up(mb, M7_BOOT_ABSENT);
		}
	}

	/*
	 * An M7 this image released flips sooner or later, with a frame or
	 * without (its own deadline for the first frame): no panel by now is
	 * no panel then. Stopped before it reads a display block that has no
	 * power.
	 */
	if ((mb->state == M7_BOOT_STARTING || mb->state == M7_BOOT_UP) && !mb->panel_running &&
	    (panel == M7_BOOT_PANEL_FAILED || since >= mb->panel_wait_ms)) {
		ev |= give_up(mb, M7_BOOT_NO_PANEL);
	}

	/*
	 * The frame kept for the panel goes out in the pass that saw it
	 * running, after the link's look (link_ring_core_poll() ran first in
	 * this pass) and the M7's verdict above: published like a frame handed
	 * over now. The M7 takes it at its next look, composites its layer into
	 * it and flips at the next vblank -- the first lit picture is still
	 * that composite: the backlight is the M7's, after that flip latched.
	 */
	if (mb->panel_running && mb->panel_held) {
		mb->panel_held = false;
		mb->panel_kept = link_ring_core_send_frame(mb->lr, &mb->panel_frame);
	}

	if (!mb->first_shown && mb->lr->stats.vsyncs != 0u) {
		mb->first_shown = true;
		mb->first_shown_ms = since;
		ev |= M7_BOOT_EV_FIRST_SHOWN;
	}
	return ev;
}

bool m7_boot_core_send_frame(struct m7_boot *mb, const struct cluster_frame *f)
{
	if (!mb->panel_running) {
		if (mb->state == M7_BOOT_STARTING || mb->state == M7_BOOT_UP) {
			/* Kept for the panel; the one it replaces is older and
			 * its buffer is the sender's again (seq_shown below). */
			discard_kept(mb);
			mb->panel_frame = *f;
			mb->panel_held = true;
		} else {
			/* No M7 of ours will show it (not started, stopped, or
			 * one of another map): nothing to keep it for. */
			mb->panel_drops++;
		}
		return false;
	}
	return link_ring_core_send_frame(mb->lr, f);
}

uint32_t m7_boot_core_seq_shown(const struct m7_boot *mb)
{
	if (mb->panel_held) {
		return mb->panel_frame.seq;
	}
	return mb->lr != NULL ? link_ring_core_seq_shown(mb->lr) : UINT32_MAX;
}

const char *m7_boot_state_str(enum m7_boot_state s)
{
	switch (s) {
	case M7_BOOT_OFF:
		return "not attempted";
	case M7_BOOT_HELD:
		return "not started";
	case M7_BOOT_FOREIGN:
		return "was running already, left alone";
	case M7_BOOT_STARTING:
		return "released, starting";
	case M7_BOOT_UP:
		return "up";
	case M7_BOOT_MISMATCH:
		return "runs another map";
	case M7_BOOT_STOPPED:
		return "stopped again";
	default:
		return "?";
	}
}

const char *m7_boot_reason_str(enum m7_boot_reason r)
{
	switch (r) {
	case M7_BOOT_OK:
		return "ok";
	case M7_BOOT_RUNNING_ALREADY:
		return "the M7 was out of reset before this image";
	case M7_BOOT_NO_BLOB:
		return "no M7 image at the staging address";
	case M7_BOOT_BAD_HEADER:
		return "the M7 image's header is damaged or of another version";
	case M7_BOOT_BAD_RECORD:
		return "an M7 image record lies outside the M7's memory or over another";
	case M7_BOOT_BAD_DATA:
		return "the M7 image's data fails its CRC-32";
	case M7_BOOT_DDR_FAILED:
		return "the M7's DDR could not be written";
	case M7_BOOT_TCM_FAILED:
		return "the M7's TCM could not be accessed";
	case M7_BOOT_TCM_MISMATCH:
		return "a TCM word read back other than written";
	case M7_BOOT_RELEASE_FAILED:
		return "the M7 could not be released";
	case M7_BOOT_ABSENT:
		return "the M7 did not come up in time";
	case M7_BOOT_NO_PANEL:
		return "the panel did not come up";
	default:
		return "?";
	}
}

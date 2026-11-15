/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Starting the Cortex-M7 platform firmware from the A53 Supervisor (Verdin
 * iMX8M Plus, "route 3"): the half with no Zephyr in it.
 *
 * m7_boot.c maps memory, issues the SMC and talks to the display driver; this
 * file and m7_boot_core.c decide. They are handed the M7's non-cacheable
 * window (through the frame-ring link's state, link_ring_core.h), the staged
 * image and a handful of functions for the hardware, so the same code runs on
 * native_sim with a model of the M7's memory behind those functions
 * (tests/m7_boot).
 *
 * The staged image is sdk/tools/m7split.py's blob; its layout is repeated
 * here (struct m7_blob_header) and the two are held together by the test,
 * which feeds this reader blobs that script wrote.
 */
#ifndef MCUI_M7_BOOT_CORE_H_
#define MCUI_M7_BOOT_CORE_H_

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include <cluster/boot_timeline.h>
#include "link_ring_core.h"

/* ---- the staged image (sdk/tools/m7split.py) ---------------------------- */

#define M7_BLOB_MAGIC 0x4c42374du /* 'M7BL' */
#define M7_BLOB_VERSION 1u
#define M7_BLOB_HEADER_BYTES 256u
#define M7_BLOB_MAX_RECORDS 13u

/* One PT_LOAD of the firmware's ELF. */
struct m7_blob_record {
	uint32_t dest;   /* the M7's address (p_paddr) */
	uint32_t offset; /* of its bytes, from the blob's first byte; a multiple of 4 */
	uint32_t filesz; /* bytes copied */
	uint32_t memsz;  /* bytes owned: the rest is cleared */
};

struct m7_blob_header {
	uint32_t magic;
	uint32_t version;
	uint32_t header_bytes; /* M7_BLOB_HEADER_BYTES */
	uint32_t total_bytes;  /* header and data, a multiple of 4 */
	uint32_t entry;        /* the ELF's e_entry, for the log */
	uint32_t build_id;     /* the firmware's build id, 0 when unknown */
	uint32_t count;        /* records, 1..M7_BLOB_MAX_RECORDS */
	uint32_t data_crc32;   /* of bytes header_bytes..total_bytes */
	uint32_t header_crc32; /* of the header with this field zero */
	uint32_t reserved;     /* zero */
	struct m7_blob_record rec[M7_BLOB_MAX_RECORDS];
	uint32_t reserved2[2]; /* zero */
};

/*
 * The M7's TCMs. The M7 fetches its initial stack pointer and reset vector
 * from address 0, its ITCM; the A53 sees the two TCMs at other addresses
 * (IMX8MPRM; Linux's imx_rproc_att_imx8mn has the same table).
 */
#define M7_ITCM_BASE 0x00000000u /* the M7's view */
#define M7_ITCM_A53 0x007e0000u  /* the A53's view of the same memory */
#define M7_DTCM_BASE 0x20000000u
#define M7_DTCM_A53 0x00800000u
#define M7_TCM_SIZE 0x00020000u

/* ---- what can go wrong, and what the start does about it ----------------- */

enum m7_boot_reason {
	M7_BOOT_OK = 0,
	/* Refused before any of the M7's memory was written: */
	M7_BOOT_RUNNING_ALREADY, /* the M7 was out of reset when this image started */
	M7_BOOT_NO_BLOB,         /* no blob at the staging address (no magic) */
	M7_BOOT_BAD_HEADER,      /* a blob header that does not hold together */
	M7_BOOT_BAD_RECORD,      /* a record outside the M7's memory, or over another */
	M7_BOOT_BAD_DATA,        /* the data's CRC-32 */
	/* Stopped while loading (the M7 still held): */
	M7_BOOT_DDR_FAILED,      /* the M7's DDR could not be written (a mapping) */
	M7_BOOT_TCM_FAILED,      /* a TCM could not be written or read */
	M7_BOOT_TCM_MISMATCH,    /* a TCM word read back other than written */
	M7_BOOT_RELEASE_FAILED,  /* the core could not be released */
	/* Released, and stopped again: */
	M7_BOOT_ABSENT,          /* it did not come up in time */
	M7_BOOT_NO_PANEL,        /* the panel did not come up: nothing for it to flip */
};

enum m7_boot_state {
	M7_BOOT_OFF = 0,  /* m7_boot_core_start() has not run */
	M7_BOOT_HELD,     /* not started; `reason` says why. The M7 is in reset. */
	M7_BOOT_FOREIGN,  /* it ran before this image did: left alone, nothing written */
	M7_BOOT_STARTING, /* loaded and released; not seen beating yet */
	M7_BOOT_UP,       /* the frame-ring link saw it alive with this map */
	M7_BOOT_MISMATCH, /* it runs, with another map: it owns the panel */
	M7_BOOT_STOPPED,  /* released and stopped again; `reason` says why */
};

/* The panel as the start sees it (panel_imx8mp.h's three states). */
enum m7_boot_panel {
	M7_BOOT_PANEL_PENDING = 0,
	M7_BOOT_PANEL_RUNNING,
	M7_BOOT_PANEL_FAILED,
};

/*
 * The hardware, as functions. Each returns 0 or a negative errno unless it
 * says otherwise; `ctx` is the caller's.
 */
struct m7_boot_ops {
	/* Is the M7 out of reset now (TF-A: "started")? */
	bool (*started)(void *ctx);
	/* `filesz` bytes of `src` to the M7's DDR at `dest`, then zeros up to
	 * `memsz`, in a way the M7 sees without a cache flush on either side. */
	int (*ddr_load)(void *ctx, uint32_t dest, const uint8_t *src, uint32_t filesz,
			uint32_t memsz);
	/* One 32-bit word of a TCM, by the M7's address (a multiple of 4). */
	int (*tcm_write)(void *ctx, uint32_t m7_addr, uint32_t word);
	int (*tcm_read)(void *ctx, uint32_t m7_addr, uint32_t *word);
	/* Let the core run from its reset vector. */
	int (*release)(void *ctx);
	/* Put it back in reset. */
	void (*stop)(void *ctx);
	/* Where the panel's bring-up stands. NULL: this image does not bring
	 * the panel up, and it is taken as running. */
	enum m7_boot_panel (*panel)(void *ctx);
	/* Stamp a stage of the cold-start timeline now (m7_boot_tl_mark_at()
	 * with the system counter). The start stamps WINDOW (the M7 is
	 * loaded), M7_RELEASED and M7_UP (its status block was seen). NULL:
	 * no timeline. */
	void (*mark)(void *ctx, enum cluster_tl_a53 stage);
};

/* m7_boot_core_poll() reports what happened since the last call. */
#define M7_BOOT_EV_STATE 0x1u       /* enum m7_boot_state changed */
#define M7_BOOT_EV_STATUS 0x2u      /* the M7's status block appeared ('SAF7') */
#define M7_BOOT_EV_FIRST_SHOWN 0x4u /* the M7 has a frame of ours on the panel */
#define M7_BOOT_EV_PANEL 0x8u       /* the panel came up: frames are published from now,
				     * and the one kept for it already is */

struct m7_boot_tl;

struct m7_boot {
	const struct m7_boot_ops *ops;
	void *ctx;
	struct link_ring *lr;

	/* Set by the caller before m7_boot_core_start(). */
	uint32_t m7_wait_ms;    /* released to alive with this map, at most */
	uint32_t panel_wait_ms; /* released to the panel running, at most */
	struct m7_boot_tl *tl;  /* the timeline to set up in the window, or NULL */
	uint32_t cntfrq;        /* the system counter's rate, for its header */

	enum m7_boot_state state;
	enum m7_boot_reason reason;

	/* The image, as far as it was read. */
	uint32_t blob_bytes;
	uint32_t blob_build_id;
	uint32_t blob_entry;
	uint32_t blob_records;
	/* A refusal's detail: the record's index (BAD_RECORD, DDR_FAILED,
	 * TCM_FAILED) or the TCM address with what was written and read
	 * (TCM_MISMATCH). */
	uint32_t fail_at;
	uint32_t fail_want;
	uint32_t fail_got;

	uint32_t released_ms;   /* when the core was released */
	bool status_seen;       /* the status block appeared after the release */
	uint32_t status_ms;     /* ...this long after it */
	uint32_t up_ms;         /* released to M7_BOOT_UP */

	bool panel_running;     /* seen running once: it does not stop */
	/* The newest frame handed over before the panel ran, kept for it and
	 * published by the poll that sees it running (m7_boot_core_send_frame()). */
	bool panel_held;
	struct cluster_frame panel_frame;
	bool panel_kept;        /* a kept frame was published when the panel came up */
	uint32_t panel_drops;   /* frames handed over before the panel ran that never
				 * reached the ring: replaced by a newer one, or given
				 * up with the M7 */
	bool first_shown;       /* M7_BOOT_EV_FIRST_SHOWN was reported */
	uint32_t first_shown_ms; /* released to the first frame on the panel */
};

/*
 * Read a blob's header alone: is something staged at all, and how many
 * bytes. `avail` is how much of it the caller can read (at least
 * M7_BLOB_HEADER_BYTES). M7_BOOT_OK and *total, or NO_BLOB / BAD_HEADER.
 * For a caller that maps the header's page first and the whole blob after.
 */
enum m7_boot_reason m7_blob_header_check(const void *blob, size_t avail, uint32_t *total);

/*
 * Every check on a staged blob of which `avail` bytes are readable: the
 * header, the records' placement rules (m7split.py's, check_records) and the
 * data's CRC-32. Nothing is written. On BAD_RECORD *bad is the record's
 * index.
 */
enum m7_boot_reason m7_blob_check(const void *blob, size_t avail, struct m7_blob_header *out,
				  uint32_t *bad);

/*
 * The start, once, with the frame-ring link set up (link_ring_core_init():
 * the ring carries this boot's session) and nothing polling it yet:
 *
 *   1. an M7 that already runs is left alone (FOREIGN);
 *   2. what an earlier boot's M7 left in the window stops reading as an M7:
 *      its status magic and its page's; the timeline page is set up for
 *      this boot (mb->tl);
 *   3. the blob is checked whole (HELD on a refusal: no M7 memory written);
 *   4. each record is placed, a TCM's words read back (HELD on a failure);
 *   5. the ring's session goes into the M7's control block, the ring beats
 *      once, and the core is released (STARTING).
 *
 * `blob` may be NULL (nothing could be mapped): NO_BLOB. Returns the state.
 */
enum m7_boot_state m7_boot_core_start(struct m7_boot *mb, struct link_ring *lr,
				      const struct m7_boot_ops *ops, void *ctx, const void *blob,
				      size_t avail, uint32_t now_ms);

/*
 * Look again, after link_ring_core_poll() in the same pass and with the same
 * clock: has the M7 come up, has the panel, has either taken too long.
 * Returns M7_BOOT_EV_*. Stops the M7 (ops->stop) when it gives up on it.
 */
uint32_t m7_boot_core_poll(struct m7_boot *mb, uint32_t now_ms);

/*
 * Hand a frame to the link. Before the panel runs it is not published: the
 * M7 flips to the first frame it finds, and a flip reads the LCDIF, a bus
 * fault on that core while the display's power domain is off. It is kept
 * instead (the newest one; one it replaces is counted in panel_drops), and
 * the poll that first sees the panel running publishes it, so that a frame
 * finished before the panel is the first picture as soon as the panel runs.
 * Kept only for an M7 that is starting or up; otherwise it is counted and
 * dropped. Returns what link_ring_core_send_frame() returns, or false for a
 * frame kept or dropped here.
 */
bool m7_boot_core_send_frame(struct m7_boot *mb, const struct cluster_frame *f);

/*
 * The sender's "shown" (display_hw_seq_shown()): the kept frame's seq while
 * one is kept -- its buffer is not the sender's to draw into, it is about to
 * be the panel's; the older ones are -- and the link's otherwise
 * (link_ring_core_seq_shown()).
 */
uint32_t m7_boot_core_seq_shown(const struct m7_boot *mb);

/* ---- the cold-start timeline (<cluster/boot_timeline.h>) ------------------ */

/*
 * The A53's stamps of the page both cores write. The M7 firmware reads one
 * of them (APP_FRAME1: the rich UI has begun its first frame, so the M7
 * stops redrawing its layer while it waits) and whoever reads the page
 * afterwards reads all of them against the M7's own.
 *
 * The page is the A53's to set up, before it releases the M7: cleared, the
 * header and the stamps taken so far, the magic last. Stamps taken before
 * that (the image's entry is the first, long before the window is mapped)
 * are kept here and copied in. Each stage is stamped once, the first time
 * it is reached.
 */
struct m7_boot_tl {
	uint64_t a53[CLUSTER_BOOT_TIMELINE_SLOTS];
	volatile struct cluster_boot_timeline *page; /* NULL until attached */
};

/* Stamp `stage` with `counter` (the SoC's system counter) unless it has a
 * stamp. Any thread; before or after the attach. */
void m7_boot_tl_mark_at(struct m7_boot_tl *tl, enum cluster_tl_a53 stage, uint64_t counter);

/* Set the page up in `window` (the M7's non-cacheable window) for this boot.
 * Only while the M7 is in reset: it clears the M7's stamps too. */
void m7_boot_tl_attach(struct m7_boot_tl *tl, void *window, uint32_t cntfrq);

/*
 * The second-stage loader's own stamps, in the order it leaves them (its
 * src/main.c: entry, main, payload in memory, unpacked, jump, stored CRC
 * checked, decoded, zero ranges cleared), into the page's LOADER slots.
 */
#define M7_BOOT_TL_LOADER_STAMPS 8u
void m7_boot_tl_loader(struct m7_boot_tl *tl, const uint64_t t[M7_BOOT_TL_LOADER_STAMPS]);

/* For the log and `mcui stats`. */
const char *m7_boot_state_str(enum m7_boot_state s);
const char *m7_boot_reason_str(enum m7_boot_reason r);

/* CRC-32 (IEEE 802.3, zlib's) of `len` bytes; `crc` 0 to begin. */
uint32_t m7_boot_crc32(uint32_t crc, const uint8_t *data, size_t len);

#endif /* MCUI_M7_BOOT_CORE_H_ */

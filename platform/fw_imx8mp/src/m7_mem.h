/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The DDR map the M7 owns on the Verdin iMX8M Plus, shared with Linux.
 *
 * dts/mcui-imx8mp_hmp_overlay.dts reserves 0x8000_0000 + 64 MiB as the M7's
 * "m7_reserved" carveout, no-map, so Linux never maps it as System RAM and
 * /dev/mem may read it (that is how the framebuffer dumps get out).
 *
 * Cacheability is decided by src/m7_mpu.c, because the SoC's static MPU table
 * (zephyr/soc/nxp/imx/imx8m/m7/mpu_regions.c) leaves all of 0x8000_0000 up
 * non-cacheable except a 4 MiB code window:
 *
 *   0x8000_0000 +  2 MiB  ddr_code   Zephyr text/rodata          cacheable
 *   0x8020_0000 + 14 MiB  ddr_sys    data/bss/heap/stacks        cacheable
 *   0x8100_0000 +  4 KiB  status     struct m7_status/m7_control NON-cacheable
 *   0x8100_1000 + 16 KiB  ramlog     Zephyr console ring         NON-cacheable
 *   0x8100_5000 +  4 KiB  ring       frame ring                  NON-cacheable
 *   0x8100_6000 +  4 KiB  a53_fault  the A53's dying words        NON-cacheable
 *   0x8100_7000 +  4 KiB  (spare, inside the non-cacheable window)
 *   0x8100_8000 +  4 MiB  fb_safety  ARGB8888 safety overlay     cacheable
 *   0x8140_8000 +  4 MiB  fb_app     XRGB8888 rich-UI frame      cacheable
 *   0x8180_8000 +  4 MiB  fb_scanout[0]  XRGB8888, to the LCDIF  cacheable
 *   0x81C0_8000 +  4 MiB  fb_scanout[1]  XRGB8888, to the LCDIF  cacheable
 *   0x8200_8000 +  4 MiB  the A53's own frames, named in the      cacheable
 *   0x8240_8000 +  4 MiB  frame ring; the M7 blends into them
 *   0x8280_8000 +  4 MiB  (the A53 uses four: 0x8200_8000 ..
 *   0x82C0_8000 +  4 MiB   0x8300_7FFF)
 *   0x8300_8000 +  4 MiB  fb_bg  the background picture, XRGB8888,  cacheable
 *                         rendered ONCE at boot and only read after
 *                         that, by the A53 (frame_ring.h, the M7's page)
 *                                     (last byte 0x83FF_FFFF)
 *
 * The carveout is 64 MiB, not 32, because the A53 needs three buffers of its
 * own: it renders one while the M7 blends the safety layer into a second and
 * the LCDIF scans a third. Two would leave the GPU drawing into the picture on
 * the panel. The first of the three is fb_app's old slot, which the M7 no
 * longer paints into while an A53 is publishing.
 *
 * The status block, the log ring and the frame ring are non-cacheable so
 * Linux -- and, later, the A53 -- can read them at any moment without the M7
 * doing anything. The framebuffers are cacheable because Slint's software
 * renderer reads back every pixel it blends, and a non-cacheable read costs a
 * full DDR round trip; src/compose.c and src/display_m7.c flush them
 * explicitly once per frame instead.
 *
 * **Two scan-out buffers, not one.** The LCDIF reads one of them the whole
 * time it is scanning, so the compositor must write the other: a 1280x800
 * composite takes tens of milliseconds and the panel draws a frame every
 * 16.5 ms, so compositing into the buffer being scanned would tear every
 * frame. src/lcdif_m7.c flips between them at a frame boundary.
 *
 * The buffers moved when the second scan-out buffer was added -- four of them
 * at a 4 MiB stride no longer fit above 0x8110_0000 -- so nothing should
 * hard-code these addresses. The running firmware publishes all four in its
 * status block, and scripts/dump_fb.sh reads them from there.
 */
#ifndef MCUI_M7_MEM_H_
#define MCUI_M7_MEM_H_

#include <stdint.h>

/* The Verdin/Mallow DSI panel this port targets. */
#define M7_FB_W 1280
#define M7_FB_H 800
#define M7_FB_PIXELS ((uint32_t)M7_FB_W * M7_FB_H)
#define M7_FB_BYTES (M7_FB_PIXELS * 4u)

#define M7_STATUS_ADDR 0x81000000u
#define M7_RAMLOG_ADDR 0x81001000u
#define M7_RAMLOG_SIZE 0x4000u
#define M7_RING_ADDR 0x81005000u /* reserved for struct cluster_frame_ring */

/*
 * A page the A53 writes and this firmware never touches.
 *
 * When the A53 image dies, its fatal hook has one place to put the reason that
 * outlives it: this DDR is no-map, so the SoC reset that ends the run leaves
 * it intact, and route3_boot.sh dumps it on the next boot before anything
 * restarts. Without somewhere like this an A53 fault is a board that comes
 * back and says nothing -- the same hole the M7 had before boot_mark.
 *
 * Three properties, and all three are why it is HERE rather than anywhere
 * convenient:
 *
 *   - inside the M7's non-cacheable MPU window (M7_UNCACHED_BASE + SIZE), so
 *     neither core has to flush anything for the other to read it;
 *   - outside every buffer and structure this firmware touches, so the M7
 *     cannot corrupt a dying core's last words and needs no code to avoid it;
 *   - below fb_safety, in the 8 KiB the window had spare, so nothing moved.
 *
 * The M7 reserves the page. The CONTENTS are the A53 side's, defined in the
 * driver repository: reason, ESR, FAR, ELR, a stage note and the uptime,
 * written as plain stores at the first instruction of its fatal handler, with
 * the magic written LAST so a half-written record cannot be read as a whole
 * one. This firmware never reads any of it.
 *
 * The magic is recorded here only so that someone reading a dump knows what
 * to look for, and it is 0x4633_3541 because that is what the A53's recorder
 * actually writes -- verified against its implementation, not against a
 * message about it.
 *
 * It took two tries to get that right, which is worth leaving here. This
 * header first invented 'A53F'; the A53 side said in passing that it used
 * 'FLT1' and this was changed to match; then its implementation landed
 * writing 'A53F' after all. Nobody was careless -- two people were each
 * deferring to the other about a value only one of them writes. The rule that
 * settles it is that the side which WRITES a field owns it, and the record of
 * what it writes is its code rather than anything either of us said. A
 * constant here that disagrees is worse than no constant, because the dump
 * would be read against it and found empty.
 */
#define M7_A53_FAULT_ADDR 0x81006000u
#define M7_A53_FAULT_SIZE 0x1000u
#define M7_A53_FAULT_MAGIC 0x46333541u /* 'A53F': what the A53 writes, last */

/* Four buffers at a uniform stride, the first one just past the
 * non-cacheable window. M7_FB_STRIDE is the spacing, not the picture: a
 * 1280x800x4 frame is 0x3E8000 bytes, so each buffer has a little slack.
 */
#define M7_FB_STRIDE 0x400000u
#define M7_FB_SAFETY_ADDR 0x81008000u
#define M7_FB_APP_ADDR (M7_FB_SAFETY_ADDR + M7_FB_STRIDE)
#define M7_FB_SCANOUT0_ADDR (M7_FB_SAFETY_ADDR + 2u * M7_FB_STRIDE)
#define M7_FB_SCANOUT1_ADDR (M7_FB_SAFETY_ADDR + 3u * M7_FB_STRIDE)
/*
 * The A53's own frame buffers (the map above): four, one M7_FB_STRIDE apart,
 * from the first address above the M7's scan-out pair up to the background
 * picture. The producer renders into them and names them in the frame ring;
 * src/app_frame.c admits them by its window rule, not by these names.
 */
#define M7_FB_A53_ADDR (M7_FB_SAFETY_ADDR + 4u * M7_FB_STRIDE)
#define M7_FB_A53_COUNT 4u
/*
 * The background picture: above the A53's four frame buffers (which end at
 * 0x8300_8000), so neither side has to move anything. The A53 never names it
 * as a frame -- src/app_frame.c refuses one that overlaps it -- because the
 * M7 blends into every frame it is given, and this picture must stay as it
 * was rendered.
 */
#define M7_FB_BG_ADDR (M7_FB_SAFETY_ADDR + 8u * M7_FB_STRIDE)
#define M7_FB_BG ((uint32_t *)(uintptr_t)M7_FB_BG_ADDR)
/* Where the M7's page is: inside the ring's page (include/cluster/frame_ring.h). */
#define M7_PAGE_ADDR (M7_RING_ADDR + 0x800u)

/* MPU windows programmed by src/m7_mpu.c; see the map above. */
#define M7_CACHEABLE_BASE 0x80000000u
#define M7_CACHEABLE_SIZE 0x04000000u /* 64 MiB: the whole carveout */
#define M7_UNCACHED_BASE 0x81000000u
#define M7_UNCACHED_SIZE 0x00008000u /* 32 KiB: status + log ring + frame ring */

/*
 * The panel's frame period. The Verdin DSI panel runs at 60.57 Hz, measured as
 * the vblank wait in src/lcdif_m7.c (0..16500 us), so a frame is 16510 us.
 * Everything the M7 does in a tick has to fit inside one of these.
 */
#define M7_PANEL_PERIOD_US 16510u

/* 'SAF7' little-endian: the first word a reader from Linux checks. */
#define M7_STATUS_MAGIC 0x37464153u
#define M7_STATUS_VERSION 11u

/*
 * Written by the M7 only, read from Linux with
 * `sudo ./mmio_rd 0x81000000 <n>`. Every field is a 32-bit word so the reader
 * needs no struct packing rules; the layout is append-only.
 */
struct m7_status {
	uint32_t magic;         /* M7_STATUS_MAGIC once main() is running */
	uint32_t version;       /* M7_STATUS_VERSION */
	uint32_t heartbeat;     /* +1 every model tick: proves the M7 is alive */
	uint32_t uptime_ms;
	uint32_t safety_frame;  /* frames the safety layer has drawn */
	uint32_t render_us;     /* last Slint render, microseconds */
	uint32_t compose_us;    /* last composite, microseconds */
	uint32_t compose_px;    /* pixels the last composite wrote: blended or
				 * overwritten. Everything else is left alone. */
	uint32_t fb_safety;     /* the buffer addresses, so a reader does not */
	uint32_t fb_app;        /* have to hard-code this header */
	uint32_t fb_scanout0;
	uint32_t fb_scanout1;
	uint32_t fb_w;
	uint32_t fb_h;
	uint32_t ui_up;         /* 1 once the Slint safety layer initialised */
	uint32_t ui_err;        /* safety_ui_init() return code */
	uint32_t speed_x10;     /* a few model values, to show the model runs */
	uint32_t gear;
	uint32_t fuel_ml;
	/* --- the panel, from src/lcdif_m7.c (version 2) --- */
	uint32_t lcdif_flags;   /* M7_LCDIF_* below */
	uint32_t lcdif_w;       /* CTRLDESCL0_1 as the LCDIF reports it */
	uint32_t lcdif_h;
	uint32_t lcdif_pitch;   /* CTRLDESCL0_3, bytes per row */
	uint32_t lcdif_fb;      /* CTRLDESCL_LOW0_4 read back: what is scanning */
	uint32_t lcdif_prev_fb; /* the address the previous owner was scanning,
				 * latched the first time the M7 took over, so
				 * a restore can put it back */
	uint32_t lcdif_flips;   /* scan-out addresses latched by the hardware */
	uint32_t lcdif_wait_us; /* how long the last flip waited for vblank:
				 * 0..16500 us on a live 60.6 Hz panel, and the
				 * proof that it is vblanking at all */
	uint32_t lcdif_err;     /* last lcdif_m7_set_fb() return code */
	uint32_t pwm_cr;        /* PWM3 PWMCR: bit 0 is the backlight enable */
	/* --- the frame ring, from src/app_frame.c (version 3) --- */
	uint32_t ring_addr;     /* where the ring is, so no reader hard-codes it */
	uint32_t ring_flags;    /* M7_RING_* below */
	uint32_t ring_verdict;  /* enum app_frame_verdict: why this tick has, or
				 * has not, got a frame. The interesting field --
				 * "the A53 never attached", "it attached and
				 * died" and "it is publishing frames we refuse
				 * to read" all look the same on the panel. */
	uint32_t ring_beats;    /* a53_alive as the M7 last read it */
	uint32_t ring_produced; /* the producer's counter, likewise */
	uint32_t ring_seq;      /* seq of the last frame accepted */
	uint32_t ring_pa;       /* and the buffer that frame named */
	uint32_t ring_taken;    /* frames accepted since boot */
	uint32_t ring_rejected; /* frames refused: torn, geometry or address */
	uint32_t ring_shown;    /* seq the M7 last reported as on the panel */
	/* --- the 60 fps path, from src/main.c (version 4) --- */
	uint32_t scan_px;       /* pixels the coverage map says are worth
				 * looking at. The old compositor searched the
				 * layer's whole 614 400, which is what cost
				 * 15 ms a frame; this is what replaced it. */
	uint32_t dirty_rects;   /* rectangles the last render reported */
	uint32_t work_us;       /* model + render + composite, without the wait
				 * for vblank: what has to fit in a frame */
	uint32_t frame_us;      /* flip to flip, in microseconds: the period the
				 * firmware actually achieved */
	uint32_t fps_x100;      /* frames latched per second over the last
				 * second, times 100 */
	uint32_t missed;        /* panel frames the work did not fit into,
				 * counted from frame_us against
				 * M7_PANEL_PERIOD_US */
	uint32_t inplace;       /* frames blended straight into the buffer the
				 * A53 published, rather than copied first */
	/* --- which build this is, from src/main.c (version 5) --- */
	uint32_t build_id;      /* A different value for every build, generated
				 * at build time (cmake/build_id.cmake) into
				 * mcui_build_id.h and written beside the ELF
				 * as mcui_build_id.txt.
				 *
				 * It exists because copying a new ELF to the
				 * board and restarting the service does NOT
				 * mean the M7 is running it: route3_boot.sh
				 * takes an early exit when the M7 already owns
				 * the panel, and on 2026-09-22 that let an
				 * install report success while the old
				 * firmware kept running. A file hash proves
				 * what is on the disk; only this proves what
				 * is executing. scripts/install_route3.sh
				 * compares it against the sidecar. */
	/* --- where it stopped, from src/main.c (version 6) --- */
	uint32_t phase;         /* M7_PHASE_*: how far through a tick the M7
				 * got. Written to non-cacheable memory as it
				 * goes, so a firmware that stops leaves the
				 * last thing it was doing behind. On
				 * 2026-09-22 a 1280x800 image rendered one
				 * frame, flipped once and stopped with no
				 * fault printed and no per-tick log reached,
				 * and nothing in the block could say where. */
	uint32_t stack_free;    /* bytes of main's stack never used, from
				 * k_thread_stack_space_get(). Needs
				 * CONFIG_INIT_STACKS; 0 means it could not be
				 * read. A silent overflow is possible here --
				 * CONFIG_HW_STACK_PROTECTION cannot be turned
				 * on while src/m7_mpu.c owns the two MPU
				 * regions Zephyr would put its guard in -- so
				 * this is the only warning there is. */
	uint32_t fatal_count;   /* fatal errors seen; 0 means none, which is
				 * what tells a fault apart from a hang */
	uint32_t fatal_reason;  /* the k_fatal_error_reason */
	uint32_t fatal_pc;      /* and where, from the exception frame */
	uint32_t fatal_lr;
	uint32_t fatal_sp;
	/* The ARMv7-M fault status registers, which say WHICH fault it was.
	 * CFSR alone separates a stack overflow (MMFSR.MSTKERR / MUNSTKERR)
	 * from a bad pointer (BFSR.PRECISERR with BFAR valid) from a bad
	 * instruction (UFSR), and those are three different bugs.
	 */
	uint32_t fatal_cfsr;
	uint32_t fatal_hfsr;
	uint32_t fatal_mmfar;
	uint32_t fatal_bfar;
	/* --- did it even start? (version 8) --- */
	uint32_t latch_timeouts;/* flips the LCDIF never latched. The wait in
				 * lcdif_m7_set_fb() is bounded at 36 ms, two
				 * frames, and returns -ETIMEDOUT -- so a
				 * missed vblank has always been survivable.
				 * What it was not, until this counter, was
				 * COUNTED: lcdif_err holds only the last one
				 * and a single line is logged on the way into
				 * the failure. A display that latches nine
				 * flips in ten is a fault that looks like a
				 * slow panel. */
	uint32_t latch_max_us;  /* the longest that wait has ever taken. The
				 * bound is 36 000; a number creeping towards
				 * it is the warning before the timeouts
				 * start. */
	uint32_t boot_mark;     /* M7_BOOT_* bits, ORed as the image passes each
				 * point. On 2026-09-22 a build died before the
				 * Zephyr banner: an empty console ring and a
				 * status page still holding the PREVIOUS
				 * firmware's values, which between them said
				 * only "not running" and could not say how far
				 * it got. The banner is printed by the main
				 * thread, so everything before that -- the
				 * reset vector, bss, the MPU, the whole of
				 * PRE_KERNEL_1 -- is silent by construction.
				 * These bits are written straight to the
				 * uncached page with no driver, no console and
				 * no kernel service behind them, so they land
				 * even when nothing else works. status_init()
				 * preserves them across its memset. */
	/* --- the M7's page: vehicle state and background (version 10) --- */
	uint32_t page_addr;     /* struct cluster_m7_page, inside the ring's page */
	uint32_t bg_addr;       /* the background picture, 0 if none */
	uint32_t bg_state;      /* CLUSTER_BG_* as published */
	uint32_t bg_render_us;  /* what rendering it cost, once, at boot */
	uint32_t bg_checksum;   /* the word sum the A53 checks it against */
	uint32_t vehicle_gen;   /* the vehicle state's sequence number: moves
				 * by 2 per model snapshot (20 Hz), so a reader
				 * sees the M7 publishing without decoding it */
	/* --- the Slint layer's own distress (version 10) --- */
	uint32_t ui_errors;     /* messages the Slint crate logged: a panic is
				 * one, and a panic never returns -- the core
				 * then loops in the handler with `phase` stuck
				 * at render and no fault recorded */
	uint32_t ui_alloc_fail; /* UI heap allocations refused */
	uint32_t ui_alloc_size; /* the size of the last refused one */
	/* --- where the main thread is, sampled from a timer (version 10) --- */
	uint32_t sample_ticks;  /* +1 every 100 ms from a kernel timer: keeps
				 * moving while main is stuck, stops only if
				 * the whole core does */
	uint32_t sample_pc;     /* the PC the timer interrupted, from the
				 * thread's stacked frame: where main was */
	/* --- the display's touch, from src/touch_m7.c (version 11) --- */
	uint32_t touch_seq;     /* +1 per press and per release, written after
				 * the three below: a reader that sees it move
				 * reads them and has the state of that edge
				 * (supervisor/core/link_ring.c) */
	uint32_t touch_down;    /* 1 while a finger is on the screen (a release
				 * counts after TOUCH_RELEASE_MS without one) */
	int32_t touch_x;        /* where, as the controller reports it */
	int32_t touch_y;
};

/* The first version with the touch fields. */
#define M7_STATUS_WITH_TOUCH 11u

#define M7_BOOT_MPU_ENTER  0x00000001u /* reached m7_mpu_init() */
#define M7_BOOT_MPU_DONE   0x00000002u /* MPU regions set, caches on */
#define M7_BOOT_MAIN       0x00000004u /* main() is running */
#define M7_BOOT_UI         0x00000008u /* the Slint layer initialised */
#define M7_BOOT_LOOP       0x00000010u /* the frame loop has been entered */

/*
 * How far through a tick the firmware got. Ordered, so a reader can say "it
 * stopped in the composite" from one word.
 */
#define M7_PHASE_BOOT       0u
#define M7_PHASE_MODEL      1u  /* top of the loop, about to tick the model */
#define M7_PHASE_TICK      11u  /* the model tick returned */
#define M7_PHASE_SELECT     2u  /* the ring has been read */
#define M7_PHASE_RENDER     3u  /* in the Slint renderer */
#define M7_PHASE_COVER      4u  /* folding the dirty rectangles into the map */
#define M7_PHASE_BASE       5u  /* painting the stand-in underneath */
#define M7_PHASE_COMPOSE    6u  /* in the compositor */
#define M7_PHASE_FLUSH      7u  /* flushing what the display will read */
#define M7_PHASE_FLIP       8u  /* waiting for the LCDIF to latch */
#define M7_PHASE_ACCOUNT    9u  /* after the flip, counting the frame */
#define M7_PHASE_IDLE      10u  /* nothing to do this tick */

#define M7_RING_ATTACHED 0x1u /* magic, version and slot count all agree */
#define M7_RING_ALIVE 0x2u    /* the heartbeat has moved inside the timeout */
#define M7_RING_FRAME 0x4u    /* the last tick composited an A53 frame */
#define M7_RING_INPLACE 0x8u  /* ...and did it in the A53's own buffer */

#define M7_LCDIF_RUNNING 0x1u  /* layer enabled and DISP_ON, read from the
				  * hardware, not assumed */
#define M7_LCDIF_OWNED   0x2u  /* the M7 has flipped at least once */
#define M7_LCDIF_GEOM_OK 0x4u  /* its geometry is the one we composite for */

/*
 * Knobs Linux writes with `sudo ./mmio_rd 0x81000800 = <value>` so one
 * firmware image can produce every piece of evidence without a reload. The M7
 * writes the magic at boot and never writes the fields; a reader that sees the
 * magic knows the block is live and what the words mean.
 *
 * **Append only.** Scripts and runbooks address these by absolute address --
 * install_route3.sh and step4_takeover.sh write `takeover` at 0x8100_0820,
 * and README.md writes `app_alive` at 0x8100_0804. Inserting a field shifts
 * every one after it and the next board session writes the wrong knob, with
 * no error anywhere: the M7 would simply never take the panel. New fields go
 * at the end, and tests/app_frame pins the offsets that are written down.
 */
#define M7_CTRL_ADDR 0x81000800u
#define M7_CTRL_MAGIC 0x374C5443u /* 'CTL7' */

struct m7_control {
	uint32_t magic;        /* M7_CTRL_MAGIC, written by the M7 at boot */
	uint32_t app_alive;    /* 1 = pretend a rich UI is running: the safety
				* layer then draws transparent, as it will over
				* the A53's frame; 0 = it paints its own
				* background, the "application is gone" picture */
	uint32_t scene;        /* 0 = meter cluster, 1 = medical monitor */
	uint32_t demo;         /* 1 = run the built-in drive cycle */
	uint32_t compose_mode; /* 0 = base + overlay -> scan-out buffer, keeping
				*     fb_app intact, which is what the dumps
				*     compare;
				* 1 = copy fb_app into the scan-out buffer, then
				*     blend in place;
				* 2 = blend into the scan-out buffer alone,
				*     copying nothing. This is what the
				*     integrated system costs: the A53 has
				*     already filled that buffer, so the M7
				*     touches only the pixels the safety layer
				*     actually draws. */
	uint32_t freeze;       /* 1 = stop advancing the model, so a dump of the
				* buffers is one consistent frame. The M7 also
				* stops compositing and flipping, so whatever
				* the panel is scanning stays on screen. */
	uint32_t diag_flush;   /* 1 = also flush the overlay and the stand-in
				* frame, which nothing on the M7 needs (it
				* writes and reads both through the same
				* D-cache) but a dump from Linux does. Clear it
				* to see what the frame costs without the
				* diagnostic. The scan-out buffer is flushed
				* either way: the display reads that one. */
	uint32_t full_redraw;  /* 1 = repaint the whole safety layer every frame.
				* It used to have to be 1, because the overlay
				* is one buffer that is never cleared while
				* Slint was told it renders into swapped
				* buffers: its dirty-region history was then
				* one frame longer than this buffer's, and a
				* region drawn two frames ago kept its old
				* pixels. display_m7.c now tells Slint the
				* truth (RepaintBufferType::ReusedBuffer), so
				* the default is 0 and a dirty-region redraw is
				* both correct and much cheaper. Set it to 1 to
				* measure the two against each other. */
	uint32_t takeover;     /* 1 = drive the panel: point the LCDIF at the
				* M7's scan-out buffers and keep flipping.
				* 0 = touch no display register at all, which
				* is what the M7 must do while Linux's DRM
				* still owns the chain. Linux sets this once it
				* has let go; CONFIG_MCUI_M7_TAKEOVER_AT_BOOT
				* sets it from the first frame instead, which
				* is the arrangement docs/integration.md calls
				* route 3. */
	uint32_t backlight;    /* 1 = turn PWM3 on if it is off (a previous
				* owner's shutdown leaves a live picture behind
				* a dark backlight); 0 = never touch it */
	uint32_t standin;      /* What goes under the safety layer when there is
				* no usable A53 frame.
				* 1 (the default) = the moving gradient the M7
				*   paints itself, which is what makes the
				*   stand-alone demo legible and what the
				*   evidence dumps compare against.
				* 0 = black. This is the setting a shipped
				*   system wants: when the A53 is gone, the
				*   screen around the safety window must not
				*   keep showing something that looks like a
				*   running application. */
	/* --- appended after the block shipped; see the append-only rule --- */
	uint32_t inplace;      /* 1 (the default) = blend the safety layer
				* straight into the frame the A53 published and
				* point the LCDIF at that buffer. Nothing is
				* copied, so the frame costs what the layer
				* draws and not what the screen holds -- this
				* is what makes 60 fps reachable. 0 = the older
				* path through the M7's own scan-out buffers,
				* kept so the two can be measured against each
				* other on one image. Without a usable A53
				* frame the older path is the only one there
				* is, whatever this says. */
	uint32_t a53_session;  /* Written by an A53 that starts this core itself
				* (the direct image, route 3), before the start:
				* the session of the ring it publishes into
				* (frame_ring.h). The M7 reads it once at its
				* start and clears it, so a later start of this
				* core with no such A53 never finds a stale one.
				* status_init() leaves it alone. */
};

#define M7_CONTROL ((volatile struct m7_control *)(uintptr_t)M7_CTRL_ADDR)

#define M7_STATUS ((volatile struct m7_status *)(uintptr_t)M7_STATUS_ADDR)
#define M7_FB_SAFETY ((uint32_t *)(uintptr_t)M7_FB_SAFETY_ADDR)
#define M7_FB_APP ((uint32_t *)(uintptr_t)M7_FB_APP_ADDR)

/* The two scan-out buffers, by index: one is being scanned, the other is
 * being composited into. */
static inline uint32_t m7_fb_scanout_addr(unsigned int n)
{
	return (n & 1u) ? M7_FB_SCANOUT1_ADDR : M7_FB_SCANOUT0_ADDR;
}

static inline uint32_t *m7_fb_scanout(unsigned int n)
{
	return (uint32_t *)(uintptr_t)m7_fb_scanout_addr(n);
}

#endif /* MCUI_M7_MEM_H_ */

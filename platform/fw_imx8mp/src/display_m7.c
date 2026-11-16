/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Where the safety layer lands on the Verdin iMX8M Plus panel.
 *
 * The drawing itself is the same code as the AM62P R5F firmware:
 * platform/fw/src/display_slint.c owns the Slint runtime (heap, clock, log)
 * and platform/fw/rust builds ui/safety.slint with Slint's software renderer.
 * This file is compiled into the same image and only decides geometry.
 *
 * The safety layer is the whole panel. ui/safety.slint is built against the
 * 1280x800 layout (ui/1280x800/cluster-layout.slint, generated from the shared
 * include/cluster/ui_layout.h), which is the same layout the A53 producer builds
 * its rich UI against, so the two agree on where every element goes and the
 * layer needs no placing: its window is the framebuffer.
 *
 * It was not always so. Until the design was made panel-aware, safety.slint was
 * a fixed 1024x600 window centred in the 1280x800 framebuffer with a
 * transparent margin around it, which put the speed digits and the fuel bar
 * 128 pixels right and 100 pixels down of where a 1280x800 rich UI would want
 * them. The offset is gone rather than parametrised: an origin that is always
 * (0,0) is one fewer thing that can be wrong.
 *
 * One consequence: there is no margin any more, so the clear in
 * display_m7_init() is no longer what keeps one transparent. It is kept for a
 * smaller reason, spelled out there.
 */

#include <zephyr/kernel.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include "fw.h"
#include "m7_mem.h"
#include <cluster/ui_layout.h>
#include "compose.h"
#include "display_m7.h"
#include "frame_stats.h"
#include "layer_pick.h"
#include <errno.h>

/* platform/fw/src/display_slint.c does LOG_MODULE_DECLARE(fw_display). */
LOG_MODULE_REGISTER(fw_display, CONFIG_MCUI_FW_LOG_LEVEL);

#define SAFETY_W ((uint32_t)UI_W)
#define SAFETY_H ((uint32_t)UI_H)
#define SAFETY_X 0u
#define SAFETY_Y 0u

/*
 * The layout the Slint design was compiled against and the framebuffer this
 * file composites into have to be the same panel. They are chosen in two
 * different places -- CMakeLists.txt puts ui/1280x800 on the Slint include path
 * and defines CLUSTER_PANEL_1280X800 for this translation unit -- so the one
 * thing worth asserting is that they agree.
 */
BUILD_ASSERT(SAFETY_W == M7_FB_W && SAFETY_H == M7_FB_H,
	     "safety.slint was built for a different panel than M7_FB_W x M7_FB_H");

/*
 * Where in the layer there is anything to composite, kept up to date from
 * Slint's own dirty rectangles. It lives here rather than in main.c because
 * the layer's geometry lives here: the map's coordinates are the window's,
 * and only this file knows where that window sits in the framebuffer.
 *
 * MAX_DIRTY is the crate's own limit (rust/src/lib.rs). A render that produces
 * more comes back as one rectangle covering them all, which is a superset, so
 * the map is still right -- only less selective for that frame.
 */
#define MAX_DIRTY 16u

static uint32_t cover_mask[COMPOSE_COVER_WORDS(SAFETY_W, SAFETY_H)];
static struct compose_cover cover;
static uint32_t last_dirty_rects;

/*
 * Direct mode (display_m7_init(true)): the layer is drawn into the two M7
 * scan-out buffers in turn, and either of them can go on the panel as it is.
 * The layer is premultiplied ARGB over (0,0,0,0) (platform/fw/rust,
 * TargetPixel for Bgra8), so on the XRGB panel it reads as the layer over
 * black; while no application is alive it paints its own opaque background
 * anyway (ui/safety.slint). So with no A53 frame there is nothing to
 * composite: the buffer just drawn is flipped. With one, its covered pixels
 * are blended into the A53's frame as before. Slint repaints each buffer
 * with RepaintBufferType::SwappedBuffers, the union of the last two frames'
 * dirty regions.
 *
 * A buffer the LCDIF scans, or one a flip has named and not yet been seen to
 * latch, is never drawn into (display_m7_panel()); layer_pick() chooses.
 */
static bool direct;
static unsigned int cur;      /* the buffer holding the newest complete frame */
static uint32_t scan_pa;      /* what the LCDIF scans */
static uint32_t pending_pa;   /* a flip written but not seen to latch, or 0 */
/*
 * Direct: what each buffer holds, for RepaintBufferType::SwappedBuffers.
 * A partial render is right for a buffer that holds the frame before
 * (age 1: it repaints a superset) or the one before that (age 2, what
 * SwappedBuffers assumes). Anything older, never drawn, or the other
 * buffer under ReusedBuffer (render()), is drawn whole.
 */
static uint32_t renders;          /* renders so far */
static uint32_t drawn_at[2];      /* `renders` after each buffer's last render */
static bool needs_full[2];
/*
 * Direct mode with no application alive: the layer is flipped as it is and
 * nothing is composited, so the cover map is not kept up to date -- its full
 * rebuild reads the whole 4 MiB buffer, most of a repaint (2026-11-04: 64 ms
 * a full frame there). It is rebuilt whole at the first render with an
 * application again, which repaints the whole window anyway (its background
 * changes).
 */
static bool cover_stale;

static uint32_t *layer_buf(unsigned int n)
{
	return direct ? m7_fb_scanout(n) : M7_FB_SAFETY;
}

static uint32_t *safety_origin(void)
{
	return layer_buf(cur);
}

int display_m7_init(bool direct_mode)
{
	int rc;

	direct = direct_mode;
	cur = 0u;
	scan_pa = 0u;
	pending_pa = 0u;
	renders = 0u;
	drawn_at[0] = drawn_at[1] = 0u;
	needs_full[0] = needs_full[1] = direct;

	/*
	 * The layer is the whole buffer now and main.c renders the first frame
	 * with full = true, so every pixel is written before anything reads
	 * one. This clear is for the window between here and that first frame:
	 * the buffer is carveout memory and holds whatever the last thing to
	 * own it left, and compose_cover_init() below is handed it. Transparent
	 * is the only starting value that cannot put someone else's pixels on
	 * the panel.
	 */
	if (!direct) {
		memset(M7_FB_SAFETY, 0, M7_FB_BYTES);
		compose_flush(M7_FB_SAFETY, M7_FB_BYTES);
	}
	/* Direct: the first render into each buffer is full (needs_full), and
	 * a full render writes every pixel; the cover map below starts empty
	 * and nothing is composited before that first render. */

	rc = compose_cover_init(&cover, cover_mask, ARRAY_SIZE(cover_mask), SAFETY_W, SAFETY_H,
				M7_FB_W);
	if (rc != 0) {
		LOG_ERR("coverage map refused the layer geometry (%d)", rc);
		return rc;
	}

	rc = fw_display_slint_init(SAFETY_W, SAFETY_H);
	if (rc != 0) {
		LOG_ERR("safety layer init failed (%d)", rc);
		return rc;
	}
	/*
	 * One overlay buffer, kept between frames and never cleared -- so
	 * Slint must not carry the previous frame's dirty region into this
	 * one. Saying so is what makes a dirty-region redraw both correct and
	 * cheaper here; without it the firmware had to repaint the whole layer
	 * every frame (M7_CONTROL->full_redraw, src/m7_mem.h).
	 */
	fw_display_slint_reused_buffer(!direct);
	/* the route-3 cluster's own background is flat: the same without it */
	fw_display_slint_flat_background(true);
	/* The fuel gauge's segments and litres are this layer's, as they are
	 * the R5F's on the AM62P: the Supervisor's rich UI draws only the
	 * frame and the pump icon (supervisor/rich_ui/ui/cluster.slint,
	 * app-draws-fuel off). yakogl's route-3 example drew them itself. */
	fw_display_slint_app_draws_fuel(false);
	LOG_INF("safety layer %ux%u, %s", SAFETY_W, SAFETY_H,
		direct ? "drawn into the two scan-out buffers" : "one overlay buffer");
	return 0;
}

/*
 * Fold what the renderer just drew into the coverage map.
 *
 * Only the rectangles it reports can have changed, so only their segments are
 * recomputed. A renderer that cannot say (before the first frame, or after an
 * error) forces the full scan, which is correct and merely slow.
 */
/* Direct mode: the LCDIF reads DDR, so what the renderer wrote through the
 * D-cache goes out before the buffer can be flipped. */
static void flush_all(void)
{
	if (direct) {
		compose_flush(safety_origin(), M7_FB_BYTES);
	}
}

static void flush_rect(const struct compose_rect *r)
{
	if (!direct || r->w == 0u || r->h == 0u) {
		return;
	}
	if (r->x == 0u && r->w == M7_FB_W) {
		compose_flush(safety_origin() + (size_t)r->y * M7_FB_W,
			      (size_t)r->h * M7_FB_W * sizeof(uint32_t));
		return;
	}
	for (uint32_t y = r->y; y < r->y + r->h; y++) {
		compose_flush(safety_origin() + (size_t)y * M7_FB_W + r->x,
			      (size_t)r->w * sizeof(uint32_t));
	}
}

/* Direct mode without the cover map: only the flush of what was drawn. */
static void flush_drawn(bool full)
{
	uint32_t rects[MAX_DIRTY * 4u];
	int n = full ? -1 : fw_display_slint_dirty(rects, MAX_DIRTY);

	if (n < 0) {
		flush_all();
		last_dirty_rects = 0u;
		return;
	}
	if (n > (int)MAX_DIRTY) {
		n = (int)MAX_DIRTY;
	}
	last_dirty_rects = (uint32_t)n;
	for (int i = 0; i < n; i++) {
		const struct compose_rect r = {
			.x = rects[i * 4], .y = rects[i * 4 + 1],
			.w = rects[i * 4 + 2], .h = rects[i * 4 + 3],
		};

		flush_rect(&r);
	}
}

static void cover_after_render(bool full)
{
	uint32_t rects[MAX_DIRTY * 4u];
	int n;

	if (full) {
		compose_cover_all(&cover, safety_origin());
		last_dirty_rects = 0u;
		flush_all();
		return;
	}
	n = fw_display_slint_dirty(rects, MAX_DIRTY);
	if (n < 0) {
		compose_cover_all(&cover, safety_origin());
		last_dirty_rects = 0u;
		flush_all();
		return;
	}
	/*
	 * Clamped, though the crate already promises it: safety_ui_last_dirty()
	 * returns at most `max`, and `rects` is sized for exactly that. A
	 * promise across an FFI boundary is worth one compare here -- the cost
	 * of being wrong is a walk off the end of a stack array.
	 */
	if (n > (int)MAX_DIRTY) {
		n = (int)MAX_DIRTY;
	}
	last_dirty_rects = (uint32_t)n;
	for (int i = 0; i < n; i++) {
		const struct compose_rect r = {
			.x = rects[i * 4], .y = rects[i * 4 + 1],
			.w = rects[i * 4 + 2], .h = rects[i * 4 + 3],
		};

		compose_cover_rect(&cover, safety_origin(), &r);
		flush_rect(&r);
	}
}

int display_m7_render(struct plat *p, bool app_alive, bool full)
{
	const bool full_in = full;
	unsigned int target = cur;
	int drawn;

	if (direct) {
		const uint32_t pa_cur = m7_fb_scanout_addr(cur);

		/*
		 * With an application alive neither buffer is on the panel
		 * (its frames are) and the layer is read only by the composite:
		 * drawing into the same one again (age 1) is a partial render,
		 * where alternating would owe the other buffer a full one
		 * after every full render -- the 33 ms that held the first
		 * frames after a cold start's first (fb7, 2026-11-06: 51 ms
		 * between the first frame and the second, and the third).
		 */
		if (app_alive && renders != 0u && pa_cur != scan_pa && pa_cur != pending_pa) {
			target = cur;
		} else {
			target = layer_pick(cur, m7_fb_scanout_addr(0u), m7_fb_scanout_addr(1u),
					    scan_pa, pending_pa);
		}
		if (target > 1u) {
			return -EBUSY; /* both on the panel's side: flip again first */
		}
		const uint32_t age = renders + 1u - drawn_at[target];

		if (needs_full[target] || (age != 1u && age != 2u)) {
			full = true;
		}
		/*
		 * Tell Slint which: one buffer drawn again and again
		 * (ReusedBuffer) while an application is alive, two
		 * alternating (SwappedBuffers) while the layer is the panel's.
		 * As SwappedBuffers the render after a full one repaints the
		 * whole window again (the previous frame's dirty region is in
		 * this one's). The type changes only when the application
		 * comes or goes, a render that is whole anyway. Anything but
		 * the newest buffer under ReusedBuffer is drawn whole.
		 */
		if (app_alive && target != cur) {
			full = true;
		}
		fw_display_slint_reused_buffer(app_alive);
	}
	/* The layer's frame counter, while no application is alive: the down
	 * caption's dots move with it. Not with one: the footer's number then
	 * changes every frame, and Slint's dirty region (three rectangles)
	 * merged it with the speed read-out into boxes over half the panel --
	 * 9 % of the renders drawn ahead took over 8 ms, the worst 23 ms, and
	 * those frames missed their vblank (x36, 2026-11-05). */
	if (!app_alive) {
		p->safety_frame++;
	}
	const uint32_t tr_t0 = k_cycle_get_32();
	const uint32_t tr_flags = (full_in ? 1u : 0u) | (full ? 2u : 0u) | (app_alive ? 4u : 0u) |
				  (target == 1u ? 8u : 0u) | (cur == 1u ? 16u : 0u);

	drawn = fw_display_slint_render(p, layer_buf(target), M7_FB_W, full, app_alive);
	render_trace(tr_t0, k_cyc_to_us_floor32(k_cycle_get_32() - tr_t0), tr_flags,
		     drawn > 0 ? display_m7_dirty_rects() : 0u);
	if (drawn > 0) {
		cur = target;
		if (direct) {
			renders++;
			drawn_at[target] = renders;
			/* Not the other buffer after a full render: a full
			 * render is now an ordinary one with the whole window
			 * dirty (safety_ui_render), which Slint records, so the
			 * other buffer's next SwappedBuffers render repaints it
			 * whole by itself. Marking it here made every render of
			 * an M7 left alone full, the flag passing back and
			 * forth between the two (fb10, 2026-11-06: 45 of 45
			 * flips missed). */
			needs_full[target] = false;
		}
		if (direct && !app_alive) {
			cover_stale = true;
			flush_drawn(full);
		} else {
			cover_after_render(full || cover_stale);
			cover_stale = false;
		}
	}

	/*
	 * Nothing on the M7 needs this: the renderer writes the overlay and the
	 * compositor reads it, both through the same D-cache, so they are
	 * coherent with each other whatever the cache holds. It is here only so
	 * that a dump from Linux sees the frame that was just drawn, and it is
	 * charged to the render, so clearing M7_CONTROL->diag_flush shows what
	 * the render costs on its own. Only the rows the safety layer occupies
	 * are flushed; Slint never writes outside them.
	 */
	if (!direct && drawn > 0 && M7_CONTROL->diag_flush != 0u) {
		compose_flush(M7_FB_SAFETY, (size_t)SAFETY_H * M7_FB_W * sizeof(uint32_t));
	}
	return drawn;
}

void display_m7_extent(uint32_t *x, uint32_t *y, uint32_t *w, uint32_t *h)
{
	*x = SAFETY_X;
	*y = SAFETY_Y;
	*w = SAFETY_W;
	*h = SAFETY_H;
}

size_t display_m7_offset(void)
{
	return (size_t)SAFETY_Y * M7_FB_W + SAFETY_X;
}

const struct compose_cover *display_m7_cover(void)
{
	return &cover;
}

uint32_t display_m7_dirty_rects(void)
{
	return last_dirty_rects;
}

const uint32_t *display_m7_layer(void)
{
	return safety_origin();
}

uint32_t display_m7_layer_pa(void)
{
	return direct ? m7_fb_scanout_addr(cur) : M7_FB_SAFETY_ADDR;
}

bool display_m7_direct(void)
{
	return direct;
}

void display_m7_panel(uint32_t scanning, uint32_t pending)
{
	scan_pa = scanning;
	pending_pa = pending;
}

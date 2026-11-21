/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The composition engine's backend for the AM62P DSS (ce_am62p.h).
 *
 * Latches. The driver counts commits (am62p_dss_commit_count, read after a
 * commit's writes) and the commits the hardware has latched
 * (am62p_dss_latched_count, from the GO bit). A submission is latched when
 * the second reaches the first. The check runs at every vsync (the
 * driver's callback, in its interrupt), in poll_event, and at the end of a
 * commit, before the new submission replaces the pending one: a pending
 * submission the hardware latched while the new one was being written is
 * reported, as composition_engine.h asks, and is never counted as dropped
 * while it is on the panel.
 */

#include "ce_am62p.h"
#include "compositor.h"
#include <mcui/am62p_dss.h>
#include <zephyr/sys/util.h>
#include <errno.h>

static bool reached(uint32_t latched, uint32_t count)
{
	return (int32_t)(latched - count) >= 0;
}

/* Interrupts locked. A latch waits while the previous one is unreported: it
 * stays pending, and is found again at the next check (the hardware's count
 * does not go back).
 */
static void note_latch(struct ce_am62p *b)
{
	if (!b->latched && b->pending &&
	    reached(am62p_dss_latched_count(b->dss), b->pending_count)) {
		b->latched = true;
		b->latched_sub = b->pending_sub;
		b->pending = false;
	}
}

static void vsync_cb(const struct device *dev, void *user)
{
	struct ce_am62p *b = user;

	ARG_UNUSED(dev);
	b->vsyncs++;
	note_latch(b);
	k_sem_give(b->wake);
}

static int dss_format(uint32_t ce)
{
	switch (ce) {
	case CE_FORMAT_RGB565:
		return AM62P_DSS_FMT_RGB565;
	case CE_FORMAT_XRGB8888:
		return AM62P_DSS_FMT_XRGB8888;
	case CE_FORMAT_ARGB8888:
		return AM62P_DSS_FMT_ARGB8888;
	default:
		return -1;
	}
}

static void plane_caps(ce_plane_caps *p, uint32_t id, uint8_t kind, int32_t zpos, uint8_t blend)
{
	p->id = id;
	p->outputs = BIT(0);
	p->kind = kind;
	p->zpos_min = zpos;
	p->zpos_max = zpos;
	p->blend_modes = BIT(blend);
	p->transforms = BIT(CE_TRANSFORM_NORMAL);
	/* the driver programs a plane at the buffer's size from the top left */
	p->full_output_only = 1;
}

static void am62p_capabilities(void *ctx, ce_capabilities *out)
{
	struct ce_am62p *b = ctx;
	ce_plane_caps *app = &out->planes[0];
	ce_plane_caps *safety = &out->planes[1];

	out->outputs[0] = (ce_output_caps){.id = 0, .width = b->width, .height = b->height};
	out->output_count = 1;

	plane_caps(app, CE_AM62P_PLANE_APP, CE_PLANE_PRIMARY, 0, CE_BLEND_OPAQUE);
	app->formats[0] = (ce_format){.format = CE_FORMAT_RGB565};
	app->formats[1] = (ce_format){.format = CE_FORMAT_XRGB8888};
	app->formats[2] = (ce_format){.format = CE_FORMAT_ARGB8888};
	app->format_count = 3;

	plane_caps(safety, CE_AM62P_PLANE_SAFETY, CE_PLANE_OVERLAY, 1, CE_BLEND_PREMULTIPLIED);
	safety->formats[0] = (ce_format){.format = CE_FORMAT_ARGB8888};
	safety->format_count = 1;

	out->plane_count = 2;
	/* Writes before a latch ride on the pending GO: the newer values win. */
	out->replace_pending = 1;
}

/* The assignment's layer on plane `plane`, or NULL. */
static const ce_layer *layer_on(const ce_frame *frame, const ce_assignment *a, size_t n,
				uint32_t plane)
{
	for (size_t i = 0; i < n; i++) {
		if (a[i].plane == plane) {
			return &frame->layers[a[i].layer];
		}
	}
	return NULL;
}

static ce_status am62p_check(void *ctx, const ce_frame *frame, const ce_assignment *a,
			     size_t n)
{
	struct ce_am62p *b = ctx;
	const ce_layer *app = layer_on(frame, a, n, CE_AM62P_PLANE_APP);
	const ce_layer *safety = layer_on(frame, a, n, CE_AM62P_PLANE_SAFETY);

	/* The safety plane is never switched off: the driver has no call for it. */
	if (safety == NULL) {
		return CE_ERR_BACKEND_REJECTED;
	}
	const struct fw_comp_buffer *s = fw_comp_get(safety->buffer);

	if (s == NULL) {
		return CE_ERR_BACKEND_UNKNOWN_BUFFER;
	}
	/* Only the driver's two buffers: the one on the plane, or the other one,
	 * which a flip puts there.
	 */
	if (s->pa != b->safety_pa) {
		uint32_t w, h, stride;
		void *back = am62p_dss_safety_buffer(b->dss, &w, &h, &stride);

		if (s->pa != (uintptr_t)back) {
			return CE_ERR_BACKEND_REJECTED;
		}
	}
	if (app != NULL) {
		const struct fw_comp_buffer *f = fw_comp_get(app->buffer);

		if (f == NULL) {
			return CE_ERR_BACKEND_UNKNOWN_BUFFER;
		}
		if (f->pa == 0 || dss_format(f->format) < 0) {
			return CE_ERR_BACKEND_REJECTED;
		}
	}
	return CE_OK;
}

static ce_status am62p_commit(void *ctx, uint64_t submission, const ce_frame *frame,
			      const ce_assignment *a, size_t n)
{
	struct ce_am62p *b = ctx;
	ce_status rc = am62p_check(ctx, frame, a, n);

	if (rc != CE_OK) {
		return rc;
	}
	/* The engine takes every latch before it commits. An unreported one here
	 * would leave no room to report the pending submission's, should it latch
	 * during these writes: refuse before writing anything.
	 */
	unsigned int key = irq_lock();
	bool slot_full = b->latched;

	irq_unlock(key);
	if (slot_full) {
		return CE_ERR_BACKEND_BUSY;
	}
	const ce_layer *app = layer_on(frame, a, n, CE_AM62P_PLANE_APP);
	const ce_layer *safety = layer_on(frame, a, n, CE_AM62P_PLANE_SAFETY);

	if (app != NULL) {
		const struct fw_comp_buffer *f = fw_comp_get(app->buffer);
		const struct am62p_dss_plane_cfg cfg = {
			.seq = f->seq,
			.pa = f->pa,
			.width = f->width,
			.height = f->height,
			.stride_bytes = f->stride_bytes,
			.format = (uint32_t)dss_format(f->format),
		};

		/* A new application frame is committed, a buffer drawn again
		 * included: its frame number is what the A53 learns back. A frame
		 * that only redraws the safety layer leaves the plane alone, as
		 * before. One GO per frame: the plane is enabled only when off.
		 */
		if (!b->app_on || f->id != b->app_id || f->seq != b->app_seq) {
			if (am62p_dss_set_app_buffer(b->dss, &cfg) != 0) {
				return CE_ERR_BACKEND_REJECTED; /* refused before any write */
			}
			b->app_id = f->id;
			b->app_seq = f->seq;
		}
		if (!b->app_on) {
			(void)am62p_dss_enable_app_plane(b->dss, true);
			b->app_on = true;
		}
	} else if (b->app_on) {
		(void)am62p_dss_enable_app_plane(b->dss, false);
		b->app_on = false;
	}
	const struct fw_comp_buffer *s = fw_comp_get(safety->buffer);

	if (s->pa != b->safety_pa) {
		(void)am62p_dss_safety_flip(b->dss);
		b->safety_pa = s->pa;
	}
	key = irq_lock();

	/* The pending submission, if the hardware took it before these writes
	 * were complete, was on the panel: report it rather than replace it.
	 */
	note_latch(b);
	b->pending = true;
	b->pending_sub = submission;
	b->pending_count = am62p_dss_commit_count(b->dss);
	irq_unlock(key);
	return CE_OK;
}

static bool am62p_poll_event(void *ctx, ce_backend_event *out)
{
	struct ce_am62p *b = ctx;
	bool have;
	unsigned int key = irq_lock();

	/* the latch already noted first: it is the older one */
	note_latch(b);
	have = b->latched;
	if (have) {
		*out = (ce_backend_event){
			.submission = b->latched_sub, .output = 0, .kind = CE_BACKEND_LATCHED};
		b->latched = false;
		/* the pending submission may have latched behind it */
		note_latch(b);
	}
	irq_unlock(key);
	return have;
}

const ce_backend_ops ce_am62p_ops = {
	.capabilities = am62p_capabilities,
	.check = am62p_check,
	.commit = am62p_commit,
	.poll_event = am62p_poll_event,
};

int ce_am62p_init(struct ce_am62p *b, const struct device *dss, struct k_sem *wake)
{
	uint32_t stride;

	if (!device_is_ready(dss)) {
		return -ENODEV;
	}
	/* The safety plane already scans the driver's front buffer: a frame that
	 * names it needs no flip.
	 */
	*b = (struct ce_am62p){
		.dss = dss, .wake = wake, .safety_pa = (uintptr_t)am62p_dss_safety_front(dss)};
	(void)am62p_dss_safety_buffer(dss, &b->width, &b->height, &stride);
	/* the safety plane's blend mode, as its capabilities say (Slint's
	 * software renderer writes premultiplied pixels) */
	(void)am62p_dss_safety_premultiplied(dss, true);
	am62p_dss_set_vsync_callback(dss, vsync_cb, b);
	return 0;
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * TI AM62P DSS7 driver (register programming after Linux drivers/gpu/drm/tidss).
 * Compile-tested; first light on the Verdin AM62P is a Phase 2 activity.
 */

#define DT_DRV_COMPAT mcui_am62p_dss

#include <zephyr/kernel.h>
#include <zephyr/device.h>
#include <zephyr/drivers/display.h>
#include <zephyr/sys/sys_io.h>
#include <zephyr/sys/util.h>
#include <zephyr/cache.h>
#include <zephyr/logging/log.h>
#include <mcui/am62p_dss.h>
#include <mcui/display_calc.h>
#include <mcui/tisci_poll.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(am62p_dss, CONFIG_MCUI_DSS_LOG_LEVEL);

/* common region (AM65x/AM62x register map) */
#define DSS_SYSCONFIG              0x08
#define DSS_SYSCONFIG_SOFTRESET    BIT(1)
#define DSS_SYSSTATUS              0x20
#define DSS_SYSSTATUS_RESETDONE    BIT(0)
#define DISPC_IRQ_EOI              0x24
#define DISPC_IRQSTATUS            0x2c
#define DISPC_IRQENABLE_SET        0x30
#define DISPC_IRQENABLE_CLR        0x40
#define DISPC_VID_IRQENABLE(n)     (0x44 + (n) * 4)
#define DISPC_VID_IRQSTATUS(n)     (0x58 + (n) * 4)
#define DISPC_VP_IRQENABLE(n)      (0x70 + (n) * 4)
#define DISPC_VP_IRQSTATUS(n)      (0x7c + (n) * 4)
#define DISPC_GLOBAL_MFLAG_ATTR    0x90
#define DSS_CBA_CFG                0x9c
/* VP irq bits */
#define VP_IRQ_FRAME_DONE          BIT(0)
#define VP_IRQ_VSYNC               BIT(1)
#define VP_IRQ_SYNC_LOST           BIT(4)
#define VID_IRQ_FIFO_UNDERFLOW     BIT(0)

/* video pipeline (vid / vidl1) */
#define VID_ATTRIBUTES             0x20
#define VID_ATTR_PREMULT_ALPHA     BIT(28)
#define VID_ATTR_BUFPRELOAD        BIT(19)
#define VID_ATTR_VRESIZE           BIT(8)
#define VID_ATTR_HRESIZE           BIT(7)
#define VID_ATTR_FORMAT_MASK       GENMASK(6, 1)
#define VID_ATTR_ENABLE            BIT(0)
#define VID_BA_0                   0x28
#define VID_BA_1                   0x2c
#define VID_BUF_SIZE_STATUS        0x38
#define VID_BUF_THRESHOLD          0x3c
#define VID_GLOBAL_ALPHA           0x1fc
#define VID_MFLAG_THRESHOLD        0x208
#define VID_PICTURE_SIZE           0x20c
#define VID_PIXEL_INC              0x210
#define VID_PRELOAD                0x218
#define VID_ROW_INC                0x21c
#define VID_SIZE                   0x220
#define VID_BA_EXT_0               0x22c
#define VID_BA_EXT_1               0x230

/* overlay manager */
#define OVR_DEFAULT_COLOR          0x8
#define OVR_DEFAULT_COLOR2         0xc
#define OVR_ATTRIBUTES(l)          (0x20 + (l) * 4)
#define OVR_ATTR_POSY_MASK         GENMASK(30, 19)
#define OVR_ATTR_POSX_MASK         GENMASK(17, 6)
#define OVR_ATTR_CHANNELIN_MASK    GENMASK(4, 1)
#define OVR_ATTR_ENABLE            BIT(0)

/* video port */
#define VP_CONFIG                  0x0
#define VP_CONTROL                 0x4
#define VP_CONTROL_DATALINES_MASK  GENMASK(10, 8)
#define VP_CONTROL_GOBIT           BIT(5)
#define VP_CONTROL_ENABLE          BIT(0)
#define VP_POL_FREQ                0x4c
#define VP_SIZE_SCREEN             0x50
#define VP_TIMING_H                0x54
#define VP_TIMING_V                0x58

#define PLANE_VID   0  /* hw_id 0, full pipeline, layer 0 */
#define PLANE_VIDL  1  /* hw_id 1, lite pipeline, layer 1 */

/* Register bases. Filled with the physical addresses from the device tree;
 * on a core with an MMU (the A53) they are remapped to device mappings at
 * init, so they live outside the const config.
 */
struct dss_regs {
	mem_addr_t common;
	mem_addr_t vid[2];   /* [PLANE_VID] = vid, [PLANE_VIDL] = vidl1 */
	mem_addr_t ovr[2];
	mem_addr_t vp[2];
	size_t region_size;  /* every register region has the same size */
};

struct dss_config {
	struct dss_regs *regs;
	const struct device *tisci;
	uint32_t dev_id;
	const uint16_t *aux_dev_ids;   /* other TISCI devices the DSS needs on */
	size_t num_aux_dev_ids;
	uint8_t fck_clk_id;
	uint8_t vp_clk_id;
	uint8_t vp_clk_div;
	uint8_t vp_idx;      /* video port index 0/1 */
	struct video_mode mode;
	void (*irq_config)(const struct device *dev);
	bool has_irq;
};

struct dss_data {
	struct k_sem vsync;
	am62p_dss_vsync_cb_t vsync_cb;
	void *vsync_user;
	struct am62p_dss_stats stats;
	struct am62p_dss_plane_cfg app;
	bool app_enabled;
	bool output_enabled;
	uint32_t *safety_fb;      /* front (scanned out) */
	uint32_t *safety_back;    /* handed to the renderer */
	int64_t last_app_flip_ms; /* when the application plane last committed a GO */
	uint32_t app_seq_pending; /* seq committed to the shadow registers */
	uint32_t app_seq_shown;   /* seq the plane is scanning out (latched at a vsync) */
	bool app_commit_pending;
	bool app_enable_pending;  /* the plane's enable bits written, not yet latched */
	bool app_on_screen;       /* the latched state: the plane is enabled on the panel */
	bool safety_flip_pending; /* BA written, not yet latched at a vsync */
	/* Commits (am62p_dss_commit_count()): counted by vp_go() once the GO
	 * that carries the values is armed; go_latched takes go_count at each
	 * vsync that finds GO clear, i.e. every commit counted by then is on
	 * the panel.
	 */
	atomic_t go_count;
	atomic_t go_latched;
};

/* Safety layer framebuffer: ARGB8888, in DDR so the DSS can fetch it. */
#define SAFETY_W DT_INST_PROP(0, width)
#define SAFETY_H DT_INST_PROP(0, height)
/* Double-buffered: the renderer draws into the back buffer and flips at GO, so
 * the plane never scans a half-drawn frame.
 */
/* The two safety framebuffers dominate .bss (~2.4 MB each).  Marking them
 * __noinit keeps z_bss_zero from clearing ~4.8 MB of DDR at boot (that memset,
 * before caches are effective, cost ~3 s of the R5F start-up).  The driver
 * memsets them itself at init below, so skipping the boot-time zero is safe.
 */
static uint32_t safety_fb0[SAFETY_W * SAFETY_H] __noinit __aligned(64);
static uint32_t safety_fb1[SAFETY_W * SAFETY_H] __noinit __aligned(64);

static inline void wr(mem_addr_t base, uint32_t off, uint32_t v)
{
	sys_write32(v, base + off);
}

static inline uint32_t rd(mem_addr_t base, uint32_t off)
{
	return sys_read32(base + off);
}

static inline void fld(mem_addr_t base, uint32_t off, uint32_t mask, uint32_t val)
{
	uint32_t v = rd(base, off);

	v = (v & ~mask) | ((val << __builtin_ctz(mask)) & mask);
	wr(base, off, v);
}

static int wait_bit(mem_addr_t base, uint32_t off, uint32_t mask, bool set, uint32_t us)
{
	for (uint32_t t = 0; t < us; t += 10) {
		bool is_set = (rd(base, off) & mask) != 0;

		if (is_set == set) {
			return 0;
		}
		k_busy_wait(10);
	}
	return -ETIMEDOUT;
}

static int vp_go(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;
	mem_addr_t vp = cfg->regs->vp[cfg->vp_idx];

	if (!(rd(vp, VP_CONTROL) & VP_CONTROL_ENABLE)) {
		/* not running: registers apply directly at enable */
		atomic_set(&data->go_latched, atomic_inc(&data->go_count) + 1);
		return 0;
	}
	/* Shadow registers are latched at the vsync after GO is set.  Two writers
	 * (application frames every vsync, the safety layer at ~10 Hz) share one
	 * GO: if it is already pending, the values just written ride along with
	 * it; otherwise set it.  Never wait here -- waiting a frame per commit is
	 * what made both planes stutter.
	 */
	if (rd(vp, VP_CONTROL) & VP_CONTROL_GOBIT) {
		data->stats.go_waits++; /* "piggybacked" on a pending GO */
	} else {
		fld(vp, VP_CONTROL, VP_CONTROL_GOBIT, 1);
	}
	/* Counted only after GO is armed: a vsync between the writes and this
	 * point finds GO either clear (nothing latched, the count not taken
	 * yet) or still set; either way this commit is reported a frame late,
	 * never early.
	 */
	atomic_inc(&data->go_count);
	return 0;
}

static void plane_setup(const struct device *dev, int plane, const struct am62p_dss_plane_cfg *p,
			bool lite)
{
	const struct dss_config *cfg = dev->config;
	mem_addr_t v = cfg->regs->vid[plane];
	uint32_t cpp = (p->format == AM62P_DSS_FMT_RGB565) ? 2 : 4;
	uint32_t fb_width = p->stride_bytes / cpp;

	fld(v, VID_ATTRIBUTES, VID_ATTR_FORMAT_MASK, p->format);
	wr(v, VID_BA_0, (uint32_t)p->pa);
	wr(v, VID_BA_EXT_0, 0);
	wr(v, VID_BA_1, (uint32_t)p->pa);
	wr(v, VID_BA_EXT_1, 0);
	wr(v, VID_PICTURE_SIZE, ((p->height - 1) << 16) | (p->width - 1));
	wr(v, VID_PIXEL_INC, 1);
	/* pixinc(1 + (fb_width - width), cpp) = 1 + (fb_width - width) * cpp */
	wr(v, VID_ROW_INC, 1 + (fb_width - p->width) * cpp);
	if (!lite) {
		wr(v, VID_SIZE, ((p->height - 1) << 16) | (p->width - 1));
		fld(v, VID_ATTRIBUTES, VID_ATTR_HRESIZE, 0);
		fld(v, VID_ATTRIBUTES, VID_ATTR_VRESIZE, 0);
	}
	wr(v, VID_GLOBAL_ALPHA, 0xff);
	fld(v, VID_ATTRIBUTES, VID_ATTR_PREMULT_ALPHA, 0);
}

static void plane_enable(const struct device *dev, int plane, bool en)
{
	const struct dss_config *cfg = dev->config;

	fld(cfg->regs->vid[plane], VID_ATTRIBUTES, VID_ATTR_ENABLE, en ? 1 : 0);
}

static void ovr_set_layer(const struct device *dev, uint32_t layer, uint32_t hw_id, bool en)
{
	const struct dss_config *cfg = dev->config;
	mem_addr_t ovr = cfg->regs->ovr[cfg->vp_idx];

	fld(ovr, OVR_ATTRIBUTES(layer), OVR_ATTR_CHANNELIN_MASK, hw_id);
	fld(ovr, OVR_ATTRIBUTES(layer), OVR_ATTR_POSX_MASK, 0);
	fld(ovr, OVR_ATTRIBUTES(layer), OVR_ATTR_POSY_MASK, 0);
	fld(ovr, OVR_ATTRIBUTES(layer), OVR_ATTR_ENABLE, en ? 1 : 0);
}

static void planes_init(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;

	/* dispc_k3_plane_init: CBA priorities and MFLAG control */
	fld(cfg->regs->common, DSS_CBA_CFG, GENMASK(2, 0), 1);
	fld(cfg->regs->common, DSS_CBA_CFG, GENMASK(5, 3), 0);
	fld(cfg->regs->common, DISPC_GLOBAL_MFLAG_ATTR, GENMASK(1, 0), 2);
	fld(cfg->regs->common, DISPC_GLOBAL_MFLAG_ATTR, BIT(6), 0);
	for (int p = 0; p < 2; p++) {
		uint32_t size = rd(cfg->regs->vid[p], VID_BUF_SIZE_STATUS) & 0xFFFF;
		uint32_t thr_high = size - 1, thr_low = size / 2;
		uint32_t mflag_high = size * 2 / 3, mflag_low = size / 3;

		wr(cfg->regs->vid[p], VID_BUF_THRESHOLD, (thr_high << 16) | thr_low);
		wr(cfg->regs->vid[p], VID_MFLAG_THRESHOLD, (mflag_high << 16) | mflag_low);
		wr(cfg->regs->vid[p], VID_PRELOAD, thr_low);
		fld(cfg->regs->vid[p], VID_ATTRIBUTES, VID_ATTR_BUFPRELOAD, 0);
		LOG_DBG("plane %d fifo %u words", p, size);
	}
}

static void vp_setup(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	mem_addr_t vp = cfg->regs->vp[cfg->vp_idx];
	mem_addr_t ovr = cfg->regs->ovr[cfg->vp_idx];
	struct dss_vp_regs r;

	dss_vp_regs_from_mode(&cfg->mode, &r);
	fld(vp, VP_CONTROL, VP_CONTROL_DATALINES_MASK, 3); /* 24 data lines */
	wr(vp, VP_TIMING_H, r.timing_h);
	wr(vp, VP_TIMING_V, r.timing_v);
	wr(vp, VP_POL_FREQ, r.pol_freq);
	wr(vp, VP_SIZE_SCREEN, r.size_screen);
	wr(vp, VP_CONFIG, 0); /* no gamma, no CPR */
	wr(ovr, OVR_DEFAULT_COLOR, 0);   /* black */
	wr(ovr, OVR_DEFAULT_COLOR2, 0);
}

static void dss_isr(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;
	uint32_t main = rd(cfg->regs->common, DISPC_IRQSTATUS);

	if (main & BIT(cfg->vp_idx)) {
		uint32_t st = rd(cfg->regs->common, DISPC_VP_IRQSTATUS(cfg->vp_idx));

		wr(cfg->regs->common, DISPC_VP_IRQSTATUS(cfg->vp_idx), st);
		if (st & VP_IRQ_VSYNC) {
			data->stats.vsyncs++;
			/* GO is cleared by the hardware when the shadow registers were
			 * latched at this vsync: only then did the pending frame become
			 * the displayed one.  This is what the A53 uses to know which
			 * buffer it may draw into again.
			 */
			if (!(rd(cfg->regs->vp[cfg->vp_idx], VP_CONTROL) & VP_CONTROL_GOBIT)) {
				atomic_set(&data->go_latched, atomic_get(&data->go_count));
				if (data->app_commit_pending) {
					data->app_seq_shown = data->app_seq_pending;
					data->app_commit_pending = false;
				}
				if (data->app_enable_pending) {
					data->app_on_screen = data->app_enabled;
					data->app_enable_pending = false;
					if (data->app_on_screen && data->stats.first_app_latch_ms == 0U) {
						data->stats.first_app_latch_ms = k_uptime_get_32();
					}
				}
				if (data->safety_flip_pending &&
				    data->stats.first_safety_latch_ms == 0U) {
					data->stats.first_safety_latch_ms = k_uptime_get_32();
				}
				/* the safety back buffer is off screen again */
				data->safety_flip_pending = false;
			}
			k_sem_give(&data->vsync);
			if (data->vsync_cb) {
				data->vsync_cb(dev, data->vsync_user);
			}
		}
		if (st & VP_IRQ_SYNC_LOST) {
			data->stats.sync_lost++;
		}
	}
	for (int p = 0; p < 2; p++) {
		if (main & BIT(4 + p)) {
			uint32_t st = rd(cfg->regs->common, DISPC_VID_IRQSTATUS(p));

			wr(cfg->regs->common, DISPC_VID_IRQSTATUS(p), st);
			if (st & VID_IRQ_FIFO_UNDERFLOW) {
				data->stats.underflows++;
			}
		}
	}
	wr(cfg->regs->common, DISPC_IRQSTATUS, main);
	wr(cfg->regs->common, DISPC_IRQ_EOI, 0);
}

/* ---------------- public API ---------------- */

void *am62p_dss_safety_buffer(const struct device *dev, uint32_t *width, uint32_t *height,
			      uint32_t *stride_bytes)
{
	struct dss_data *data = dev->data;

	*width = SAFETY_W;
	*height = SAFETY_H;
	*stride_bytes = SAFETY_W * 4;
	return data->safety_back;
}

void *am62p_dss_safety_front(const struct device *dev)
{
	struct dss_data *data = dev->data;

	return data->safety_fb;
}

int am62p_dss_set_app_buffer(const struct device *dev, const struct am62p_dss_plane_cfg *cfg)
{
	struct dss_data *data = dev->data;

	if (cfg->width == 0 || cfg->height == 0 || cfg->pa == 0 ||
	    (cfg->format != AM62P_DSS_FMT_RGB565 && cfg->format != AM62P_DSS_FMT_ARGB8888 &&
	     cfg->format != AM62P_DSS_FMT_XRGB8888)) {
		return -EINVAL;
	}
	data->app = *cfg;
	/* Commit; if a vsync went by while we were writing, the latch may have
	 * taken a mix of old and new values, so write once more (idempotent).
	 */
	for (int attempt = 0; attempt < 2; attempt++) {
		uint32_t v0 = data->stats.vsyncs;

		/* mark pending before the GO so the vsync ISR cannot see a latched GO
		 * without knowing what it latched
		 */
		data->app_seq_pending = cfg->seq;
		data->app_commit_pending = true;
		plane_setup(dev, PLANE_VID, cfg, false);
		(void)vp_go(dev);
		if (data->stats.vsyncs == v0) {
			break;
		}
	}
	data->stats.app_frames++;
	data->last_app_flip_ms = k_uptime_get();
	return 0;
}

int am62p_dss_enable_app_plane(const struct device *dev, bool enable)
{
	struct dss_data *data = dev->data;

	if (enable && data->app.pa == 0) {
		return -ENODATA;
	}
	/* As set_app_buffer: if a vsync went by while the two enable bits were
	 * written, the latch may have taken one of them, so write once more.
	 * app_on_screen follows the latch (the vsync ISR), never the request:
	 * it is what tells the safety layer that a picture is under it.
	 */
	for (int attempt = 0; attempt < 2; attempt++) {
		uint32_t v0 = data->stats.vsyncs;

		data->app_on_screen = false;
		data->app_enabled = enable;
		data->app_enable_pending = true;
		plane_enable(dev, PLANE_VID, enable);
		ovr_set_layer(dev, 0, PLANE_VID, enable);
		(void)vp_go(dev);
		if (data->stats.vsyncs == v0) {
			break;
		}
	}
	data->stats.app_plane_enabled = enable;
	return 0;
}

bool am62p_dss_app_plane_on_screen(const struct device *dev)
{
	struct dss_data *data = dev->data;

	return data->app_on_screen;
}

int am62p_dss_safety_premultiplied(const struct device *dev, bool on)
{
	const struct dss_config *cfg = dev->config;

	/* The DSS multiplies the plane's colour by its alpha before blending
	 * unless the plane is flagged premultiplied; a renderer that writes
	 * premultiplied pixels (Slint's software renderer) needs the flag or its
	 * antialiased edges are darkened twice. */
	fld(cfg->regs->vid[PLANE_VIDL], VID_ATTRIBUTES, VID_ATTR_PREMULT_ALPHA, on ? 1 : 0);
	return 0;
}

int am62p_dss_safety_flip(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;
	mem_addr_t v = cfg->regs->vid[PLANE_VIDL];
	uint32_t *next = data->safety_back;

	/* The address is latched at the vsync after a GO.  vp_go() never waits: if
	 * the application already armed GO this frame we ride on it, otherwise we
	 * arm it ourselves -- either way exactly one latch covers this write, and
	 * the vsync ISR clears safety_flip_pending when it happens.  Until then the
	 * old front buffer is still being scanned out and must not be drawn into
	 * (am62p_dss_safety_back_free()).
	 */
	for (int attempt = 0; attempt < 2; attempt++) {
		uint32_t v0 = data->stats.vsyncs;

		data->safety_flip_pending = true;
		wr(v, VID_BA_0, (uint32_t)(uintptr_t)next);
		wr(v, VID_BA_1, (uint32_t)(uintptr_t)next);
		(void)vp_go(dev);
		if (data->stats.vsyncs == v0) {
			break;
		}
	}
	data->safety_back = data->safety_fb;
	data->safety_fb = next;
	data->stats.safety_flips++;
	return 0;
}

bool am62p_dss_safety_back_free(const struct device *dev)
{
	struct dss_data *data = dev->data;

	return !data->safety_flip_pending;
}

int am62p_dss_output_enable(const struct device *dev, bool enable)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;
	mem_addr_t vp = cfg->regs->vp[cfg->vp_idx];

	fld(vp, VP_CONTROL, VP_CONTROL_ENABLE, enable ? 1 : 0);
	data->output_enabled = enable;
	return 0;
}

uint32_t am62p_dss_commit_count(const struct device *dev)
{
	struct dss_data *data = dev->data;

	return (uint32_t)atomic_get(&data->go_count);
}

uint32_t am62p_dss_latched_count(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;
	/* The count first: one taken after GO was found clear could include a
	 * commit armed in between, which has not latched.
	 */
	uint32_t count = (uint32_t)atomic_get(&data->go_count);

	/* GO clear now: every commit counted before this read has latched,
	 * whether or not the vsync interrupt has run yet.
	 */
	if (!(rd(cfg->regs->vp[cfg->vp_idx], VP_CONTROL) & VP_CONTROL_GOBIT)) {
		return count;
	}
	return (uint32_t)atomic_get(&data->go_latched);
}

uint32_t am62p_dss_app_seq_shown(const struct device *dev)
{
	struct dss_data *data = dev->data;

	return data->app_seq_shown;
}

void am62p_dss_set_vsync_callback(const struct device *dev, am62p_dss_vsync_cb_t cb, void *user)
{
	struct dss_data *data = dev->data;
	unsigned int key = irq_lock();

	data->vsync_user = user;
	data->vsync_cb = cb;
	irq_unlock(key);
}

int am62p_dss_wait_vsync(const struct device *dev, k_timeout_t timeout)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;

	if (cfg->has_irq) {
		return k_sem_take(&data->vsync, timeout);
	}
	/* polling fallback */
	int64_t end = k_uptime_get() + k_ticks_to_ms_ceil64(timeout.ticks);

	while (k_uptime_get() < end) {
		uint32_t st = rd(cfg->regs->common, DISPC_VP_IRQSTATUS(cfg->vp_idx));

		if (st & VP_IRQ_VSYNC) {
			wr(cfg->regs->common, DISPC_VP_IRQSTATUS(cfg->vp_idx), st);
			data->stats.vsyncs++;
			return 0;
		}
		k_sleep(K_MSEC(1));
	}
	return -EAGAIN;
}

void am62p_dss_get_stats(const struct device *dev, struct am62p_dss_stats *out)
{
	struct dss_data *data = dev->data;

	*out = data->stats;
}

/* ---------------- Zephyr display API (safety layer) ---------------- */

static int dss_write(const struct device *dev, const uint16_t x, const uint16_t y,
		     const struct display_buffer_descriptor *desc, const void *buf)
{
	struct dss_data *data = dev->data;
	const uint32_t *src = buf;

	if (x + desc->width > SAFETY_W || y + desc->height > SAFETY_H) {
		return -EINVAL;
	}
	for (uint32_t row = 0; row < desc->height; row++) {
		memcpy(&data->safety_fb[(y + row) * SAFETY_W + x], src + row * desc->pitch,
		       desc->width * 4);
	}
	sys_cache_data_flush_range(data->safety_fb, sizeof(safety_fb0));
	return 0;
}

static int dss_blanking_off(const struct device *dev)
{
	return am62p_dss_output_enable(dev, true);
}

static int dss_blanking_on(const struct device *dev)
{
	return am62p_dss_output_enable(dev, false);
}

static void dss_get_capabilities(const struct device *dev, struct display_capabilities *caps)
{
	ARG_UNUSED(dev);
	memset(caps, 0, sizeof(*caps));
	caps->x_resolution = SAFETY_W;
	caps->y_resolution = SAFETY_H;
	caps->supported_pixel_formats = PIXEL_FORMAT_ARGB_8888;
	caps->current_pixel_format = PIXEL_FORMAT_ARGB_8888;
	caps->current_orientation = DISPLAY_ORIENTATION_NORMAL;
}

static int dss_set_pixel_format(const struct device *dev, const enum display_pixel_format pf)
{
	ARG_UNUSED(dev);
	return pf == PIXEL_FORMAT_ARGB_8888 ? 0 : -ENOTSUP;
}

static DEVICE_API(display, dss_api) = {
	.blanking_on = dss_blanking_on,
	.blanking_off = dss_blanking_off,
	.write = dss_write,
	.get_capabilities = dss_get_capabilities,
	.set_pixel_format = dss_set_pixel_format,
};

/* ---------------- init ---------------- */

static int dss_power_and_clocks(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	int rc;

	if (cfg->tisci == NULL) {
		LOG_WRN("no TISCI: assuming DSS already powered and clocked");
		return 0;
	}
	if (!device_is_ready(cfg->tisci)) {
		return -ENODEV;
	}
	rc = mcui_tisci_device_ensure_on(cfg->tisci, cfg->dev_id);
	if (rc) {
		LOG_ERR("TISCI: device %u on failed (%d)", cfg->dev_id, rc);
		return rc;
	}
	for (size_t i = 0; i < cfg->num_aux_dev_ids; i++) {
		rc = mcui_tisci_device_ensure_on(cfg->tisci, cfg->aux_dev_ids[i]);
		if (rc) {
			LOG_ERR("TISCI: device %u on failed (%d)", cfg->aux_dev_ids[i], rc);
			return rc;
		}
	}
	uint64_t target = (uint64_t)cfg->mode.pixel_clock_hz * cfg->vp_clk_div;

	rc = mcui_tisci_clock_set_freq(cfg->tisci, cfg->dev_id, cfg->vp_clk_id,
					 target - target / 20, target, target + target / 20);
	if (rc) {
		/* Another host (Linux) may own the clock: accept it if it already runs
		 * within 5 % of what we need.
		 */
		uint64_t cur = 0;

		if (mcui_tisci_clock_get_freq(cfg->tisci, cfg->dev_id, cfg->vp_clk_id, &cur) == 0 &&
		    cur >= target - target / 20 && cur <= target + target / 20) {
			LOG_WRN("TISCI: clock %u.%u not settable (%d), already at %llu Hz",
				cfg->dev_id, cfg->vp_clk_id, rc, (unsigned long long)cur);
		} else {
			LOG_ERR("TISCI: clock %u.%u -> %llu Hz failed (%d)", cfg->dev_id,
				cfg->vp_clk_id, (unsigned long long)target, rc);
			return rc;
		}
	}
	(void)mcui_tisci_clock_set_state(cfg->tisci, cfg->dev_id, cfg->fck_clk_id, true);
	(void)mcui_tisci_clock_set_state(cfg->tisci, cfg->dev_id, cfg->vp_clk_id, true);
	uint64_t actual = 0;

	if (mcui_tisci_clock_get_freq(cfg->tisci, cfg->dev_id, cfg->vp_clk_id, &actual) == 0) {
		LOG_INF("VP clock source %llu Hz (pixel clock %llu Hz)", (unsigned long long)actual,
			(unsigned long long)(actual / cfg->vp_clk_div));
	}
	return 0;
}

static mem_addr_t map_io(mem_addr_t phys, size_t size)
{
#ifdef CONFIG_MMU
	mm_reg_t va;

	device_map(&va, phys, size, K_MEM_CACHE_NONE);
	return va;
#else
	ARG_UNUSED(size);
	return phys;
#endif
}

static int dss_init(const struct device *dev)
{
	const struct dss_config *cfg = dev->config;
	struct dss_data *data = dev->data;
	struct dss_regs *r = cfg->regs;
	int rc;

	r->common = map_io(r->common, r->region_size);
	for (int i = 0; i < 2; i++) {
		r->vid[i] = map_io(r->vid[i], r->region_size);
		r->ovr[i] = map_io(r->ovr[i], r->region_size);
		r->vp[i] = map_io(r->vp[i], r->region_size);
	}
	k_sem_init(&data->vsync, 0, 1);
	data->safety_fb = safety_fb0;
	data->safety_back = safety_fb1;
	memset(safety_fb0, 0, sizeof(safety_fb0));
	memset(safety_fb1, 0, sizeof(safety_fb1));
	/* Both buffers are scanned out from DDR: the zeroes must leave the CPU
	 * cache, or whatever the previous OS left at these addresses shows. */
	sys_cache_data_flush_range(safety_fb0, sizeof(safety_fb0));
	sys_cache_data_flush_range(safety_fb1, sizeof(safety_fb1));

	rc = dss_power_and_clocks(dev);
	if (rc) {
		return rc;
	}
	if (wait_bit(cfg->regs->common, DSS_SYSSTATUS, DSS_SYSSTATUS_RESETDONE, true, 5000)) {
		LOG_ERR("DSS not out of reset (SYSSTATUS 0x%08x)", rd(cfg->regs->common, DSS_SYSSTATUS));
		return -EIO;
	}
	fld(cfg->regs->common, DSS_SYSCONFIG, DSS_SYSCONFIG_SOFTRESET, 1);
	if (wait_bit(cfg->regs->common, DSS_SYSSTATUS, DSS_SYSSTATUS_RESETDONE, true, 5000)) {
		LOG_ERR("soft reset did not complete");
		return -EIO;
	}
	LOG_INF("DSS rev 0x%08x at 0x%lx", rd(cfg->regs->common, 0x4), (unsigned long)cfg->regs->common);

	planes_init(dev);
	vp_setup(dev);

	/* safety layer: vidl1 on top (layer 1), always enabled */
	struct am62p_dss_plane_cfg safety = {
		.pa = (uintptr_t)safety_fb0, .width = SAFETY_W, .height = SAFETY_H,
		.stride_bytes = SAFETY_W * 4, .format = AM62P_DSS_FMT_ARGB8888,
	};

	plane_setup(dev, PLANE_VIDL, &safety, true);
	plane_enable(dev, PLANE_VIDL, true);
	ovr_set_layer(dev, 1, PLANE_VIDL, true);
	/* application plane below (layer 0), disabled until the A53 hands over a buffer */
	ovr_set_layer(dev, 0, PLANE_VID, false);
	plane_enable(dev, PLANE_VID, false);

	if (cfg->has_irq) {
		wr(cfg->regs->common, DISPC_VP_IRQSTATUS(cfg->vp_idx), 0xFFFFFFFF);
		wr(cfg->regs->common, DISPC_VP_IRQENABLE(cfg->vp_idx), VP_IRQ_VSYNC | VP_IRQ_SYNC_LOST);
		for (int p = 0; p < 2; p++) {
			wr(cfg->regs->common, DISPC_VID_IRQSTATUS(p), 0xFFFFFFFF);
			wr(cfg->regs->common, DISPC_VID_IRQENABLE(p), VID_IRQ_FIFO_UNDERFLOW);
		}
		wr(cfg->regs->common, DISPC_IRQENABLE_SET, BIT(cfg->vp_idx) | BIT(4) | BIT(5));
		cfg->irq_config(dev);
	}
	LOG_INF("DSS ready: VP%u %ux%u @ %u Hz, safety layer ARGB8888 at %p", cfg->vp_idx + 1,
		cfg->mode.hactive, cfg->mode.vactive, cfg->mode.pixel_clock_hz, (void *)safety_fb0);
	return 0;
}

#define DSS_IRQ_CONFIG(inst)                                                                       \
	static void dss_irq_config_##inst(const struct device *dev)                                \
	{                                                                                          \
		IF_ENABLED(DT_INST_IRQ_HAS_IDX(inst, 0), (                                         \
			IRQ_CONNECT(DT_INST_IRQN(inst), DT_INST_IRQ(inst, priority), dss_isr,      \
				    DEVICE_DT_INST_GET(inst), DT_INST_IRQ(inst, flags));                                  \
			irq_enable(DT_INST_IRQN(inst));))                                          \
		ARG_UNUSED(dev);                                                                   \
	}

#define DSS_DEFINE(inst)                                                                           \
	DSS_IRQ_CONFIG(inst)                                                                       \
	static struct dss_regs dss_regs_##inst = {                                                 \
		.common = DT_INST_REG_ADDR_BY_NAME(inst, common),                                  \
		.vid = {DT_INST_REG_ADDR_BY_NAME(inst, vid), DT_INST_REG_ADDR_BY_NAME(inst, vidl1)}, \
		.ovr = {DT_INST_REG_ADDR_BY_NAME(inst, ovr1), DT_INST_REG_ADDR_BY_NAME(inst, ovr2)}, \
		.vp = {DT_INST_REG_ADDR_BY_NAME(inst, vp1), DT_INST_REG_ADDR_BY_NAME(inst, vp2)},   \
		.region_size = DT_INST_REG_SIZE_BY_NAME(inst, common),                             \
	};                                                                                         \
	static const uint16_t dss_aux_##inst[] = DT_INST_PROP_OR(inst, tisci_aux_device_ids, {}); \
	static const struct dss_config dss_cfg_##inst = {                                          \
		.regs = &dss_regs_##inst,                                                          \
		.tisci = DEVICE_DT_GET_OR_NULL(DT_INST_PHANDLE(inst, tisci)),                      \
		.dev_id = DT_INST_PROP(inst, tisci_device_id),                                     \
		.aux_dev_ids = dss_aux_##inst,                                                     \
		.num_aux_dev_ids = ARRAY_SIZE(dss_aux_##inst),                                     \
		.fck_clk_id = DT_INST_PROP(inst, tisci_fck_clk_id),                                \
		.vp_clk_id = DT_INST_PROP(inst, tisci_vp_clk_id),                                  \
		.vp_clk_div = DT_INST_PROP(inst, vp_clk_div),                                      \
		.vp_idx = DT_INST_PROP(inst, video_port) - 1,                                      \
		.mode = {                                                                          \
			.pixel_clock_hz = DT_INST_PROP(inst, pixel_clock_hz),                      \
			.hactive = DT_INST_PROP(inst, width),                                      \
			.hfp = DT_INST_PROP(inst, hfront_porch),                                   \
			.hsync = DT_INST_PROP(inst, hsync_len),                                    \
			.hbp = DT_INST_PROP(inst, hback_porch),                                    \
			.vactive = DT_INST_PROP(inst, height),                                     \
			.vfp = DT_INST_PROP(inst, vfront_porch),                                   \
			.vsync = DT_INST_PROP(inst, vsync_len),                                    \
			.vbp = DT_INST_PROP(inst, vback_porch),                                    \
			.hsync_active_low = DT_INST_PROP(inst, hsync_active_low),                  \
			.vsync_active_low = DT_INST_PROP(inst, vsync_active_low),                  \
			.de_active_low = DT_INST_PROP(inst, de_active_low),                        \
			.pixclk_negedge = DT_INST_PROP(inst, pixclk_negedge),                      \
		},                                                                                 \
		.irq_config = dss_irq_config_##inst,                                               \
		.has_irq = DT_INST_IRQ_HAS_IDX(inst, 0),                                           \
	};                                                                                         \
	static struct dss_data dss_data_##inst;                                                    \
	DEVICE_DT_INST_DEFINE(inst, dss_init, NULL, &dss_data_##inst, &dss_cfg_##inst, POST_KERNEL, \
			      CONFIG_MCUI_DSS_AM62P_INIT_PRIORITY, &dss_api);

DT_INST_FOREACH_STATUS_OKAY(DSS_DEFINE)

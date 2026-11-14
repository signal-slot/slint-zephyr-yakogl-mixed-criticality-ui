/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * GPU Service: per-app contexts, command validation, fault isolation.
 *
 * The command set (MCUI_GPU_OP_*) is the interface the app sees.  This
 * file contains the reference backend that executes it on the CPU into the
 * app's own surface. With a GPU driver and YakoGL in the build
 * (CONFIG_MCUI_GPU_GL, gpu_gl.c) the same commands are drawn by the GPU instead,
 * with the same validation, context ownership and destroy-on-fault
 * semantics.
 */

#include "supervisor.h"
#include <zephyr/logging/log.h>
#include <zephyr/init.h>
#include <errno.h>

LOG_MODULE_REGISTER(gpu, CONFIG_MCUI_LOG_LEVEL);

#define GPU_MAX_CTX 4

static uint32_t total_ctx;

#ifdef MCUI_GPU_GL
/* GPU frames run on one worker thread, never on the app's thread:
 *  - YakoGL has a single current context, so every slot's work is
 *    serialised on this thread;
 *  - the app thread only waits, so stopping the app (k_thread_abort) cannot
 *    cut a frame off inside the driver's submit path; a frame in flight
 *    runs to its end and the slot is reset on the same thread afterwards;
 *  - the driver's stack use does not have to fit the syscall's privileged
 *    stack (CONFIG_PRIVILEGED_STACK_SIZE).
 */
K_THREAD_STACK_DEFINE(gpu_wq_stack, CONFIG_MCUI_GPU_WORKER_STACK_SIZE);
static struct k_work_q gpu_wq;

struct gpu_job {
	struct k_work work;
	struct k_sem lock;   /* one job per slot at a time (an app has several threads) */
	struct app_slot *s;
	const struct cluster_gpu_cmd *cmds;
	uint32_t n;
	int rc;
	bool reset;          /* release the slot's GL state instead of drawing */
};
static struct gpu_job gpu_jobs[MCUI_MAX_APPS];

static void gpu_job_fn(struct k_work *w)
{
	struct gpu_job *j = CONTAINER_OF(w, struct gpu_job, work);

	if (j->reset) {
		gpu_gl_slot_reset(j->s);
		j->rc = 0;
	} else {
		j->rc = gpu_gl_exec(j->s, j->cmds, j->n);
	}
}

/* Run one job for a slot and wait for it. The lock is a semaphore, not a
 * mutex: an app thread aborted while waiting must not leave it owned. */
static int gpu_job_run(struct app_slot *s, const struct cluster_gpu_cmd *cmds, uint32_t n,
		       bool reset)
{
	struct gpu_job *j = &gpu_jobs[s->index];
	struct k_work_sync sync;

	k_sem_take(&j->lock, K_FOREVER);
	j->s = s;
	j->cmds = cmds;
	j->n = n;
	j->reset = reset;
	j->rc = -EIO;
	k_work_submit_to_queue(&gpu_wq, &j->work);
	k_work_flush(&j->work, &sync);
	int rc = j->rc;

	k_sem_give(&j->lock);
	return rc;
}

static int gpu_wq_init(void)
{
	static const struct k_work_queue_config cfg = { .name = "gpu" };

	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		k_work_init(&gpu_jobs[i].work, gpu_job_fn);
		k_sem_init(&gpu_jobs[i].lock, 1, 1);
	}
	k_work_queue_start(&gpu_wq, gpu_wq_stack, K_THREAD_STACK_SIZEOF(gpu_wq_stack),
			   CONFIG_MCUI_GPU_WORKER_PRIORITY, &cfg);
	return 0;
}
SYS_INIT(gpu_wq_init, APPLICATION, 50);
#endif

int gpu_ctx_create(struct app_slot *s)
{
	uint32_t limit = MIN(s->manifest.gpu_max_contexts, GPU_MAX_CTX);

	for (uint32_t i = 0; i < limit; i++) {
		if (!(s->gpu_ctx_mask & BIT(i))) {
			s->gpu_ctx_mask |= BIT(i);
			total_ctx++;
			LOG_DBG("slot %d: gpu ctx %u created", s->index, i);
			return (int)i;
		}
	}
	return -ENOSPC;
}

int gpu_ctx_destroy(struct app_slot *s, uint32_t ctx)
{
	if (ctx >= GPU_MAX_CTX || !(s->gpu_ctx_mask & BIT(ctx))) {
		return -ENOENT;
	}
	s->gpu_ctx_mask &= ~BIT(ctx);
	total_ctx--;
	return 0;
}

void gpu_ctx_destroy_all(struct app_slot *s)
{
	uint32_t n = POPCOUNT(s->gpu_ctx_mask);

	if (n) {
		LOG_INF("slot %d: destroying %u gpu context(s), abandoning queued work", s->index, n);
	}
	total_ctx -= n;
	s->gpu_ctx_mask = 0;
#ifdef MCUI_GPU_GL
	/* after the frame in flight, if any; the slot's threads are gone, so
	 * an aborted waiter cannot hold the lock (reset below in case it did) */
	k_sem_reset(&gpu_jobs[s->index].lock);
	k_sem_give(&gpu_jobs[s->index].lock);
	(void)gpu_job_run(s, NULL, 0, true);
#endif
}

static inline void px(uint16_t *fb, int w, int h, int x, int y, uint16_t c)
{
	if (x >= 0 && y >= 0 && x < w && y < h) {
		fb[y * w + x] = c;
	}
}

/* integer sin/cos in 1/1024 units via a 91-entry quarter table */
static int isin(int deg)
{
	static const int16_t q[91] = {
		0, 18, 36, 54, 71, 89, 107, 125, 143, 160, 178, 195, 213, 230, 248, 265, 282, 299,
		316, 333, 350, 367, 384, 400, 416, 433, 449, 465, 481, 496, 512, 527, 543, 558, 573,
		587, 602, 616, 630, 644, 658, 672, 685, 698, 711, 724, 737, 749, 761, 773, 784, 796,
		807, 818, 828, 839, 849, 859, 868, 878, 887, 896, 904, 912, 920, 928, 935, 943, 949,
		956, 962, 968, 974, 979, 984, 989, 994, 998, 1002, 1005, 1008, 1011, 1014, 1016,
		1018, 1020, 1022, 1023, 1023, 1024, 1024};
	deg %= 360;
	if (deg < 0) {
		deg += 360;
	}
	if (deg <= 90) {
		return q[deg];
	}
	if (deg <= 180) {
		return q[180 - deg];
	}
	if (deg <= 270) {
		return -q[deg - 180];
	}
	return -q[360 - deg];
}

/* quarter-degree resolution with linear interpolation, 1/1024 units */
static int isin_q(int qdeg)
{
	int d = qdeg >> 2, f = qdeg & 3;

	return isin(d) + ((isin(d + 1) - isin(d)) * f) / 4;
}

static int icos_q(int qdeg)
{
	return isin_q(qdeg + 360);
}

/* CPU reference rasteriser; kept compiled next to the GPU backend as its spec. */
static int __unused gpu_exec(struct app_slot *s, const struct cluster_gpu_cmd *c)
{
	uint16_t *fb = s->surface;
	int w = PLAT_DISPLAY_W;
	int h = (int)MIN(PLAT_DISPLAY_H, s->surface_size / (PLAT_DISPLAY_W * 2));

	switch (c->op) {
	case CLUSTER_GPU_OP_CLEAR:
		for (int i = 0; i < w * h; i++) {
			fb[i] = (uint16_t)c->a[0];
		}
		return 0;
	case CLUSTER_GPU_OP_FILL_RECT:
		if (c->a[2] < 0 || c->a[3] < 0 || c->a[2] > w || c->a[3] > h) {
			return -EINVAL;
		}
		for (int y = c->a[1]; y < c->a[1] + c->a[3]; y++) {
			for (int x = c->a[0]; x < c->a[0] + c->a[2]; x++) {
				px(fb, w, h, x, y, (uint16_t)c->a[4]);
			}
		}
		return 0;
	case CLUSTER_GPU_OP_LINE: {
		int x0 = c->a[0], y0 = c->a[1], x1 = c->a[2], y1 = c->a[3];
		int dx = x1 > x0 ? x1 - x0 : x0 - x1, dy = y1 > y0 ? y1 - y0 : y0 - y1;

		if (dx > w || dy > h) {
			return -EINVAL;
		}
		int sx = x0 < x1 ? 1 : -1, sy = y0 < y1 ? 1 : -1, err = dx - dy;

		for (int g = 0; g < w + h; g++) {
			px(fb, w, h, x0, y0, (uint16_t)c->a[4]);
			if (x0 == x1 && y0 == y1) {
				break;
			}
			int e2 = 2 * err;

			if (e2 > -dy) {
				err -= dy;
				x0 += sx;
			}
			if (e2 < dx) {
				err += dx;
				y0 += sy;
			}
		}
		return 0;
	}
	case CLUSTER_GPU_OP_GRADIENT_V: {
		int y0 = c->a[0], hh = c->a[1];

		if (hh <= 0 || hh > h) {
			return -EINVAL;
		}
		uint16_t t = (uint16_t)c->a[2], b = (uint16_t)c->a[3];

		for (int y = 0; y < hh; y++) {
			int r = ((t >> 11) * (hh - y) + (b >> 11) * y) / hh;
			int g = (((t >> 5) & 0x3F) * (hh - y) + ((b >> 5) & 0x3F) * y) / hh;
			int bl = ((t & 0x1F) * (hh - y) + (b & 0x1F) * y) / hh;
			uint16_t col = (uint16_t)((r << 11) | (g << 5) | bl);

			for (int x = 0; x < w; x++) {
				px(fb, w, h, x, y0 + y, col);
			}
		}
		return 0;
	}
	case CLUSTER_GPU_OP_ARC: {
		int cx = c->a[0], cy = c->a[1], r = c->a[2];

		if (r <= 0 || r > w) {
			return -EINVAL;
		}
		int a0 = c->a[3], a1 = c->a[4];

		if (a1 < a0) {
			a1 += 360;
		}
		if (a1 - a0 > 360) {
			return -EINVAL;
		}
		for (int a = a0 * 4; a <= a1 * 4; a++) {
			for (int rr = r - 4; rr <= r; rr++) {
				px(fb, w, h, cx + (rr * icos_q(a)) / 1024, cy + (rr * isin_q(a)) / 1024,
				   (uint16_t)c->a[5]);
			}
		}
		return 0;
	}
	default:
		return -EINVAL;
	}
}

int gpu_submit(struct app_slot *s, uint32_t ctx, const struct cluster_gpu_cmd *cmds, uint32_t n)
{
	if (ctx >= GPU_MAX_CTX || !(s->gpu_ctx_mask & BIT(ctx))) {
		s->gpu_rejected++;
		return -ENOENT;
	}
	if (s->surface_size == 0) {
		return -ENODEV;
	}
	/* Validate the whole batch before executing any of it. */
	for (uint32_t i = 0; i < n; i++) {
		if (cmds[i].op < CLUSTER_GPU_OP_CLEAR || cmds[i].op > CLUSTER_GPU_OP_ARC) {
			s->gpu_rejected++;
			return -EINVAL;
		}
	}
#ifdef MCUI_GPU_GL
	{
		int rc = gpu_job_run(s, cmds, n, false);

		if (rc != 0) {
			s->gpu_rejected++;
			return rc;
		}
	}
#else
	for (uint32_t i = 0; i < n; i++) {
		int rc = gpu_exec(s, &cmds[i]);

		if (rc != 0) {
			s->gpu_rejected++;
			return rc;
		}
	}
#endif
	s->gpu_submits++;
	return 0;
}

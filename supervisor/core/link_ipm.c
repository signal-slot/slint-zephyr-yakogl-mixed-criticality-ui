/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform link, hardware backend: mailbox doorbell + shared-memory rings
 * to the MCU R5F Platform Firmware.  Compile-tested; the mailbox cluster,
 * interrupt and shared-memory carve-out are still to be confirmed on
 * hardware.
 */

#include "supervisor.h"
#include <mcui/shm_link.h>
#include <mcui/am62p_dss.h>
#if defined(CONFIG_MCUI_LINK_DOORBELL_MBOX)
#include <zephyr/drivers/mbox.h>
#else
#include <zephyr/drivers/ipm.h>
#endif
#include <zephyr/kernel/mm.h>
#include <zephyr/logging/log.h>
#include <string.h>

LOG_MODULE_REGISTER(plat_link, CONFIG_MCUI_LOG_LEVEL);

/* The R5F on the other end of this link programs cluster_frame.format into
 * the AM62P DSS unchanged: the codes the senders use must be the DSS's. */
BUILD_ASSERT(CLUSTER_FRAME_FMT_RGB565 == AM62P_DSS_FMT_RGB565 &&
	     CLUSTER_FRAME_FMT_ARGB8888 == AM62P_DSS_FMT_ARGB8888 &&
	     CLUSTER_FRAME_FMT_XRGB8888 == AM62P_DSS_FMT_XRGB8888,
	     "frame format codes are not the AM62P DSS's");

#define SHM_BASE DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_shm))
#define SHM_SIZE DT_REG_SIZE(DT_CHOSEN(zephyr_ipc_shm))

#if defined(CONFIG_MCUI_LINK_DOORBELL_MBOX)
/* the doorbell without data (MCUI_LINK_DOORBELL_MBOX) */
#define LINK_MBOX_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(mcui_link_mbox)
static const struct mbox_dt_spec bell_tx = MBOX_DT_SPEC_GET(LINK_MBOX_NODE, tx);
static const struct mbox_dt_spec bell_rx = MBOX_DT_SPEC_GET(LINK_MBOX_NODE, rx);
#else
static const struct device *ipm = DEVICE_DT_GET(DT_CHOSEN(zephyr_ipc));
#endif
static struct shm_ring *tx_ring; /* a53 -> r5f */
static struct shm_ring *rx_ring; /* r5f -> a53 */
static struct cluster_snapshot latest;
static struct k_spinlock snap_lock;
#define ECG_RING 16
static struct cluster_ecg_block ecg_ring[ECG_RING];
static uint32_t ecg_seq_head;
static struct k_work rx_work;
/* the ring is single-producer: heartbeat (main), frames (compositor) and app
 * status (runtime) must not push concurrently
 */
static struct k_spinlock tx_lock;
static uint32_t push_failures, kick_failures;

static bool link_push(uint16_t type, const void *payload, size_t len)
{
	k_spinlock_key_t key = k_spin_lock(&tx_lock);
	bool ok = shm_ring_push(tx_ring, type, payload, len);

	k_spin_unlock(&tx_lock, key);
	if (!ok) {
		push_failures++;
	}
	return ok;
}
static uint32_t last_input_gen;

static void rx_work_fn(struct k_work *w)
{
	static struct shm_msg m;

	ARG_UNUSED(w);
	while (shm_ring_pop(rx_ring, &m)) {
		switch (m.hdr.type) {
		case CLUSTER_IPC_SNAPSHOT: {
			if (m.hdr.len != sizeof(struct cluster_snapshot)) {
				break;
			}
			k_spinlock_key_t key = k_spin_lock(&snap_lock);

			memcpy(&latest, m.payload, sizeof(latest));
			k_spin_unlock(&snap_lock, key);
			app_post_event_all(CLUSTER_EV_SENSOR);
			if (latest.input_gen != last_input_gen) {
				last_input_gen = latest.input_gen;
				app_runtime_input_changed(last_input_gen);
			}
			break;
		}
		case CLUSTER_IPC_ECG_BLOCK: {
			if (m.hdr.len != sizeof(struct cluster_ecg_block)) {
				break;
			}
			k_spinlock_key_t key = k_spin_lock(&snap_lock);

			memcpy(&ecg_ring[ecg_seq_head % ECG_RING], m.payload, sizeof(ecg_ring[0]));
			ecg_seq_head++;
			k_spin_unlock(&snap_lock, key);
			app_post_event_all(CLUSTER_EV_ECG);
			break;
		}
		case CLUSTER_IPC_VSYNC:
			if (m.hdr.len == sizeof(struct cluster_vsync)) {
				display_vsync_notify(((const struct cluster_vsync *)m.payload)->app_seq_shown);
			}
			break;
		case CLUSTER_IPC_TOUCH: {
			if (m.hdr.len != sizeof(struct cluster_touch)) {
				break;
			}
			const struct cluster_touch *t = (const struct cluster_touch *)m.payload;

			display_push_touch((int)t->type, t->x, t->y);
			break;
		}
		default:
			LOG_WRN("unknown message type %u", m.hdr.type);
		}
	}
}

#if defined(CONFIG_MCUI_LINK_DOORBELL_MBOX)
static void mbox_cb(const struct device *dev, mbox_channel_id_t channel, void *user_data,
		    struct mbox_msg *data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(user_data);
	ARG_UNUSED(data);
	k_work_submit(&rx_work);
}

static void kick(void)
{
	/* no data: a doorbell still pending is as good as a new one */
	if (mbox_send_dt(&bell_tx, NULL) != 0) {
		kick_failures++;
	}
}
#else
static void ipm_cb(const struct device *dev, void *user_data, uint32_t id, volatile void *data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(id);
	ARG_UNUSED(data);
	k_work_submit(&rx_work);
}

static void kick(void)
{
	if (ipm_send(ipm, 0, 0, NULL, 0) != 0) {
		kick_failures++;
	}
}
#endif

void platform_link_send_heartbeat(uint32_t counter, uint32_t sup_state)
{
	struct cluster_heartbeat hb = {
		.counter = counter, .supervisor_state = sup_state, .uptime_ms = k_uptime_get(),
	};

	if (link_push(CLUSTER_IPC_HEARTBEAT, &hb, sizeof(hb))) {
		kick();
	}
}

void platform_link_send_app_status(const struct cluster_app_status *st)
{
	if (link_push(CLUSTER_IPC_APP_STATUS, st, sizeof(*st))) {
		kick();
	}
}

void platform_link_send_frame(const struct cluster_frame *f)
{
	if (link_push(CLUSTER_IPC_FRAME, f, sizeof(*f))) {
		kick();
	}
}

/* Operator override of the R5F's physical inputs (the shell's `plat` command
 * on the real board): the R5F applies it on its next model tick. */
void platform_link_send_inputs(const struct plat_inputs *in)
{
	if (link_push(CLUSTER_IPC_INPUTS, in, sizeof(*in))) {
		kick();
	}
}

void platform_link_get_snapshot(struct cluster_snapshot *out)
{
	k_spinlock_key_t key = k_spin_lock(&snap_lock);

	*out = latest;
	k_spin_unlock(&snap_lock, key);
}

int platform_link_ecg_read(uint32_t *cursor, struct cluster_ecg_block *out)
{
	k_spinlock_key_t key = k_spin_lock(&snap_lock);

	if (*cursor >= ecg_seq_head) {
		k_spin_unlock(&snap_lock, key);
		return 0;
	}
	if (ecg_seq_head - *cursor > ECG_RING) {
		*cursor = ecg_seq_head - ECG_RING;
	}
	*out = ecg_ring[*cursor % ECG_RING];
	(*cursor)++;
	k_spin_unlock(&snap_lock, key);
	return 1;
}

int platform_link_init(void)
{
#if defined(CONFIG_MCUI_LIBC_FAST_MEM)
	uint8_t *base = NULL;

	/*
	 * The rings are memory (DDR both cores see), copied into and out of
	 * with memcpy (shm_link.h). With the C library's fast memcpy
	 * (CONFIG_MCUI_LIBC_FAST_MEM) they are mapped Normal non-cacheable,
	 * as the R5F's DDR image is mapped in r5_boot.c and the M7's window in
	 * link_ring.c: neither core flushes for the other, and an access need
	 * not be aligned. Mapped as Device memory an unaligned access is an
	 * alignment fault, and the fast memcpy reads and writes that way: 16
	 * bytes at the end of a 20-byte payload, for one.
	 *
	 * NOT RUN ON THE BOARD: this mapping has never run on an AM62P, which
	 * is why the option is off there by default (core/Kconfig).
	 */
	k_mem_map_phys_bare(&base, SHM_BASE, SHM_SIZE, K_MEM_ARM_NORMAL_NC | K_MEM_PERM_RW);
	if (base == NULL) {
		LOG_ERR("the shared memory 0x%lx+0x%lx did not map (KERNEL_VM_SIZE?)",
			(unsigned long)SHM_BASE, (unsigned long)SHM_SIZE);
		return -ENOMEM;
	}
#else
	uint8_t *base;

	/*
	 * Device memory, as the board has run it. The routines the link picks
	 * without CONFIG_MCUI_LIBC_FAST_MEM only ever make aligned accesses to
	 * the destination, which this mapping requires.
	 */
	device_map((mm_reg_t *)&base, SHM_BASE, SHM_SIZE, K_MEM_CACHE_NONE);
#endif
	tx_ring = (struct shm_ring *)(base + SHM_A53_TO_R5F_OFFSET);
	rx_ring = (struct shm_ring *)(base + SHM_R5F_TO_A53_OFFSET);
	shm_ring_init(tx_ring);
	/* What the other core queued before this image started is not for it:
	 * this core restarts beside the running safety core (the Verdin iMX95's
	 * A55 logical machine). While this core was down that ring filled, and
	 * a full ring gets no push and so no doorbell: left as found, nothing
	 * was ever received again (2026-11-30: no vsync, no snapshot after the
	 * restart, the rich UI stood at its first frames). Only the consumer
	 * moves the tail. */
	if (shm_ring_ready(rx_ring)) {
		rx_ring->tail = rx_ring->head;
	}
	k_work_init(&rx_work, rx_work_fn);
#if defined(CONFIG_MCUI_LINK_DOORBELL_MBOX)
	if (!device_is_ready(bell_rx.dev) || !device_is_ready(bell_tx.dev)) {
		LOG_ERR("link mailbox not ready");
		return -ENODEV;
	}
	int ret = mbox_register_callback_dt(&bell_rx, mbox_cb, NULL);

	if (ret == 0) {
		ret = mbox_set_enabled_dt(&bell_rx, true);
	}
	if (ret != 0) {
		LOG_ERR("link mailbox: %d", ret);
		return ret;
	}
#else
	if (!device_is_ready(ipm)) {
		LOG_ERR("IPM device not ready");
		return -ENODEV;
	}
	ipm_register_callback(ipm, ipm_cb, NULL);
	ipm_set_enabled(ipm, 1);
#endif
	LOG_INF("platform link: mailbox + shared memory at 0x%lx (%s)", (unsigned long)SHM_BASE,
		shm_ring_ready(rx_ring) ? "R5F ring ready" : "waiting for R5F");
	return 0;
}

#if defined(CONFIG_MCUI_RICH_UI_SLINT) && defined(CONFIG_YAKOGL_GPU_MALI)
/* The rich UI's scan-out buffers on the Mali (the Verdin iMX95): yakogl's
 * Mali back end renders only into its own carve-out, so they are cut from
 * the carve-out's window memory (CONFIG_YAKOGL_MALI_WINDOW_BYTES), which is
 * physically contiguous and inside this image's memory: the M7's display
 * controller reads it there (the System Manager's configuration lets the
 * M7's domain read this image's memory, docs/imx95-m7-display.md).
 * yakogl's src/osal/zephyr_mali_board.h; callable before eglInitialize. */
int osal_zephyr_mali_window_mem(uintptr_t *phys, void **cpu, size_t *bytes);

#define FRAME_BYTES ((size_t)PLAT_DISPLAY_W * PLAT_DISPLAY_H * 4)
BUILD_ASSERT(CONFIG_YAKOGL_MALI_WINDOW_BYTES >= PLATFORM_LINK_FRAME_BUFS * FRAME_BYTES,
	     "CONFIG_YAKOGL_MALI_WINDOW_BYTES holds the rich UI's scan-out buffers");

int platform_link_frame_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max)
{
	unsigned int n = MIN(max, (unsigned int)PLATFORM_LINK_FRAME_BUFS);
	uintptr_t phys = 0;
	void *cpu = NULL;
	size_t bytes = 0;
	int rc;

	if (width != PLAT_DISPLAY_W || height != PLAT_DISPLAY_H) {
		return -EINVAL;
	}
	rc = osal_zephyr_mali_window_mem(&phys, &cpu, &bytes);
	if (rc == 0 && bytes < PLATFORM_LINK_FRAME_BUFS * FRAME_BYTES) {
		rc = -ENOMEM;
	}
	if (rc != 0) {
		LOG_ERR("no window memory for the scan-out buffers: %d (%zu bytes)", rc, bytes);
		return rc;
	}
	LOG_INF("scan-out: %u buffers of %zu bytes at 0x%lx (the Mali window memory)", n,
		FRAME_BYTES, (unsigned long)phys);
	for (unsigned int i = 0; i < n; i++) {
		pa[i] = phys + (uint64_t)i * FRAME_BYTES;
	}
	return (int)n;
}
#elif defined(CONFIG_MCUI_RICH_UI_SLINT)
/* The rich UI's scan-out buffers (platform_link_frame_buffers()): the R5F
 * points its DSS application plane at whatever DDR address a frame names,
 * so they are this image's own memory.
 * Identity-mapped kernel memory, so a buffer's address is its physical
 * address; written by the GPU only. */
static uint8_t s_fb[PLATFORM_LINK_FRAME_BUFS][PLAT_DISPLAY_W * PLAT_DISPLAY_H * 4] __noinit
	__aligned(4096);
BUILD_ASSERT(CONFIG_KERNEL_VM_BASE == CONFIG_SRAM_BASE_ADDRESS,
	     "frame hand-over assumes an identity-mapped kernel");

int platform_link_frame_buffers(uint32_t width, uint32_t height, uint64_t *pa, unsigned int max)
{
	unsigned int n = MIN(max, (unsigned int)PLATFORM_LINK_FRAME_BUFS);

	if (width != PLAT_DISPLAY_W || height != PLAT_DISPLAY_H) {
		return -EINVAL;
	}
	for (unsigned int i = 0; i < n; i++) {
		pa[i] = (uintptr_t)s_fb[i];
	}
	return (int)n;
}
#endif

void platform_link_get_tx_stats(uint32_t *pushes_failed, uint32_t *kicks_failed)
{
	*pushes_failed = push_failures;
	*kicks_failed = kick_failures;
}

#if CONFIG_MCUI_PEER_RAM_CONSOLE_ADDR != 0
/* Bring-up: the other core's RAM console, printed here as it grows. Zephyr's
 * RAM console writes from the buffer's start and wraps one before its end;
 * the relay stops at the wrap. */
static void peer_console_thread(void *a, void *b, void *c)
{
	const size_t size = CONFIG_MCUI_PEER_RAM_CONSOLE_SIZE;
	uint8_t *buf = NULL;
	size_t pos = 0;
	bool line_start = true;

	k_mem_map_phys_bare(&buf, CONFIG_MCUI_PEER_RAM_CONSOLE_ADDR, size,
			    K_MEM_CACHE_NONE | K_MEM_PERM_RW);
	printk("[peer] console 0x%lx mapped at %p\n",
	       (unsigned long)CONFIG_MCUI_PEER_RAM_CONSOLE_ADDR, (void *)buf);
	for (;;) {
		while (pos < size - 1U && buf[pos] != 0U) {
			if (line_start) {
				printk("[peer] ");
			}
			printk("%c", buf[pos]);
			line_start = buf[pos] == '\n';
			pos++;
		}
		k_msleep(200);
	}
}
/* cooperative: the rich UI's threads leave a preemptible one no time */
K_THREAD_DEFINE(peer_console_tid, 2048, peer_console_thread, NULL, NULL, NULL, K_PRIO_COOP(2), 0,
		1000);
#endif


/* SPDX-License-Identifier: Apache-2.0 */
/* mailbox doorbell + shared-memory rings to the application core (the
 * AM62P's A53, the i.MX 95's A55). The doorbell is the chosen zephyr,ipc IPM
 * device (MCUI_FW_LINK_IPM) or the mcui,link-mbox node's mailbox in
 * signalling mode (MCUI_FW_LINK_MBOX). */
#include "fw.h"
#include <string.h>
#include <mcui/shm_link.h>
#include <zephyr/logging/log.h>
#if defined(CONFIG_MCUI_FW_LINK_MBOX)
#include <zephyr/drivers/mbox.h>
#else
#include <zephyr/drivers/ipm.h>
#endif

LOG_MODULE_REGISTER(fw_link, CONFIG_MCUI_FW_LOG_LEVEL);

#define SHM_BASE DT_REG_ADDR(DT_CHOSEN(zephyr_ipc_shm))

#if defined(CONFIG_MCUI_FW_LINK_MBOX)
#define LINK_MBOX_NODE DT_COMPAT_GET_ANY_STATUS_OKAY(mcui_link_mbox)
static const struct mbox_dt_spec bell_tx = MBOX_DT_SPEC_GET(LINK_MBOX_NODE, tx);
static const struct mbox_dt_spec bell_rx = MBOX_DT_SPEC_GET(LINK_MBOX_NODE, rx);
#else
static const struct device *ipm = DEVICE_DT_GET(DT_CHOSEN(zephyr_ipc));
#endif
static struct shm_ring *tx_ring = (struct shm_ring *)(SHM_BASE + SHM_R5F_TO_A53_OFFSET);
static struct shm_ring *rx_ring = (struct shm_ring *)(SHM_BASE + SHM_A53_TO_R5F_OFFSET);
/* Defined, not initialised in fw_link_init(): link_rx_thread starts before
 * main() and waits on it at once. Zeroed, its wait queue's links are NULL, and
 * the first wait writes through them to address 0 (the i.MX 95's M7 stops
 * there with a bus fault from its ITCM; seen 2026-11-30). */
static K_SEM_DEFINE(doorbell, 0, 1);
static struct fw_link_stats lstats;
static int64_t last_hb_ms, last_drain_ms;
static struct k_spinlock tx_lock; /* ring is single-producer: serialise main, vsync and touch senders */

static void link_push(uint16_t type, const void *payload, size_t len)
{
	k_spinlock_key_t key = k_spin_lock(&tx_lock);
	bool pushed = shm_ring_push(tx_ring, type, payload, len);

	k_spin_unlock(&tx_lock, key);
	if (pushed) {
#if defined(CONFIG_MCUI_FW_LINK_MBOX)
		/* no data: a doorbell still pending is as good as a new one */
		(void)mbox_send_dt(&bell_tx, NULL);
#else
		(void)ipm_send(ipm, 0, 0, NULL, 0);
#endif
	}
}

static void doorbell_rang(void)
{
	lstats.doorbells++;
	k_sem_give(&doorbell);
}

#if defined(CONFIG_MCUI_FW_LINK_MBOX)
static void mbox_cb(const struct device *dev, mbox_channel_id_t channel, void *user_data,
		    struct mbox_msg *data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(channel);
	ARG_UNUSED(user_data);
	ARG_UNUSED(data);
	doorbell_rang();
}
#else
static void ipm_cb(const struct device *dev, void *user_data, uint32_t id, volatile void *data)
{
	ARG_UNUSED(dev);
	ARG_UNUSED(user_data);
	ARG_UNUSED(id);
	ARG_UNUSED(data);
	doorbell_rang();
}
#endif

int fw_link_init(void)
{
	shm_ring_init(tx_ring);
#if defined(CONFIG_MCUI_FW_LINK_MBOX)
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
		LOG_ERR("IPM not ready");
		return -ENODEV;
	}
	ipm_register_callback(ipm, ipm_cb, NULL);
	ipm_set_enabled(ipm, 1);
#endif
	LOG_INF("link: shared memory at 0x%lx", (unsigned long)SHM_BASE);
	return 0;
}

void fw_link_send_snapshot(const struct cluster_snapshot *s)
{
	link_push(CLUSTER_IPC_SNAPSHOT, s, sizeof(*s));
}

void fw_link_send_ecg(const struct cluster_ecg_block *b)
{
	link_push(CLUSTER_IPC_ECG_BLOCK, b, sizeof(*b));
}

static void link_rx_drain(void)
{
	static struct shm_msg m;
	struct plat *p = fw_plat_get();
	struct cluster_frame latest;
	bool have_frame = false;

	if (!shm_ring_ready(rx_ring)) {
		return;
	}
	bool any = false;

	while (shm_ring_pop(rx_ring, &m)) {
		any = true;
		switch (m.hdr.type) {
		case CLUSTER_IPC_HEARTBEAT:
			if (m.hdr.len == sizeof(struct cluster_heartbeat)) {
				int64_t now = k_uptime_get();

				if (last_hb_ms && now - last_hb_ms > lstats.max_hb_gap_ms) {
					lstats.max_hb_gap_ms = (uint32_t)(now - last_hb_ms);
				}
				if (last_hb_ms && now - last_hb_ms > 500) {
					LOG_WRN("heartbeat gap %lld ms (drain gap max %u ms)",
						(long long)(now - last_hb_ms), lstats.max_drain_gap_ms);
				}
				last_hb_ms = now;
				lstats.hb_rx++;
				fw_plat_lock();
				plat_heartbeat(p, (const struct cluster_heartbeat *)m.payload, (uint64_t)now);
				fw_plat_unlock();
			}
			break;
		case CLUSTER_IPC_APP_STATUS:
			if (m.hdr.len == sizeof(struct cluster_app_status)) {
				fw_plat_lock();
				plat_app_status(p, (const struct cluster_app_status *)m.payload);
				fw_plat_unlock();
			}
			break;
		case CLUSTER_IPC_INPUTS:
			/* the A53 shell overrides the physical inputs (same as the
			 * R5F's own shell would): the model sees them on its next tick */
			if (m.hdr.len == sizeof(struct plat_inputs)) {
				struct plat_inputs in;

				memcpy(&in, m.payload, sizeof(in));
				fw_inputs_override(&in, true);
				fw_inputs_demo_manual();
			}
			break;
		case CLUSTER_IPC_FRAME:
			/* if several frames queued up, only the newest is worth showing */
			if (m.hdr.len == sizeof(struct cluster_frame)) {
				lstats.frames_rx++;
				if (have_frame) {
					lstats.frames_skipped++;
				}
				memcpy(&latest, m.payload, sizeof(latest));
				have_frame = true;
			}
			break;
		default:
			break;
		}
	}
	if (any) {
		lstats.drains++;
	}
#if defined(CONFIG_MCUI_FW_DISPLAY_HW)
	if (have_frame) {
		fw_display_on_frame(&latest);
	}
#endif
}

void fw_link_get_stats(struct fw_link_stats *out)
{
	*out = lstats;
}

/* Messages are handled here, on the doorbell, instead of in the 10 ms model
 * tick: an A53 frame is flipped within microseconds of the mailbox interrupt.
 */
static void link_rx_thread(void *a, void *b, void *c)
{
	for (;;) {
		(void)k_sem_take(&doorbell, K_MSEC(5));
		int64_t now = k_uptime_get();

		if (last_drain_ms && now - last_drain_ms > lstats.max_drain_gap_ms) {
			lstats.max_drain_gap_ms = (uint32_t)(now - last_drain_ms);
		}
		last_drain_ms = now;
		link_rx_drain();
	}
}

/* cooperative and above main: a frame must never wait behind the model tick.
 * Each application frame is presented from here (fw_display_on_frame ->
 * fw_comp_present), so the composition engine's planner runs on this stack.
 * Its peak, measured on the AM62P (kernel thread stacks), was 10624 bytes on
 * 2026-11-22 and 6916 bytes with hwlayer-manager 4e698d3, which builds the
 * plan in place (2026-11-23); 16 KiB is kept, more than twice that. Not
 * measured again with the engine west.yml pins now.
 */
K_THREAD_DEFINE(fw_link_rx_tid, 16384, link_rx_thread, NULL, NULL, NULL, -2, 0, 0);

int fw_link_poll(struct plat *p, uint64_t now_ms)
{
	ARG_UNUSED(p);
	ARG_UNUSED(now_ms);
	return 0; /* handled by the RX thread */
}

void fw_link_send_vsync(const struct cluster_vsync *v)
{
	link_push(CLUSTER_IPC_VSYNC, v, sizeof(*v));
}

void fw_link_send_touch(const struct cluster_touch *t)
{
	link_push(CLUSTER_IPC_TOUCH, t, sizeof(*t));
}

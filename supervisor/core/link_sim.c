/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Platform link, simulation backend: runs the portable platform core
 * (normally the R5F firmware) in a privileged thread of the A53 image so
 * the whole system can be exercised on QEMU.  The Supervisor talks to it
 * through the same message types it would send over the mailbox.
 */

#include "supervisor.h"
#include <zephyr/logging/log.h>
#include <string.h>

LOG_MODULE_REGISTER(plat_sim, CONFIG_MCUI_LOG_LEVEL);

static struct plat plat;
static struct k_mutex plat_lock;
static struct cluster_snapshot latest;
static struct k_spinlock snap_lock;

#define ECG_RING 16
static struct cluster_ecg_block ecg_ring[ECG_RING];
static uint32_t ecg_seq_head; /* seq of the newest block + 1 */

static struct k_thread sim_thread;
static K_THREAD_STACK_DEFINE(sim_stack, 8192);

void plat_on_a53_lost(struct plat *p)
{
	ARG_UNUSED(p);
	LOG_ERR("R5F: A53 heartbeat lost -> second-stage recovery would reset the A53 domain "
		"(TISCI processor reset; Phase 1). Safety layer stays up.");
}

struct plat *platform_sim_state(void)
{
	return &plat;
}

void platform_sim_set_inputs(const struct plat_inputs *in)
{
	k_mutex_lock(&plat_lock, K_FOREVER);
	plat_set_inputs(&plat, in);
	k_mutex_unlock(&plat_lock);
}

void platform_sim_get_inputs(struct plat_inputs *out)
{
	k_mutex_lock(&plat_lock, K_FOREVER);
	*out = plat.in;
	k_mutex_unlock(&plat_lock);
}

void platform_link_send_heartbeat(uint32_t counter, uint32_t sup_state)
{
	struct cluster_heartbeat hb = {
		.counter = counter, .supervisor_state = sup_state, .uptime_ms = k_uptime_get(),
	};

	k_mutex_lock(&plat_lock, K_FOREVER);
	plat_heartbeat(&plat, &hb, (uint64_t)k_uptime_get());
	k_mutex_unlock(&plat_lock);
}

void platform_link_send_app_status(const struct cluster_app_status *st)
{
	k_mutex_lock(&plat_lock, K_FOREVER);
	plat_app_status(&plat, st);
	k_mutex_unlock(&plat_lock);
}

void platform_link_send_frame(const struct cluster_frame *f)
{
	ARG_UNUSED(f); /* the simulation composites in software */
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
		*cursor = ecg_seq_head - ECG_RING; /* fell behind: skip */
	}
	*out = ecg_ring[*cursor % ECG_RING];
	(*cursor)++;
	k_spin_unlock(&snap_lock, key);
	return 1;
}

static void sim_thread_fn(void *a, void *b, void *c)
{
	ARG_UNUSED(a);
	ARG_UNUSED(b);
	ARG_UNUSED(c);
	uint32_t last_input_gen = 0;

	for (;;) {
		int64_t now = k_uptime_get();
		bool published;
		struct cluster_ecg_block blk;

		k_mutex_lock(&plat_lock, K_FOREVER);
		published = plat_tick(&plat, (uint64_t)now);
		if (published) {
			k_spinlock_key_t key = k_spin_lock(&snap_lock);

			latest = plat.snap;
			k_spin_unlock(&snap_lock, key);
		}
		while (plat_ecg_pop(&plat, &blk)) {
			k_spinlock_key_t key = k_spin_lock(&snap_lock);

			ecg_ring[ecg_seq_head % ECG_RING] = blk;
			ecg_seq_head++;
			k_spin_unlock(&snap_lock, key);
			app_post_event_all(CLUSTER_EV_ECG);
		}
		k_mutex_unlock(&plat_lock);

		if (published) {
			app_post_event_all(CLUSTER_EV_SENSOR);
			if (latest.input_gen != last_input_gen) {
				last_input_gen = latest.input_gen;
				app_runtime_input_changed(last_input_gen);
			}
		}
		k_sleep(K_MSEC(10));
	}
}

int platform_link_init(void)
{
	k_mutex_init(&plat_lock);
	plat_init(&plat, (uint64_t)k_uptime_get());
	/* default demo inputs: ignition on, simulator connected, all leads attached */
	plat.in.ignition = true;
	plat.in.simulator_connected = true;
	plat.in.lead_attached = 0x7;
	k_thread_create(&sim_thread, sim_stack, K_THREAD_STACK_SIZEOF(sim_stack), sim_thread_fn, NULL,
			NULL, NULL, CONFIG_MCUI_PLATFORM_SIM_PRIORITY, 0, K_NO_WAIT);
	k_thread_name_set(&sim_thread, "r5f_sim");
	LOG_INF("platform link: in-image simulation of the R5F platform firmware");
	return 0;
}

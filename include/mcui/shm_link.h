/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Shared-memory transport between the MCU R5F and the A53 Supervisor.
 *
 * Two single-producer/single-consumer rings of fixed-size messages live in
 * a memory region both cores can see (chosen zephyr,ipc_shm).  A mailbox
 * interrupt (IPM) is used only as a doorbell.  Everything is plain C with
 * volatile accesses and explicit barriers so it works on both ARMv7-R and
 * ARMv8-A without OpenAMP.
 *
 * Layout (2 MiB region):
 *   0x00000  struct shm_ring  a53_to_r5f   (HEARTBEAT, APP_STATUS)
 *   0x10000  struct shm_ring  r5f_to_a53   (SNAPSHOT, ECG_BLOCK)
 */
#ifndef MCUI_SHM_LINK_H_
#define MCUI_SHM_LINK_H_

#include <stdint.h>
#include <stdbool.h>
#include <string.h>
#include <cluster/ipc.h>

#define SHM_RING_MAGIC 0x53484D31u /* "SHM1" */
#define SHM_RING_ENTRIES 32
#define SHM_MSG_MAX 512

#define SHM_A53_TO_R5F_OFFSET 0x00000
#define SHM_R5F_TO_A53_OFFSET 0x10000

struct shm_msg {
	struct cluster_ipc_hdr hdr;
	uint8_t payload[SHM_MSG_MAX - sizeof(struct cluster_ipc_hdr)];
};

struct shm_ring {
	volatile uint32_t magic;
	volatile uint32_t head; /* written by producer */
	volatile uint32_t tail; /* written by consumer */
	volatile uint32_t seq;
	uint8_t pad[48];
	struct shm_msg msgs[SHM_RING_ENTRIES];
};

#ifndef SHM_BARRIER
#if defined(__GNUC__)
#define SHM_BARRIER() __sync_synchronize()
#else
#define SHM_BARRIER()
#endif
#endif

static inline void shm_ring_init(struct shm_ring *r)
{
	r->head = 0;
	r->tail = 0;
	r->seq = 0;
	SHM_BARRIER();
	r->magic = SHM_RING_MAGIC;
	SHM_BARRIER();
}

static inline bool shm_ring_ready(const struct shm_ring *r)
{
	return r->magic == SHM_RING_MAGIC;
}

static inline bool shm_ring_push(struct shm_ring *r, uint16_t type, const void *payload,
				 uint16_t len)
{
	if (len > SHM_MSG_MAX - sizeof(struct cluster_ipc_hdr)) {
		return false;
	}
	uint32_t head = r->head;
	uint32_t next = (head + 1) % SHM_RING_ENTRIES;

	if (next == r->tail) {
		return false; /* full */
	}
	struct shm_msg *m = &r->msgs[head];

	m->hdr.type = type;
	m->hdr.len = len;
	m->hdr.seq = r->seq++;
	memcpy(m->payload, payload, len);
	SHM_BARRIER();
	r->head = next;
	SHM_BARRIER();
	return true;
}

static inline bool shm_ring_pop(struct shm_ring *r, struct shm_msg *out)
{
	uint32_t tail = r->tail;

	if (tail == r->head) {
		return false;
	}
	SHM_BARRIER();
	memcpy(out, &r->msgs[tail], sizeof(*out));
	SHM_BARRIER();
	r->tail = (tail + 1) % SHM_RING_ENTRIES;
	return true;
}

#endif /* MCUI_SHM_LINK_H_ */

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The firmware's side of the hardware composition engine (compositor.h):
 * the engine in static storage, the table of buffers it knows, and one lock
 * around both. Nothing here knows the display controller; the backend does.
 */

#include "compositor.h"
#include <zephyr/logging/log.h>
#include <zephyr/sys/util.h>
#include <errno.h>

LOG_MODULE_REGISTER(fw_comp, CONFIG_MCUI_FW_LOG_LEVEL);

/* Two safety layer buffers and the application's frames (the A53 rotates
 * three, and a restarted application may bring new ones). */
#define FW_COMP_MAX_BUFFERS 8

static uint8_t engine_mem[CE_ENGINE_SIZE] __aligned(CE_ENGINE_ALIGN);
static ce_engine *engine;
static K_MUTEX_DEFINE(lock); /* a k_mutex: an event callback may call back in */
static struct fw_comp_buffer table[FW_COMP_MAX_BUFFERS];
static struct fw_comp_stats stats;

/* The tags of the submissions the engine may still report: the one on the
 * panel, the pending one, and a dropped one not polled yet. */
struct in_flight {
	uint64_t submission;
	uint64_t tag;
	bool used;
};
static struct in_flight flights[4];
static uint32_t flight_overruns;

static void flight_add(uint64_t submission, uint64_t tag)
{
	struct in_flight *slot = &flights[0];

	/* a free slot, else the oldest submission (ids grow) */
	for (size_t i = 0; i < ARRAY_SIZE(flights); i++) {
		if (!flights[i].used) {
			slot = &flights[i];
			break;
		}
		if (flights[i].submission < slot->submission) {
			slot = &flights[i];
		}
	}
	if (slot->used) {
		flight_overruns++;
	}
	*slot = (struct in_flight){.submission = submission, .tag = tag, .used = true};
}

/* The tag of an event's submission. A presented submission retires every
 * older one: none of them can be reported any more. */
static uint64_t flight_tag(const ce_event *e)
{
	uint64_t tag = 0;

	if (e->kind != CE_EVENT_PRESENTED && e->kind != CE_EVENT_DROPPED &&
	    e->kind != CE_EVENT_LATCH_TIMEOUT) {
		return 0;
	}
	for (size_t i = 0; i < ARRAY_SIZE(flights); i++) {
		if (flights[i].used && flights[i].submission == e->submission) {
			tag = flights[i].tag;
			if (e->kind == CE_EVENT_DROPPED) {
				flights[i].used = false;
			}
		} else if (flights[i].used && e->kind == CE_EVENT_PRESENTED &&
			   flights[i].submission < e->submission) {
			flights[i].used = false;
		}
	}
	return tag;
}

static struct fw_comp_buffer *slot_of(uint32_t id)
{
	for (size_t i = 0; i < ARRAY_SIZE(table); i++) {
		if (table[i].in_table && table[i].id == id) {
			return &table[i];
		}
	}
	return NULL;
}

int fw_comp_init(const ce_backend_ops *ops, void *backend, uint32_t latch_timeout_ms)
{
	if (!CE_ABI_CHECK()) {
		/* the header and the library are not the same version */
		LOG_ERR("composition engine: header and library disagree");
		return -EINVAL;
	}
	k_mutex_lock(&lock, K_FOREVER);
	engine = ce_engine_init(engine_mem, sizeof(engine_mem), ops, backend);
	if (engine != NULL && latch_timeout_ms != 0U) {
		(void)ce_set_latch_timeout(engine, latch_timeout_ms);
		(void)ce_advance_time(engine, k_uptime_get());
	}
	k_mutex_unlock(&lock);
	return engine != NULL ? 0 : -EINVAL;
}

int fw_comp_poll(fw_comp_event_cb cb, void *user)
{
	ce_event e;
	int n = 0;
	int32_t rc;

	k_mutex_lock(&lock, K_FOREVER);
	if (engine == NULL) {
		k_mutex_unlock(&lock);
		return -EINVAL;
	}
	(void)ce_advance_time(engine, k_uptime_get());
	while ((rc = ce_poll_event(engine, &e)) == 1) {
		switch (e.kind) {
		case CE_EVENT_PRESENTED:
			stats.presented++;
			break;
		case CE_EVENT_DROPPED:
			stats.dropped++;
			break;
		case CE_EVENT_LATCH_TIMEOUT:
			stats.latch_timeouts++;
			break;
		default:
			break;
		}
		uint64_t tag = flight_tag(&e);

		if (cb != NULL) {
			cb(&e, tag, user);
		}
		n++;
	}
	if (rc < 0) {
		stats.poll_errors++;
		n = rc;
	}
	k_mutex_unlock(&lock);
	return n;
}

int fw_comp_add(const struct fw_comp_buffer *b, bool ready)
{
	const ce_buffer_info info = {
		.modifier = CE_MODIFIER_LINEAR,
		.width = b->width,
		.height = b->height,
		.format = b->format,
	};
	int rc = CE_ERR_BUFFER_TABLE_FULL;

	if (b->id == 0U) {
		return CE_ERR_INVALID_ARGUMENT;
	}
	k_mutex_lock(&lock, K_FOREVER);
	struct fw_comp_buffer *free_slot = NULL;

	for (size_t i = 0; i < ARRAY_SIZE(table); i++) {
		if (!table[i].in_table) {
			free_slot = &table[i];
			break;
		}
	}
	if (slot_of(b->id) != NULL) {
		rc = CE_ERR_DUPLICATE_BUFFER;
	} else if (free_slot != NULL) {
		rc = ce_register_buffer(engine, b->id, &info);
		if (rc == CE_OK && ready) {
			rc = ce_finish_write(engine, b->id);
		}
		if (rc == CE_OK) {
			*free_slot = *b;
			free_slot->in_table = true;
		}
	}
	k_mutex_unlock(&lock);
	return rc;
}

int fw_comp_remove(uint32_t id)
{
	k_mutex_lock(&lock, K_FOREVER);
	struct fw_comp_buffer *s = slot_of(id);
	int rc = s == NULL ? CE_ERR_UNKNOWN_BUFFER : ce_unregister_buffer(engine, id);

	if (rc == CE_OK) {
		s->in_table = false;
	}
	k_mutex_unlock(&lock);
	return rc;
}

const struct fw_comp_buffer *fw_comp_get(uint32_t id)
{
	k_mutex_lock(&lock, K_FOREVER);
	const struct fw_comp_buffer *s = slot_of(id);

	k_mutex_unlock(&lock);
	return s;
}

const struct fw_comp_buffer *fw_comp_find_pa(uintptr_t pa)
{
	const struct fw_comp_buffer *found = NULL;

	k_mutex_lock(&lock, K_FOREVER);
	for (size_t i = 0; i < ARRAY_SIZE(table); i++) {
		if (table[i].in_table && table[i].pa == pa) {
			found = &table[i];
			break;
		}
	}
	k_mutex_unlock(&lock);
	return found;
}

void fw_comp_set_seq(uint32_t id, uint32_t seq)
{
	k_mutex_lock(&lock, K_FOREVER);
	struct fw_comp_buffer *s = slot_of(id);

	if (s != NULL) {
		s->seq = seq;
	}
	k_mutex_unlock(&lock);
}

int fw_comp_begin_write(uint32_t id)
{
	k_mutex_lock(&lock, K_FOREVER);
	int rc = ce_begin_write(engine, id);

	k_mutex_unlock(&lock);
	return rc;
}

int fw_comp_finish_write(uint32_t id)
{
	k_mutex_lock(&lock, K_FOREVER);
	int rc = ce_finish_write(engine, id);

	k_mutex_unlock(&lock);
	return rc;
}

int fw_comp_state(uint32_t id)
{
	k_mutex_lock(&lock, K_FOREVER);
	int st = engine != NULL ? ce_buffer_state(engine, id) : CE_BUFFER_UNKNOWN;

	k_mutex_unlock(&lock);
	return st;
}

int fw_comp_present(const ce_layer *layers, size_t count, uint64_t tag)
{
	const ce_frame frame = {.layers = layers, .layer_count = count, .output = 0};
	ce_error_info info;
	uint64_t submission;

	k_mutex_lock(&lock, K_FOREVER);
	int rc = ce_present(engine, &frame, &submission, &info);

	stats.presents++;
	if (rc == CE_OK) {
		/* under the lock: no poll can report it before its tag is known */
		flight_add(submission, tag);
	} else {
		stats.present_failures++;
		stats.last_error = info;
	}
	k_mutex_unlock(&lock);
	return rc;
}

void fw_comp_get_stats(struct fw_comp_stats *out)
{
	k_mutex_lock(&lock, K_FOREVER);
	*out = stats;
	out->tag_overruns = flight_overruns;
	k_mutex_unlock(&lock);
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Application runtime: slots, loading, isolation, fault handling, resource
 * reclamation and restart policy.  See docs/architecture.md.
 */

#include "supervisor.h"
#include <zephyr/logging/log.h>
#include <zephyr/app_memory/app_memdomain.h>
#include <zephyr/llext/buf_loader.h>
#include <zephyr/sys/libc-hooks.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(app_rt, CONFIG_MCUI_LOG_LEVEL);

/* ---------------------------------------------------------------------- */
/* Per-slot static memory: one heap partition and one surface partition.  */
/* They are mapped RW into exactly one app domain at a time.              */

#define SLOT_MEM(n)                                                                   \
	K_APPMEM_PARTITION_DEFINE(slot##n##_heap_part);                                   \
	K_APP_BMEM(slot##n##_heap_part) static uint8_t slot##n##_heap[CONFIG_MCUI_APP_HEAP_MAX] \
		__aligned(64) __used;                                                            \
	K_APPMEM_PARTITION_DEFINE(slot##n##_surf_part);                                   \
	K_APP_BMEM(slot##n##_surf_part) static uint8_t slot##n##_surf[CONFIG_MCUI_SURFACE_BYTES] \
		__aligned(64) __used;

SLOT_MEM(0)
#if MCUI_MAX_APPS > 1
SLOT_MEM(1)
#endif
#if MCUI_MAX_APPS > 2
#error "extend SLOT_MEM for more than 2 app slots"
#endif

static struct app_slot slots[MCUI_MAX_APPS];
static struct app_runtime_stats stats;
static struct k_spinlock lock;

/* Restart delay after a fault: the first one is configurable (a demo wants the
 * safety-only picture to stay long enough to be seen), the rest double it. */
#define BACKOFF0 CONFIG_MCUI_APP_RESTART_BACKOFF_MS
static const uint32_t backoff_ms[] = {BACKOFF0, 2 * BACKOFF0, 4 * BACKOFF0, 8 * BACKOFF0,
				      16 * BACKOFF0};

const char *app_state_name(enum cluster_app_state st)
{
	static const char *const names[] = {
		"EMPTY", "LOADED", "RUNNING", "FAULTED", "RECLAIMING",
		"WAIT_RESTART", "CRASH_LOOP", "STOPPED", "REJECTED",
	};

	return st < ARRAY_SIZE(names) ? names[st] : "?";
}

struct app_slot *app_slot_get(int index)
{
	return (index >= 0 && index < MCUI_MAX_APPS) ? &slots[index] : NULL;
}

struct app_slot *app_slot_by_id(const char *app_id)
{
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		if (slots[i].state != CLUSTER_APP_EMPTY &&
		    strcmp(slots[i].manifest.app_id, app_id) == 0) {
			return &slots[i];
		}
	}
	return NULL;
}

struct app_slot *app_slot_by_thread(k_tid_t tid)
{
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		for (int t = 0; t < MCUI_MAX_APP_THREADS; t++) {
			if (slots[i].threads[t].used && &slots[i].threads[t].thread == tid) {
				return &slots[i];
			}
		}
	}
	return NULL;
}

struct app_slot *app_slot_current(void)
{
	return app_slot_by_thread(k_current_get());
}

struct app_slot *app_slot_alloc_free(void)
{
	/* A slot whose last package was rejected holds no resources and is reusable. */
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		if (slots[i].state == CLUSTER_APP_EMPTY) {
			return &slots[i];
		}
	}
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		if (slots[i].state == CLUSTER_APP_REJECTED) {
			return &slots[i];
		}
	}
	return NULL;
}

bool app_has_cap(const struct app_slot *s, uint64_t cap)
{
	return s != NULL && s->state == CLUSTER_APP_RUNNING && (s->caps & cap) == cap;
}

void app_runtime_stats(struct app_runtime_stats *out)
{
	*out = stats;
	out->stacks_in_use = 0;
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		for (int t = 0; t < MCUI_MAX_APP_THREADS; t++) {
			if (slots[i].threads[t].used) {
				out->stacks_in_use++;
			}
		}
	}
}

void app_runtime_fill_status(const struct app_slot *s, struct cluster_app_status *out)
{
	memset(out, 0, sizeof(*out));
	strncpy(out->app_id, s->manifest.app_id, sizeof(out->app_id) - 1);
	out->slot = s->index;
	out->state = (uint8_t)s->state;
	out->fault_count = (uint16_t)MIN(s->fault_count, 0xFFFF);
	out->restart_count = s->restart_count;
	out->last_fault_reason = s->last_fault_reason;
	out->frames_presented = s->frames_presented;
}

static void report_status(struct app_slot *s)
{
	struct cluster_app_status st;

	app_runtime_fill_status(s, &st);
	platform_link_send_app_status(&st);
}

static void set_state(struct app_slot *s, enum cluster_app_state st)
{
	if (s->state != st) {
		LOG_INF("slot %d [%s]: %s -> %s", s->index, s->manifest.app_id,
			app_state_name(s->state), app_state_name(st));
		s->state = st;
		report_status(s);
	}
}

/* ---------------------------------------------------------------------- */
/* Events                                                                  */

void app_post_event(struct app_slot *s, uint32_t ev)
{
	if (s->state == CLUSTER_APP_RUNNING) {
		k_event_post(&s->events, ev);
	}
}

void app_post_event_all(uint32_t ev)
{
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		app_post_event(&slots[i], ev);
	}
}

/* ---------------------------------------------------------------------- */
/* Threads                                                                 */

static void app_thread_entry(void *p1, void *p2, void *p3)
{
	/* Runs in user mode inside the app's domain. */
	cluster_app_main_t entry = p1;
	const struct cluster_app_context *ctx = p2;

	ARG_UNUSED(p3);
	int rc = entry(ctx);

	mcui_exit(rc);
}

static void app_extra_thread_entry(void *p1, void *p2, void *p3)
{
	mcui_thread_fn_t fn = p1;

	ARG_UNUSED(p3);
	fn(p2);
	/* Thread returns: it simply ends; the main thread owns the app lifetime. */
}

static struct app_thread *thread_alloc(struct app_slot *s)
{
	for (int t = 0; t < MCUI_MAX_APP_THREADS; t++) {
		if (!s->threads[t].used) {
			return &s->threads[t];
		}
	}
	return NULL;
}

static int thread_start(struct app_slot *s, struct app_thread *t, k_thread_entry_t entry,
			void *p1, void *p2, const char *name)
{
	size_t sz = s->manifest.stack_bytes;

	t->stack = k_thread_stack_alloc(sz, K_USER);
	if (t->stack == NULL) {
		LOG_ERR("slot %d: no stack available (%zu B)", s->index, sz);
		return -ENOMEM;
	}
	t->stack_size = sz;
	t->used = true;

	k_tid_t tid = k_thread_create(&t->thread, t->stack, sz, entry, p1, p2, NULL,
				      CONFIG_MCUI_APP_PRIORITY, K_USER, K_FOREVER);

	/* No K_INHERIT_PERMS: the thread starts with zero kernel object permissions. */
	k_thread_name_set(tid, name);
	k_mem_domain_add_thread(&s->domain, tid);
	k_thread_start(tid);
	return 0;
}

static void thread_release(struct app_thread *t)
{
	if (!t->used) {
		return;
	}
	k_thread_abort(&t->thread);
	(void)k_thread_stack_free(t->stack);
	t->stack = NULL;
	t->used = false;
}

int app_thread_spawn(struct app_slot *s, mcui_thread_fn_t fn, void *arg)
{
	int live = 0;

	for (int t = 0; t < MCUI_MAX_APP_THREADS; t++) {
		live += s->threads[t].used ? 1 : 0;
	}
	if (live >= (int)s->manifest.max_threads) {
		return -EAGAIN;
	}
	struct app_thread *t = thread_alloc(s);

	if (t == NULL) {
		return -EAGAIN;
	}
	char name[16];

	snprintk(name, sizeof(name), "%.10s.t%d", s->manifest.app_id, (int)(t - s->threads));
	return thread_start(s, t, app_extra_thread_entry, (void *)fn, arg, name);
}

/* ---------------------------------------------------------------------- */
/* Loading                                                                 */

static int ext_partitions_add(struct app_slot *s)
{
	int rc = llext_add_domain(s->ext, &s->domain);

	if (rc == 0) {
		s->ext_in_domain = true;
	}
	return rc;
}

static void ext_partitions_remove(struct app_slot *s)
{
	if (!s->ext_in_domain || s->ext == NULL) {
		return;
	}
	for (int i = 0; i < LLEXT_MEM_PARTITIONS; i++) {
		if (s->ext->mem_size[i] != 0) {
			(void)k_mem_domain_remove_partition(&s->domain, &s->ext->mem_parts[i]);
		}
	}
	s->ext_in_domain = false;
}

static void domain_setup(struct app_slot *s);
static void domain_teardown(struct app_slot *s);

static int link_extension(struct app_slot *s, const struct mcui_pkg_view *v)
{
	struct llext_buf_loader buf_loader = LLEXT_BUF_LOADER(v->elf, v->elf_size);
	struct llext_load_param ldr_parm = LLEXT_LOAD_PARAM_DEFAULT;
	int rc;

	rc = llext_load(&buf_loader.loader, s->manifest.app_id, &s->ext, &ldr_parm);
	if (rc != 0) {
		LOG_ERR("slot %d: llext_load failed (%d)", s->index, rc);
		s->ext = NULL;
		return rc;
	}
	const void *entry = llext_find_sym(&s->ext->exp_tab, s->manifest.entry);

	if (entry == NULL) {
		LOG_ERR("slot %d: entry symbol '%s' not exported", s->index, s->manifest.entry);
		llext_unload(&s->ext);
		s->ext = NULL;
		return -ENOENT;
	}
	rc = ext_partitions_add(s);
	if (rc != 0) {
		llext_unload(&s->ext);
		s->ext = NULL;
		return rc;
	}
	return 0;
}

static void build_context(struct app_slot *s)
{
	struct cluster_app_context *ctx = s->ctx;

	memset(ctx, 0, sizeof(*ctx));
	ctx->abi_major = CLUSTER_ABI_MAJOR;
	ctx->abi_minor = CLUSTER_ABI_MINOR;
	strncpy(ctx->app_id, s->manifest.app_id, sizeof(ctx->app_id) - 1);
	memcpy(ctx->version, s->manifest.version, sizeof(ctx->version));
	ctx->capabilities = s->caps;
	ctx->heap_base = s->heap_base;
	ctx->heap_size = s->heap_size;
	ctx->restart_count = s->restart_count;
	ctx->last_fault_reason = s->last_fault_reason;
}

int app_load(struct app_slot *s, const uint8_t *pkg, size_t len, const char *source)
{
	struct mcui_pkg_view v;
	int rc;

	if (s->state != CLUSTER_APP_EMPTY && s->state != CLUSTER_APP_STOPPED &&
	    s->state != CLUSTER_APP_REJECTED) {
		return -EBUSY;
	}

	rc = mcui_pkg_verify(pkg, len, mcui_trusted_keys, mcui_trusted_keys_count, &v);
	if (rc != 0) {
		LOG_ERR("package from %s REJECTED: %s (%d)", source,
			rc == -ENOKEY ? "unknown signing key" :
			rc == -EACCES ? "bad signature" :
			rc == -EILSEQ ? "content hash mismatch" : "malformed",
			rc);
		stats.loads_failed++;
		set_state(s, CLUSTER_APP_REJECTED);
		return rc;
	}
	rc = mcui_pkg_check_abi(&v.hdr->manifest);
	if (rc != 0) {
		LOG_ERR("package %s v%u.%u.%u REJECTED: ABI %u.%u not compatible with platform %u.%u",
			v.hdr->manifest.app_id, v.hdr->manifest.version[0], v.hdr->manifest.version[1],
			v.hdr->manifest.version[2], v.hdr->manifest.abi_major,
			v.hdr->manifest.abi_minor, CLUSTER_ABI_MAJOR, CLUSTER_ABI_MINOR);
		stats.loads_failed++;
		set_state(s, CLUSTER_APP_REJECTED);
		return rc;
	}
	const struct mcui_pkg_manifest *m = &v.hdr->manifest;

	if (m->heap_bytes + 256 > CONFIG_MCUI_APP_HEAP_MAX ||
	    m->surface_bytes > CONFIG_MCUI_SURFACE_BYTES ||
	    m->max_threads > MCUI_MAX_APP_THREADS ||
	    m->stack_bytes > CONFIG_MCUI_APP_STACK_MAX) {
		LOG_ERR("package %s REJECTED: resource request exceeds platform limits", m->app_id);
		stats.loads_failed++;
		set_state(s, CLUSTER_APP_REJECTED);
		return -E2BIG;
	}

	/* Keep our own copy of the package so restarts never re-read the SD card. */
	if (s->pkg_buf != pkg) {
		uint8_t *copy = k_malloc(len);

		if (copy == NULL) {
			LOG_ERR("no memory for package copy (%zu B)", len);
			return -ENOMEM;
		}
		memcpy(copy, pkg, len);
		if (s->pkg_buf) {
			k_free(s->pkg_buf);
		}
		s->pkg_buf = copy;
		s->pkg_len = len;
		/* verify again against the copy we are going to keep */
		rc = mcui_pkg_verify(s->pkg_buf, s->pkg_len, mcui_trusted_keys,
				       mcui_trusted_keys_count, &v);
		if (rc != 0) {
			return rc;
		}
	}

	memcpy(&s->manifest, &v.hdr->manifest, sizeof(s->manifest));
	strncpy(s->source, source, sizeof(s->source) - 1);
	s->caps = m->capabilities & CLUSTER_CAP_ALL;

	/* heap partition: context block first, app heap after it */
	s->heap_size = m->heap_bytes;
	s->surface_size = m->surface_bytes;
	memset((void *)s->heap_part->start, 0, s->heap_part->size);
	memset(s->surface, 0, s->surf_part->size);
	display_slot_reset(s);

	/* Fresh page tables for this incarnation (see domain_setup). */
	if (!s->domain_ready) {
		domain_setup(s);
	}
	rc = link_extension(s, &v);
	if (rc != 0) {
		stats.loads_failed++;
		set_state(s, CLUSTER_APP_REJECTED);
		return rc;
	}
	build_context(s);
	stats.loads_ok++;
	LOG_INF("slot %d: loaded %s v%u.%u.%u from %s (key '%s', caps 0x%02llx, text %zu B at %p)",
		s->index, m->app_id, m->version[0], m->version[1], m->version[2], source,
		v.key ? v.key->name : "?", (unsigned long long)s->caps,
		s->ext->mem_size[LLEXT_MEM_TEXT], s->ext->mem[LLEXT_MEM_TEXT]);
	set_state(s, CLUSTER_APP_LOADED);
	return 0;
}

int app_start(struct app_slot *s)
{
	if (s->state != CLUSTER_APP_LOADED || s->ext == NULL) {
		return -EINVAL;
	}
	const void *entry = llext_find_sym(&s->ext->exp_tab, s->manifest.entry);

	if (entry == NULL) {
		return -ENOENT;
	}
	k_event_clear(&s->events, 0xFFFFFFFF);
	k_msgq_purge(&s->input_q);
	s->exiting = false;
	s->frames_presented = 0;
	s->started_ms = k_uptime_get();
	s->log_tokens = CONFIG_MCUI_APP_LOG_RATE;
	s->log_window_ms = s->started_ms;
	build_context(s);

	set_state(s, CLUSTER_APP_RUNNING);
	int rc = thread_start(s, &s->threads[0], app_thread_entry, (void *)entry, s->ctx,
			      s->manifest.app_id);

	if (rc != 0) {
		set_state(s, CLUSTER_APP_LOADED);
		return rc;
	}
	k_work_reschedule(&s->stable_work, K_MSEC(CONFIG_MCUI_APP_STABLE_MS));
	if (display_get_focus() == NULL) {
		display_set_focus(s);
	}
	return 0;
}

/* ---------------------------------------------------------------------- */
/* Faults, reclamation, restart                                            */

void app_fault_from_exception(struct app_slot *s, unsigned int reason)
{
	/* Exception context: record and hand off; z_fatal_error() aborts the thread. */
	s->fault_count++;
	s->last_fault_reason = reason;
	s->fault_times[s->fault_time_idx] = k_uptime_get();
	s->fault_time_idx = (s->fault_time_idx + 1) % MCUI_FAULT_HISTORY;
	s->state = CLUSTER_APP_FAULTED;
	k_work_submit(&s->reclaim_work);
}

FUNC_NORETURN void app_exit_current(struct app_slot *s, int code)
{
	s->exiting = true;
	s->last_exit_code = code;
	s->clean_exits++;
	s->last_fault_reason = 0;
	s->state = CLUSTER_APP_FAULTED; /* reuse the reclaim path; not counted as a fault */
	k_work_submit(&s->reclaim_work);
	k_thread_abort(k_current_get());
	CODE_UNREACHABLE;
}

static bool crash_loop_detected(const struct app_slot *s)
{
	int64_t now = k_uptime_get();
	int n = 0;

	for (int i = 0; i < MCUI_FAULT_HISTORY; i++) {
		if (s->fault_times[i] != 0 && now - s->fault_times[i] <= CONFIG_MCUI_CRASH_LOOP_WINDOW_MS) {
			n++;
		}
	}
	return n >= CONFIG_MCUI_CRASH_LOOP_COUNT;
}

static void reclaim(struct app_slot *s)
{
	set_state(s, CLUSTER_APP_RECLAIMING);
	stats.reclaims++;

	/* 2. stop every thread that belongs to the app */
	for (int t = 0; t < MCUI_MAX_APP_THREADS; t++) {
		thread_release(&s->threads[t]);
	}
	/* 3. revoke capabilities; no kernel objects were ever granted directly */
	s->caps = 0;
	k_event_clear(&s->events, 0xFFFFFFFF);
	k_msgq_purge(&s->input_q);
	/* 4. GPU: abandon queued work and destroy contexts */
	gpu_ctx_destroy_all(s);
	/* 5. app heap, stacks (freed above) and shared surface */
	memset((void *)s->heap_part->start, 0, s->heap_part->size);
	memset(s->surface, 0, s->surf_part->size);
	display_slot_reset(s);
	/* 6. unload the extension and unmap it from the domain, then drop the whole
	 * domain so the next incarnation gets pristine page tables
	 */
	ext_partitions_remove(s);
	if (s->ext != NULL) {
		llext_unload(&s->ext);
		s->ext = NULL;
	}
	domain_teardown(s);
	LOG_INF("slot %d [%s]: resources reclaimed (faults %u, restarts %u)", s->index,
		s->manifest.app_id, s->fault_count, s->restart_count);
}

static void schedule_restart(struct app_slot *s)
{
	uint32_t policy = s->manifest.restart_policy;
	bool was_fault = !s->exiting;

	if (policy == MCUI_RESTART_NEVER || (policy == MCUI_RESTART_ON_FAULT && !was_fault)) {
		set_state(s, CLUSTER_APP_STOPPED);
		return;
	}

	uint32_t delay;

	if (was_fault && crash_loop_detected(s)) {
		set_state(s, CLUSTER_APP_CRASH_LOOP);
		delay = backoff_ms[ARRAY_SIZE(backoff_ms) - 1];
		if (s->trial) {
			LOG_WRN("slot %d [%s]: crash loop during update trial -> rollback",
				s->index, s->manifest.app_id);
			if (IS_ENABLED(CONFIG_MCUI_SD_STORE)) {
				(void)sd_store_on_crash_loop(s->manifest.app_id);
			}
		}
	} else {
		set_state(s, CLUSTER_APP_WAIT_RESTART);
		delay = was_fault ? backoff_ms[MIN(s->backoff_idx, ARRAY_SIZE(backoff_ms) - 1)] : 200;
		if (was_fault) {
			s->backoff_idx++;
		}
	}
	struct cluster_snapshot snap;

	platform_link_get_snapshot(&snap);
	s->input_gen_at_fault = snap.input_gen;
	LOG_INF("slot %d [%s]: restart in %u ms (input gen %u)", s->index, s->manifest.app_id,
		delay, snap.input_gen);
	k_work_reschedule(&s->restart_work, K_MSEC(delay));
}

static void reclaim_work_fn(struct k_work *w)
{
	struct app_slot *s = CONTAINER_OF(w, struct app_slot, reclaim_work);

	k_work_cancel_delayable(&s->stable_work);
	if (s->exiting) {
		LOG_INF("slot %d [%s]: exited with code %d", s->index, s->manifest.app_id,
			s->last_exit_code);
	} else {
		LOG_WRN("slot %d [%s]: FAULT %u recorded (reason %u)", s->index, s->manifest.app_id,
			s->fault_count, s->last_fault_reason);
	}
	reclaim(s);
	schedule_restart(s);
}

static atomic_t panel_touched;

static void restart_work_fn(struct k_work *w)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(w);
	struct app_slot *s = CONTAINER_OF(dw, struct app_slot, restart_work);

	if (s->state != CLUSTER_APP_WAIT_RESTART && s->state != CLUSTER_APP_CRASH_LOOP) {
		return;
	}
	if (atomic_get(&panel_touched)) {
		/* The release starts it (app_touch_state). A release between the
		 * check and the flag finds no flag: look again, and go on only if
		 * the release has not taken the flag itself. */
		atomic_set(&s->restart_held, 1);
		if (atomic_get(&panel_touched) || !atomic_cas(&s->restart_held, 1, 0)) {
			LOG_INF("slot %d [%s]: restart held while the panel is touched", s->index,
				s->manifest.app_id);
			return;
		}
	}
	if (s->pkg_buf == NULL) {
		set_state(s, CLUSTER_APP_STOPPED);
		return;
	}
	/* Re-verify from our own copy: a corrupted copy must never run. */
	s->state = CLUSTER_APP_STOPPED;
	s->restart_count++;
	int rc = app_load(s, s->pkg_buf, s->pkg_len, s->source);

	if (rc == 0) {
		rc = app_start(s);
	}
	if (rc != 0) {
		LOG_ERR("slot %d: restart failed (%d)", s->index, rc);
		set_state(s, CLUSTER_APP_STOPPED);
	}
}

/* The slot a touch press stopped, so the matching release can start it again
 * (focus is cleared while the app is stopped, so we remember it here).
 */
static struct app_slot *touch_held;

static void touch_stop_work_fn(struct k_work *w)
{
	struct app_slot *s = CONTAINER_OF(w, struct app_slot, touch_stop_work);

	LOG_INF("slot %d [%s]: touch press -> stop", s->index, s->manifest.app_id);
	app_stop(s);
}

static void touch_start_work_fn(struct k_work *w)
{
	struct app_slot *s = CONTAINER_OF(w, struct app_slot, touch_start_work);

	if (s->pkg_buf == NULL || s->state != CLUSTER_APP_STOPPED) {
		return;
	}
	LOG_INF("slot %d [%s]: touch release -> start", s->index, s->manifest.app_id);
	int rc = app_load(s, s->pkg_buf, s->pkg_len, s->source);

	if (rc == 0) {
		rc = app_start(s);
	}
	if (rc != 0) {
		LOG_ERR("slot %d: touch start failed (%d)", s->index, rc);
	}
}

void app_touch_state(bool down)
{
	atomic_set(&panel_touched, down ? 1 : 0);
	if (down) {
		return;
	}
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		struct app_slot *s = &slots[i];

		if (atomic_cas(&s->restart_held, 1, 0)) {
			LOG_INF("slot %d [%s]: panel released -> restart", s->index,
				s->manifest.app_id);
			k_work_reschedule(&s->restart_work, K_NO_WAIT);
		}
	}
}

void app_touch_press(void)
{
	struct app_slot *s = display_get_focus();

	if (s != NULL && s->state == CLUSTER_APP_RUNNING) {
		touch_held = s;
		k_work_submit(&s->touch_stop_work);
	}
}

void app_touch_release(void)
{
	struct app_slot *s = touch_held;

	touch_held = NULL;
	if (s != NULL) {
		k_work_submit(&s->touch_start_work);
	}
}

static void stable_work_fn(struct k_work *w)
{
	struct k_work_delayable *dw = k_work_delayable_from_work(w);
	struct app_slot *s = CONTAINER_OF(dw, struct app_slot, stable_work);

	if (s->state == CLUSTER_APP_RUNNING) {
		s->backoff_idx = 0;
		memset(s->fault_times, 0, sizeof(s->fault_times));
		if (s->trial) {
			s->trial = false;
			if (IS_ENABLED(CONFIG_MCUI_SD_STORE)) {
				(void)sd_store_mark_stable(s->manifest.app_id);
			}
		}
		LOG_INF("slot %d [%s]: stable", s->index, s->manifest.app_id);
	}
}

void app_runtime_input_changed(uint32_t input_gen)
{
	for (int i = 0; i < MCUI_MAX_APPS; i++) {
		struct app_slot *s = &slots[i];

		if ((s->state == CLUSTER_APP_WAIT_RESTART || s->state == CLUSTER_APP_CRASH_LOOP) &&
		    input_gen != s->input_gen_at_fault) {
			LOG_INF("slot %d [%s]: input state changed (gen %u) -> retry now", s->index,
				s->manifest.app_id, input_gen);
			s->input_gen_at_fault = input_gen;
			k_work_reschedule(&s->restart_work, K_NO_WAIT);
		}
	}
}

/* ---------------------------------------------------------------------- */
/* Operator control                                                        */

void app_request_terminate(struct app_slot *s, uint32_t grace_ms)
{
	if (s->state != CLUSTER_APP_RUNNING) {
		return;
	}
	app_post_event(s, CLUSTER_EV_TERMINATE);
	int64_t deadline = k_uptime_get() + grace_ms;

	while (s->state == CLUSTER_APP_RUNNING && k_uptime_get() < deadline) {
		k_sleep(K_MSEC(10));
	}
	if (s->state == CLUSTER_APP_RUNNING) {
		LOG_WRN("slot %d [%s]: did not exit within %u ms, stopping", s->index,
			s->manifest.app_id, grace_ms);
	}
	app_stop(s);
}

void app_stop(struct app_slot *s)
{
	struct k_work_sync sync;

	/* Wait for a restart that is already executing: it uses s->pkg_buf. */
	k_work_cancel_delayable_sync(&s->restart_work, &sync);
	k_work_cancel_delayable_sync(&s->stable_work, &sync);
	if (s->state == CLUSTER_APP_RUNNING || s->state == CLUSTER_APP_FAULTED) {
		s->exiting = true;
		/* let a pending reclaim finish, or do it ourselves */
		if (k_work_is_pending(&s->reclaim_work)) {
			while (k_work_is_pending(&s->reclaim_work)) {
				k_sleep(K_MSEC(5));
			}
		} else {
			reclaim(s);
		}
	} else if (s->state == CLUSTER_APP_LOADED || s->state == CLUSTER_APP_WAIT_RESTART ||
		   s->state == CLUSTER_APP_CRASH_LOOP) {
		ext_partitions_remove(s);
		if (s->ext) {
			llext_unload(&s->ext);
			s->ext = NULL;
		}
		domain_teardown(s);
	}
	if (s->state != CLUSTER_APP_EMPTY && s->state != CLUSTER_APP_REJECTED) {
		set_state(s, CLUSTER_APP_STOPPED);
	}
	if (display_get_focus() == s) {
		display_set_focus(NULL);
	}
}

void app_unload(struct app_slot *s)
{
	app_stop(s);
	if (s->pkg_buf) {
		k_free(s->pkg_buf);
		s->pkg_buf = NULL;
		s->pkg_len = 0;
	}
	s->fault_count = 0;
	s->restart_count = 0;
	s->backoff_idx = 0;
	s->trial = false;
	memset(s->fault_times, 0, sizeof(s->fault_times));
	memset(&s->manifest, 0, sizeof(s->manifest));
	set_state(s, CLUSTER_APP_EMPTY);
}

/* ---------------------------------------------------------------------- */

/* Build a fresh memory domain for one app incarnation.  A reloaded llext must
 * land in pristine page tables: reusing the domain across reloads exercises the
 * arm64 globalize/privatize partition-churn path, which (on this Zephyr) can
 * leave the reloaded .text non-executable at EL0 -> instruction permission
 * fault.  Tearing the domain down and rebuilding it sidesteps that entirely;
 * the backported ASID-reuse and TLB-flush fixes (arch/arm64 mmu.c) make the
 * teardown/rebuild safe.
 */
static void domain_teardown(struct app_slot *s)
{
	if (s->domain_ready) {
		k_mem_domain_deinit(&s->domain);
		s->domain_ready = false;
	}
}

static void domain_setup(struct app_slot *s)
{
	k_mem_domain_init(&s->domain, 0, NULL);
	k_mem_domain_add_partition(&s->domain, s->heap_part);
	k_mem_domain_add_partition(&s->domain, s->surf_part);
#if Z_LIBC_PARTITION_EXISTS
	k_mem_domain_add_partition(&s->domain, &z_libc_partition);
#endif
	s->domain_ready = true;
}

static void slot_init(struct app_slot *s, int index, struct k_mem_partition *heap,
		      struct k_mem_partition *surf)
{
	s->index = (uint8_t)index;
	s->state = CLUSTER_APP_EMPTY;
	s->heap_part = heap;
	s->surf_part = surf;
	s->ctx = (struct cluster_app_context *)heap->start;
	s->heap_base = (uint8_t *)heap->start + ROUND_UP(sizeof(struct cluster_app_context), 64);
	s->heap_size = heap->size - ROUND_UP(sizeof(struct cluster_app_context), 64);
	s->surface = (uint16_t *)surf->start;
	s->surface_size = surf->size;
	k_event_init(&s->events);
	k_msgq_init(&s->input_q, s->input_q_buf, sizeof(struct cluster_input_event), 16);
	k_work_init(&s->reclaim_work, reclaim_work_fn);
	k_work_init(&s->touch_stop_work, touch_stop_work_fn);
	k_work_init(&s->touch_start_work, touch_start_work_fn);
	k_work_init_delayable(&s->restart_work, restart_work_fn);
	k_work_init_delayable(&s->stable_work, stable_work_fn);

	domain_setup(s);
}

int app_runtime_init(void)
{
	ARG_UNUSED(lock);
	slot_init(&slots[0], 0, &slot0_heap_part, &slot0_surf_part);
#if MCUI_MAX_APPS > 1
	slot_init(&slots[1], 1, &slot1_heap_part, &slot1_surf_part);
#endif
	LOG_INF("app runtime: %d slots, heap %u B, surface %u B, %d threads/app", MCUI_MAX_APPS,
		CONFIG_MCUI_APP_HEAP_MAX, CONFIG_MCUI_SURFACE_BYTES, MCUI_MAX_APP_THREADS);
	return 0;
}

/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Capability API implementation.  z_impl_* run in kernel mode on behalf of
 * the calling app thread; z_vrfy_* validate every pointer the app passes
 * before anything is touched.  A bad pointer is a kernel oops, which the
 * fatal handler turns into "terminate this app".
 */

#include "supervisor.h"
#include <mcui/app_api.h>
#include <zephyr/internal/syscall_handler.h>
#include <zephyr/logging/log.h>
#include <string.h>
#include <errno.h>

LOG_MODULE_REGISTER(app_api, CONFIG_MCUI_LOG_LEVEL);

#define CUR_OR_FAIL(cap)                                                                  \
	struct app_slot *s = app_slot_current();                                          \
	if (s == NULL) {                                                                  \
		return -ESRCH;                                                            \
	}                                                                                 \
	if (!app_has_cap(s, (cap))) {                                                     \
		return -EPERM;                                                            \
	}

/* ---- display ---- */

int z_impl_mcui_surface_get(struct cluster_surface_info *info)
{
	CUR_OR_FAIL(CLUSTER_CAP_DISPLAY);
	if (s->surface_size == 0) {
		return -ENODEV;
	}
	info->pixels = s->surface;
	info->width = PLAT_DISPLAY_W;
	info->height = MIN(PLAT_DISPLAY_H, s->surface_size / (PLAT_DISPLAY_W * 2));
	info->stride_bytes = PLAT_DISPLAY_W * 2;
	info->format = CLUSTER_PIXFMT_RGB565;
	info->size_bytes = s->surface_size;
	return 0;
}

static inline int z_vrfy_mcui_surface_get(struct cluster_surface_info *info)
{
	struct cluster_surface_info tmp;
	int rc = z_impl_mcui_surface_get(&tmp);

	if (rc == 0) {
		K_OOPS(k_usermode_to_copy(info, &tmp, sizeof(tmp)));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_surface_get_mrsh.c>

int z_impl_mcui_surface_present(uint32_t frame_seq)
{
	CUR_OR_FAIL(CLUSTER_CAP_DISPLAY);
	display_on_present(s, frame_seq);
	return 0;
}

static inline int z_vrfy_mcui_surface_present(uint32_t frame_seq)
{
	return z_impl_mcui_surface_present(frame_seq);
}
#include <zephyr/syscalls/mcui_surface_present_mrsh.c>

/* ---- input ---- */

int z_impl_mcui_input_read(struct cluster_input_event *ev)
{
	CUR_OR_FAIL(CLUSTER_CAP_INPUT);
	return k_msgq_get(&s->input_q, ev, K_NO_WAIT) == 0 ? 1 : 0;
}

static inline int z_vrfy_mcui_input_read(struct cluster_input_event *ev)
{
	struct cluster_input_event tmp;
	int rc = z_impl_mcui_input_read(&tmp);

	if (rc == 1) {
		K_OOPS(k_usermode_to_copy(ev, &tmp, sizeof(tmp)));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_input_read_mrsh.c>

/* ---- sensors ---- */

int z_impl_mcui_sensor_read(uint32_t id, struct cluster_sensor_value *out)
{
	CUR_OR_FAIL(CLUSTER_CAP_SENSOR);
	if (id >= CLUSTER_SENSOR_COUNT) {
		return -EINVAL;
	}
	struct cluster_snapshot snap;

	platform_link_get_snapshot(&snap);
	memcpy(out, &snap.sensors[id], sizeof(*out));
	return 0;
}

static inline int z_vrfy_mcui_sensor_read(uint32_t id, struct cluster_sensor_value *out)
{
	struct cluster_sensor_value tmp;
	int rc = z_impl_mcui_sensor_read(id, &tmp);

	if (rc == 0) {
		K_OOPS(k_usermode_to_copy(out, &tmp, sizeof(tmp)));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_sensor_read_mrsh.c>

int z_impl_mcui_snapshot_read(struct cluster_snapshot *out)
{
	CUR_OR_FAIL(CLUSTER_CAP_SENSOR);
	platform_link_get_snapshot(out);
	return 0;
}

static inline int z_vrfy_mcui_snapshot_read(struct cluster_snapshot *out)
{
	struct cluster_snapshot tmp;
	int rc = z_impl_mcui_snapshot_read(&tmp);

	if (rc == 0) {
		K_OOPS(k_usermode_to_copy(out, &tmp, sizeof(tmp)));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_snapshot_read_mrsh.c>

int z_impl_mcui_ecg_read(struct cluster_ecg_block *out)
{
	CUR_OR_FAIL(CLUSTER_CAP_SENSOR);
	return platform_link_ecg_read(&s->ecg_cursor, out);
}

static inline int z_vrfy_mcui_ecg_read(struct cluster_ecg_block *out)
{
	struct cluster_ecg_block tmp;
	int rc = z_impl_mcui_ecg_read(&tmp);

	if (rc == 1) {
		K_OOPS(k_usermode_to_copy(out, &tmp, sizeof(tmp)));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_ecg_read_mrsh.c>

/* ---- storage ---- */

#define STORE_KEY_MAX 16
#define STORE_VAL_MAX 512

static bool key_ok(const char *k)
{
	size_t n = strlen(k);

	if (n == 0 || n > STORE_KEY_MAX) {
		return false;
	}
	for (size_t i = 0; i < n; i++) {
		char c = k[i];

		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
		      c == '_' || c == '-')) {
			return false;
		}
	}
	return true;
}

int z_impl_mcui_store_read(const char *key, void *buf, size_t len)
{
	CUR_OR_FAIL(CLUSTER_CAP_STORAGE);
	if (!key_ok(key) || len > STORE_VAL_MAX) {
		return -EINVAL;
	}
	if (!IS_ENABLED(CONFIG_MCUI_SD_STORE)) {
		return -ENOSYS;
	}
	return sd_store_data_read(s->manifest.app_id, key, buf, len);
}

static inline int z_vrfy_mcui_store_read(const char *key, void *buf, size_t len)
{
	char k[STORE_KEY_MAX + 1];
	uint8_t tmp[STORE_VAL_MAX];

	K_OOPS(k_usermode_string_copy(k, key, sizeof(k)));
	if (len > STORE_VAL_MAX) {
		return -EINVAL;
	}
	int rc = z_impl_mcui_store_read(k, tmp, len);

	if (rc > 0) {
		K_OOPS(k_usermode_to_copy(buf, tmp, (size_t)rc));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_store_read_mrsh.c>

int z_impl_mcui_store_write(const char *key, const void *buf, size_t len)
{
	CUR_OR_FAIL(CLUSTER_CAP_STORAGE);
	if (!key_ok(key) || len > STORE_VAL_MAX) {
		return -EINVAL;
	}
	if (!IS_ENABLED(CONFIG_MCUI_SD_STORE)) {
		return -ENOSYS;
	}
	return sd_store_data_write(s->manifest.app_id, key, buf, len);
}

static inline int z_vrfy_mcui_store_write(const char *key, const void *buf, size_t len)
{
	char k[STORE_KEY_MAX + 1];
	uint8_t tmp[STORE_VAL_MAX];

	K_OOPS(k_usermode_string_copy(k, key, sizeof(k)));
	if (len > STORE_VAL_MAX) {
		return -EINVAL;
	}
	K_OOPS(k_usermode_from_copy(tmp, buf, len));
	return z_impl_mcui_store_write(k, tmp, len);
}
#include <zephyr/syscalls/mcui_store_write_mrsh.c>

/* ---- time ---- */

int z_impl_mcui_time_get(uint64_t *mono_ms)
{
	CUR_OR_FAIL(CLUSTER_CAP_TIME);
	*mono_ms = (uint64_t)k_uptime_get();
	return 0;
}

static inline int z_vrfy_mcui_time_get(uint64_t *mono_ms)
{
	uint64_t t;
	int rc = z_impl_mcui_time_get(&t);

	if (rc == 0) {
		K_OOPS(k_usermode_to_copy(mono_ms, &t, sizeof(t)));
	}
	return rc;
}
#include <zephyr/syscalls/mcui_time_get_mrsh.c>

/* ---- log ---- */

#define LOG_MSG_MAX 120

int z_impl_mcui_log(const char *msg, size_t len)
{
	CUR_OR_FAIL(CLUSTER_CAP_LOG);
	int64_t now = k_uptime_get();

	if (now - s->log_window_ms >= 1000) {
		s->log_window_ms = now;
		s->log_tokens = CONFIG_MCUI_APP_LOG_RATE;
	}
	if (s->log_tokens == 0) {
		s->log_dropped++;
		return -EAGAIN;
	}
	s->log_tokens--;
	printk("[app:%s] %.*s\n", s->manifest.app_id, (int)MIN(len, LOG_MSG_MAX), msg);
	return 0;
}

static inline int z_vrfy_mcui_log(const char *msg, size_t len)
{
	char tmp[LOG_MSG_MAX];

	len = MIN(len, sizeof(tmp));
	K_OOPS(k_usermode_from_copy(tmp, msg, len));
	return z_impl_mcui_log(tmp, len);
}
#include <zephyr/syscalls/mcui_log_mrsh.c>

/* ---- wait ---- */

uint32_t z_impl_mcui_wait(uint32_t mask, uint32_t timeout_ms)
{
	struct app_slot *s = app_slot_current();

	if (s == NULL || s->state != CLUSTER_APP_RUNNING) {
		return 0;
	}
	mask |= CLUSTER_EV_TERMINATE;
	uint32_t ev = k_event_wait(&s->events, mask, false,
				   timeout_ms == UINT32_MAX ? K_FOREVER : K_MSEC(timeout_ms));

	if (ev) {
		/* consume everything but TERMINATE, which stays latched */
		k_event_clear(&s->events, ev & ~CLUSTER_EV_TERMINATE);
	}
	return ev;
}

static inline uint32_t z_vrfy_mcui_wait(uint32_t mask, uint32_t timeout_ms)
{
	return z_impl_mcui_wait(mask, timeout_ms);
}
#include <zephyr/syscalls/mcui_wait_mrsh.c>

/* ---- gpu ---- */

int z_impl_mcui_gpu_ctx_create(void)
{
	CUR_OR_FAIL(CLUSTER_CAP_GPU);
	return gpu_ctx_create(s);
}

static inline int z_vrfy_mcui_gpu_ctx_create(void)
{
	return z_impl_mcui_gpu_ctx_create();
}
#include <zephyr/syscalls/mcui_gpu_ctx_create_mrsh.c>

int z_impl_mcui_gpu_ctx_destroy(uint32_t ctx)
{
	CUR_OR_FAIL(CLUSTER_CAP_GPU);
	return gpu_ctx_destroy(s, ctx);
}

static inline int z_vrfy_mcui_gpu_ctx_destroy(uint32_t ctx)
{
	return z_impl_mcui_gpu_ctx_destroy(ctx);
}
#include <zephyr/syscalls/mcui_gpu_ctx_destroy_mrsh.c>

int z_impl_mcui_gpu_submit(uint32_t ctx, const struct cluster_gpu_cmd *cmds, uint32_t count)
{
	CUR_OR_FAIL(CLUSTER_CAP_GPU);
	return gpu_submit(s, ctx, cmds, count);
}

static struct cluster_gpu_cmd gpu_staging[MCUI_MAX_APPS][CLUSTER_GPU_MAX_CMDS];

static inline int z_vrfy_mcui_gpu_submit(uint32_t ctx, const struct cluster_gpu_cmd *cmds,
					   uint32_t count)
{
	struct app_slot *s = app_slot_current();

	if (s == NULL) {
		return -ESRCH;
	}
	if (count > CLUSTER_GPU_MAX_CMDS) {
		return -E2BIG;
	}
	K_OOPS(k_usermode_from_copy(gpu_staging[s->index], cmds, count * sizeof(*cmds)));
	return z_impl_mcui_gpu_submit(ctx, gpu_staging[s->index], count);
}
#include <zephyr/syscalls/mcui_gpu_submit_mrsh.c>

/* ---- threads ---- */

int z_impl_mcui_thread_create(mcui_thread_fn_t fn, void *arg)
{
	CUR_OR_FAIL(CLUSTER_CAP_THREADS);
	return app_thread_spawn(s, fn, arg);
}

static inline int z_vrfy_mcui_thread_create(mcui_thread_fn_t fn, void *arg)
{
	return z_impl_mcui_thread_create(fn, arg);
}
#include <zephyr/syscalls/mcui_thread_create_mrsh.c>

/* ---- exit ---- */

void z_impl_mcui_exit(int code)
{
	struct app_slot *s = app_slot_current();

	if (s == NULL) {
		k_thread_abort(k_current_get());
		return;
	}
	app_exit_current(s, code);
}

static inline void z_vrfy_mcui_exit(int code)
{
	z_impl_mcui_exit(code);
}
#include <zephyr/syscalls/mcui_exit_mrsh.c>

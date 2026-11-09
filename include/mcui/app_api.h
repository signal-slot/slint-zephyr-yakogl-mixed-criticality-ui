/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * Capability API: the only way an unprivileged application can reach
 * the platform.  Every call is a Zephyr system call; the Supervisor checks
 * the calling thread's app slot and the capabilities granted to it before
 * doing anything.  Calls the app is not entitled to fail with -EPERM.
 */
#ifndef MCUI_APP_API_H_
#define MCUI_APP_API_H_

#include <zephyr/kernel.h>
#include <zephyr/toolchain.h>
#include <cluster/abi.h>
#include <cluster/ipc.h>

#ifdef __cplusplus
extern "C" {
#endif

/* Display (CLUSTER_CAP_DISPLAY) */
__syscall int mcui_surface_get(struct cluster_surface_info *info);
__syscall int mcui_surface_present(uint32_t frame_seq);

/* Input (CLUSTER_CAP_INPUT): returns 1 and fills ev, 0 when the queue is empty */
__syscall int mcui_input_read(struct cluster_input_event *ev);

/* Read-only platform data (CLUSTER_CAP_SENSOR) */
__syscall int mcui_sensor_read(uint32_t id, struct cluster_sensor_value *out);
__syscall int mcui_snapshot_read(struct cluster_snapshot *out);
__syscall int mcui_ecg_read(struct cluster_ecg_block *out);

/* Persistent per-app store (CLUSTER_CAP_STORAGE) */
__syscall int mcui_store_read(const char *key, void *buf, size_t len);
__syscall int mcui_store_write(const char *key, const void *buf, size_t len);

/* Time (CLUSTER_CAP_TIME) */
__syscall int mcui_time_get(uint64_t *mono_ms);

/* Log (CLUSTER_CAP_LOG) */
__syscall int mcui_log(const char *msg, size_t len);

/* Wait for any of the events in mask; returns the events that fired (0 on timeout). */
__syscall uint32_t mcui_wait(uint32_t mask, uint32_t timeout_ms);

/* GPU service (CLUSTER_CAP_GPU) */
__syscall int mcui_gpu_ctx_create(void);
__syscall int mcui_gpu_ctx_destroy(uint32_t ctx);
__syscall int mcui_gpu_submit(uint32_t ctx, const struct cluster_gpu_cmd *cmds, uint32_t count);

/* Threads (CLUSTER_CAP_THREADS) */
typedef void (*mcui_thread_fn_t)(void *arg);
__syscall int mcui_thread_create(mcui_thread_fn_t fn, void *arg);

/* Terminate the calling application.  Never returns. */
__syscall void mcui_exit(int code);

#ifdef __cplusplus
}
#endif

#include <zephyr/syscalls/app_api.h>

#endif /* MCUI_APP_API_H_ */

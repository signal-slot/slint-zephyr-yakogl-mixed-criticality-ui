/* SPDX-License-Identifier: Apache-2.0
 *
 * Out-of-line wrappers around the capability system calls for languages that
 * cannot use Zephyr's inline syscall stubs (Rust).  Linked into the same
 * relocatable object as the app.
 */
#include "mcui_app.h"

void rt_heap_init(const struct cluster_app_context *ctx)
{
	mcui_heap_init(ctx);
}

int rt_surface_get(struct cluster_surface_info *info)
{
	return mcui_surface_get(info);
}

int rt_surface_present(uint32_t seq)
{
	return mcui_surface_present(seq);
}

int rt_input_read(struct cluster_input_event *ev)
{
	return mcui_input_read(ev);
}

int rt_sensor_read(uint32_t id, struct cluster_sensor_value *out)
{
	return mcui_sensor_read(id, out);
}

int rt_snapshot_read(struct cluster_snapshot *out)
{
	return mcui_snapshot_read(out);
}

int rt_ecg_read(struct cluster_ecg_block *out)
{
	return mcui_ecg_read(out);
}

uint64_t rt_time_get(void)
{
	uint64_t t = 0;

	(void)mcui_time_get(&t);
	return t;
}

uint32_t rt_wait(uint32_t mask, uint32_t timeout_ms)
{
	return mcui_wait(mask, timeout_ms);
}

int rt_log(const char *msg, size_t len)
{
	return mcui_log(msg, len);
}

int rt_gpu_ctx_create(void)
{
	return mcui_gpu_ctx_create();
}

int rt_gpu_submit(uint32_t ctx, const struct cluster_gpu_cmd *cmds, uint32_t n)
{
	return mcui_gpu_submit(ctx, cmds, n);
}

/* SPDX-License-Identifier: Apache-2.0 */
/* requests services its manifest does not grant */
#include <mcui_app.h>
int cluster_app_main(const struct cluster_app_context *ctx)
{
	struct cluster_surface_info s;
	struct cluster_sensor_value v;
	uint64_t t;
	mcui_heap_init(ctx);
	int a = mcui_surface_get(&s);
	int b = mcui_sensor_read(CLUSTER_SENSOR_FUEL_ML, &v);
	int c = mcui_gpu_ctx_create();
	int d = mcui_store_write("k", "v", 1);
	int e = mcui_time_get(&t);
	mcui_logf("nocap: surface=%d sensor=%d gpu=%d store=%d time=%d", a, b, c, d, e);
	return (a == -1 && b == -1 && c == -1 && d == -1 && e == 0) ? 42 : 1;
}

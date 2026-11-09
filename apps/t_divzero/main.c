/* SPDX-License-Identifier: Apache-2.0 */
/* checked division by a zero read from a sensor */
#include <mcui_app.h>
int cluster_app_main(const struct cluster_app_context *ctx)
{
	struct cluster_sensor_value fuel = {0};
	mcui_heap_init(ctx);
	mcui_sensor_read(CLUSTER_SENSOR_FUEL_ML, &fuel);
	int32_t r = mcui_div(1000000, fuel.value);
	mcui_logf("divzero: 1000000 / fuel(%d) = %d", fuel.value, r);
	return 0;
}

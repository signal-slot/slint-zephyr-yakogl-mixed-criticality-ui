/* SPDX-License-Identifier: Apache-2.0 */
/* unbounded recursion driven by run-time data */
#include <mcui_app.h>
static int (*volatile again)(int, volatile char *);
static int recurse(int n, volatile char *pad)
{
	volatile char buf[256];
	buf[0] = (char)n;
	buf[255] = pad ? pad[0] : 0;
	return again(n + 1, buf) + buf[0];
}
int cluster_app_main(const struct cluster_app_context *ctx)
{
	mcui_heap_init(ctx);
	mcui_logf("stackoverflow: recursing");
	again = recurse;
	return again(0, NULL);
}

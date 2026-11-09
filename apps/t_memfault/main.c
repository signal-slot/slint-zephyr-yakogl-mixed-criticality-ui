/* SPDX-License-Identifier: Apache-2.0 */
/* writes through a wild pointer after 3 frames */
#include <mcui_app.h>
int cluster_app_main(const struct cluster_app_context *ctx)
{
	mcui_heap_init(ctx);
	mcui_logf("memfault: will dereference an unmapped address");
	for (int i = 0; i < 3; i++) {
		mcui_wait(CLUSTER_EV_VSYNC, 50);
	}
	volatile uint32_t *p = (volatile uint32_t *)0x10;
	*p = 0xdeadbeef;
	mcui_logf("memfault: UNREACHABLE");
	return 0;
}

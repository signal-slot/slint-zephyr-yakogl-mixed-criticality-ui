/* SPDX-License-Identifier: Apache-2.0 */
/* exits cleanly right away */
#include <mcui_app.h>
int cluster_app_main(const struct cluster_app_context *ctx)
{
	mcui_heap_init(ctx);
	mcui_logf("exit: bye");
	return 7;
}

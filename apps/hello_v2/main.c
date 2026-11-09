/* SPDX-License-Identifier: Apache-2.0
 *
 * hello: minimal platform app.  Draws a moving bar and logs once a second.
 */
#include <mcui_app.h>

int cluster_app_main(const struct cluster_app_context *ctx)
{
	struct cluster_surface_info surf;
	uint32_t frame = 0;

	mcui_heap_init(ctx);
	mcui_logf("hello v%u.%u.%u starting (restart %u, last fault %u)", ctx->version[0],
		    ctx->version[1], ctx->version[2], ctx->restart_count, ctx->last_fault_reason);

	if (mcui_surface_get(&surf) != 0) {
		mcui_logf("no display capability");
		return 1;
	}

	for (;;) {
		uint32_t ev = mcui_wait(CLUSTER_EV_VSYNC | CLUSTER_EV_INPUT | CLUSTER_EV_TERMINATE, 100);
		struct cluster_input_event in;

		if (ev & CLUSTER_EV_TERMINATE) {
			mcui_logf("terminate requested");
			return 0;
		}
		while (mcui_input_read(&in) == 1) {
			mcui_logf("touch type %u at %d,%d", in.type, in.x, in.y);
		}
		mcui_fill(&surf, MCUI_RGB(20, 30, 60));
		int x = (int)((frame * 8) % surf.width);

		mcui_fill_rect(&surf, x, 300, 64, 64, MCUI_RGB(80, 200, 255));
		mcui_text(&surf, 32, 200, 4, MCUI_RGB(255, 255, 255), "HELLO APP");
		mcui_surface_present(frame);
		if (frame % 30 == 0) {
			uint64_t t = 0;

			mcui_time_get(&t);
			mcui_logf("frame %u t=%u ms", frame, (unsigned)t);
		}
		frame++;
	}
}

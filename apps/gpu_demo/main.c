/* SPDX-License-Identifier: Apache-2.0
 *
 * gpu_demo: draws its frame with the GPU service commands only (no CPU
 * drawing): a background gradient, a gauge ring with a sweeping needle and
 * a moving box. On the Verdin the commands run on the PowerVR GPU through
 * YakoGL; on QEMU the CPU reference backend draws the same.
 */
#include <mcui_app.h>

int cluster_app_main(const struct cluster_app_context *ctx)
{
	struct cluster_surface_info surf;
	struct cluster_gpu_cmd cmds[8];
	int gpu;
	uint32_t frame = 0;

	mcui_heap_init(ctx);
	if (mcui_surface_get(&surf) != 0) {
		mcui_logf("no display capability");
		return 1;
	}
	gpu = mcui_gpu_ctx_create();
	if (gpu < 0) {
		mcui_logf("no GPU context (%d)", gpu);
		return 1;
	}
	mcui_logf("gpu_demo: %ux%u surface, GPU context %d", surf.width, surf.height, gpu);
	for (;;) {
		uint32_t ev = mcui_wait(CLUSTER_EV_VSYNC | CLUSTER_EV_TERMINATE, 33);
		int sweep = (int)(frame * 3 % 270);       /* needle angle over the gauge */
		int box = (int)((frame * 4) % (surf.width - 64));
		int n = 0;

		if (ev & CLUSTER_EV_TERMINATE) {
			break;
		}
		cmds[n++] = (struct cluster_gpu_cmd){ CLUSTER_GPU_OP_CLEAR, { MCUI_RGB(8, 12, 32) } };
		cmds[n++] = (struct cluster_gpu_cmd){ CLUSTER_GPU_OP_GRADIENT_V,
						     { 0, (int)surf.height, MCUI_RGB(30, 60, 120), MCUI_RGB(0, 0, 0) } };
		/* gauge: a 270 degree ring from 135 to 405 degrees, and the needle */
		cmds[n++] = (struct cluster_gpu_cmd){ CLUSTER_GPU_OP_ARC,
						     { 512, 330, 220, 135, 45, MCUI_RGB(200, 200, 200) } };
		cmds[n++] = (struct cluster_gpu_cmd){ CLUSTER_GPU_OP_ARC,
						     { 512, 330, 200, 135, 135 + sweep, MCUI_RGB(255, 160, 0) } };
		{
			/* needle end point from a small integer sin/cos table would do;
			 * a 5-degree resolution polygon of the arc is good enough here */
			int a = 135 + sweep;
			static const int16_t cos_t[72] = {
				1000, 996, 985, 966, 940, 906, 866, 819, 766, 707, 643, 574, 500, 423, 342, 259, 174, 87,
				0, -87, -174, -259, -342, -423, -500, -574, -643, -707, -766, -819, -866, -906, -940, -966, -985, -996,
				-1000, -996, -985, -966, -940, -906, -866, -819, -766, -707, -643, -574, -500, -423, -342, -259, -174, -87,
				0, 87, 174, 259, 342, 423, 500, 574, 643, 707, 766, 819, 866, 906, 940, 966, 985, 996 };
			int i = ((a % 360) + 360) % 360 / 5;
			int cx = 512, cy = 330;
			int ex = cx + (180 * cos_t[i]) / 1000, ey = cy + (180 * cos_t[(i + 54) % 72]) / 1000;

			cmds[n++] = (struct cluster_gpu_cmd){ CLUSTER_GPU_OP_LINE, { cx, cy, ex, ey, MCUI_RGB(255, 40, 40) } };
		}
		cmds[n++] = (struct cluster_gpu_cmd){ CLUSTER_GPU_OP_FILL_RECT,
						     { box, 520, 64, 48, MCUI_RGB(80, 200, 255) } };
		if (mcui_gpu_submit((uint32_t)gpu, cmds, (uint32_t)n) != 0) {
			mcui_logf("gpu submit failed");
			return 1;
		}
		mcui_surface_present(frame);
		if (frame % 120 == 0) {
			uint64_t t = 0;

			mcui_time_get(&t);
			mcui_logf("frame %u t=%u ms", frame, (unsigned)t);
		}
		frame++;
	}
	return 0;
}

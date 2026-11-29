/* SPDX-License-Identifier: Apache-2.0 */
/*
 * The Verdin iMX95's panel scanned by the A55 itself (scanout_imx95.c,
 * CONFIG_MCUI_SCANOUT_IMX95): the stub link's frames on the X12 LVDS
 * display through yakogl's display path. No M7, no safety layer.
 */
#ifndef MCUI_SCANOUT_IMX95_H_
#define MCUI_SCANOUT_IMX95_H_

#include <stdint.h>
#include <cluster/ipc.h>

struct scanout_imx95_stats {
	uint32_t shown;   /* frames the DPU took */
	uint32_t refused; /* frames of another size or format, or no memory */
	uint32_t failed;  /* frames the display returned an error for */
	int last_rc;      /* the last such error */
};

/* The rich UI's scan-out buffers: up to max physical addresses of
 * 1280x800 XRGB8888 buffers in the GPU's window memory. The count, or a
 * negative errno. */
int scanout_imx95_buffers(uint64_t *pa, unsigned int max);
/* Shows the frame (or black when it hides the plane) and returns once the
 * DPU has taken it. The first call brings the panel up. */
void scanout_imx95_frame(const struct cluster_frame *f);
/* The number of the frame on the panel, 0 before the first. */
uint32_t scanout_imx95_seq_shown(void);
void scanout_imx95_get_stats(struct scanout_imx95_stats *out);

#endif

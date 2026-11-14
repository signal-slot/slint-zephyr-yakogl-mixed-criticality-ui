/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * The panel of the Verdin iMX8M Plus, brought up from cold by the A53 and
 * left dark for the M7 (panel_imx8mp.c, CONFIG_MCUI_PANEL_COLD).
 */
#ifndef MCUI_PANEL_IMX8MP_H_
#define MCUI_PANEL_IMX8MP_H_

#include <stdint.h>

enum sup_panel {
	SUP_PANEL_PENDING = 0, /* the bring-up has not finished (or not begun) */
	SUP_PANEL_RUNNING,     /* the chain is up and the LCDIF scans; backlight off */
	SUP_PANEL_FAILED,      /* the bring-up returned an error: nothing scans */
};

/* Where the bring-up stands. Any thread, any time after PRE_KERNEL. */
enum sup_panel sup_panel_state(void);

/* What the bring-up returned (0, or the display driver's negative errno) and
 * how long it took, once it is no longer pending. */
int sup_panel_result(uint32_t *took_ms);

/*
 * The backlight question is settled: either the M7 has a frame on the panel
 * (it lit the backlight itself, and this only cancels the display driver's
 * timer), or there will be no M7 (and this lights the panel on the black
 * buffer the bring-up left the LCDIF scanning). Thread context.
 */
void sup_panel_backlight_settled(void);

#endif /* MCUI_PANEL_IMX8MP_H_ */

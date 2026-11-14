/*
 * SPDX-License-Identifier: Apache-2.0
 *
 * WDOG1 of the i.MX 8M Plus, armed and fed by the Supervisor
 * (wdog_imx.c, CONFIG_MCUI_IMX_WDOG).
 */
#ifndef MCUI_WDOG_IMX_H_
#define MCUI_WDOG_IMX_H_

/* One line, once, about what the arming found and left: from the
 * Supervisor's main loop (a line is 7 ms on the console, and the arming is
 * the second thing this image does). */
void wdog_imx_report(void);

#endif /* MCUI_WDOG_IMX_H_ */

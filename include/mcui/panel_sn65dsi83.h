/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_PANEL_SN65DSI83_H_
#define MCUI_PANEL_SN65DSI83_H_
#include <zephyr/device.h>
int panel_sn65dsi83_status(const struct device *dev, uint8_t *status);
#endif

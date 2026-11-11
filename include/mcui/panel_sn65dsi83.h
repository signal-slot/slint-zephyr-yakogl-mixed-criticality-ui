/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_PANEL_SN65DSI83_H_
#define MCUI_PANEL_SN65DSI83_H_
#include <zephyr/device.h>
int panel_sn65dsi83_status(const struct device *dev, uint8_t *status);
/* The backlight enable pin (backlight-gpios), on or off. A register write: it
 * may be called from an interrupt. -ENOTSUP without the pin. Without
 * CONFIG_MCUI_PANEL_SN65DSI83_BACKLIGHT_AT_INIT nothing else switches it on. */
int panel_sn65dsi83_backlight(const struct device *dev, bool on);
#endif

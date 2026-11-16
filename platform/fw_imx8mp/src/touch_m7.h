/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_TOUCH_M7_H_
#define MCUI_TOUCH_M7_H_
#include <stdbool.h>
#include <stdint.h>
/* Initialise I2C2 and the ILI2132 (deferred devices); idempotent. 0 or -errno;
 * call only after the A53 image is done with I2C2 (src/touch_m7.c). */
int touch_m7_start(void);
/* The last INPUT_BTN_TOUCH value: a finger is on the screen. */
bool touch_m7_pressed(void);
/* The last position the controller reported (INPUT_ABS_X/Y). */
void touch_m7_pos(int32_t *x, int32_t *y);
/* Press/release transitions seen so far. */
uint32_t touch_m7_edges(void);
/* touch_m7_start()'s result: 1 before it ran, else 0 or -errno. */
int touch_m7_start_result(void);
#endif /* MCUI_TOUCH_M7_H_ */

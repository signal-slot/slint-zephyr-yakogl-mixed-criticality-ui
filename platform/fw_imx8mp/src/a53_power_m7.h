/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_A53_POWER_M7_H_
#define MCUI_A53_POWER_M7_H_
#include <stdbool.h>
#include <stdint.h>
/* SRC_GPR10 = 0x5555 and the power page's M7 fields; call once at start. */
void a53_power_m7_init(void);
/* Every loop pass: the touch-driven DOWN / UP state machine. */
void a53_power_m7_poll(uint64_t now_ms);
/* True from DOWN until the restarted image says it runs: use no A53 frame. */
bool a53_power_m7_a53_down(void);
/* The system counter (main.c), the boot timeline's clock. */
uint64_t m7_sysctr_now(void);
#endif /* MCUI_A53_POWER_M7_H_ */

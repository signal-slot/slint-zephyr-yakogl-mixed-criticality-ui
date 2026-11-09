/* SPDX-License-Identifier: Apache-2.0 */
#ifndef MCUI_M7_MPU_H_
#define MCUI_M7_MPU_H_

/*
 * Log the MPU regions and the cache state that src/m7_mpu.c programmed. It
 * runs at PRE_KERNEL_1 priority 0, before the console exists, so main() asks
 * for the report once the log is up.
 */
void m7_mpu_report(void);

#endif /* MCUI_M7_MPU_H_ */

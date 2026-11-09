/* SPDX-License-Identifier: Apache-2.0 */
#ifndef DDR_PROBE_H_
#define DDR_PROBE_H_

#include <stdint.h>

/* Returns the number of errors (0 = pass); prints [DDR] lines. */
uint32_t ddr_probe_run(void);

#endif

/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdint.h>
uint32_t sys_read32(uintptr_t a);
void sys_write32(uint32_t v, uintptr_t a);

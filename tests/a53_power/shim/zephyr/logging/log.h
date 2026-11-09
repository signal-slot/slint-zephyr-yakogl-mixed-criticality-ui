/* SPDX-License-Identifier: Apache-2.0 */
#pragma once
#include <stdio.h>
#define LOG_MODULE_REGISTER(...)
#define LOG_INF(...) (printf("  inf: " __VA_ARGS__), printf("\n"))
#define LOG_WRN(...) (printf("  wrn: " __VA_ARGS__), printf("\n"))
#define LOG_ERR(...) (printf("  err: " __VA_ARGS__), printf("\n"))

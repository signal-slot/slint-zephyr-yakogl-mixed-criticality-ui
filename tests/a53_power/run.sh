#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host test of platform/fw_imx8mp/src/a53_power_m7.c (no Zephyr; shims in shim/).
set -e
d=$(dirname "$0"); r=$(cd "$d/../.." && pwd); o=${TMPDIR:-/tmp}/a53_power_test.$$
cc -std=c11 -Wall -Wextra -Werror -I"$d/shim" -I"$r/include" -I"$r/platform/fw_imx8mp/src" \
	"$d/main.c" "$r/platform/fw_imx8mp/src/a53_power_m7.c" -o "$o"
"$o"; rc=$?; rm -f "$o"; exit $rc

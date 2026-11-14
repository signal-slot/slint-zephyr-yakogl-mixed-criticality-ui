#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Host test of supervisor/core/spl_stamps.h (no Zephyr): the SPL's stamp table
# (include/cluster/spl_stamps.h) as the "[YKTL] spl" lines.
#
#   tests/spl_stamps/run.sh
set -e
d=$(dirname "$0"); r=$(cd "$d/../.." && pwd); o=${TMPDIR:-/tmp}/spl_stamps_test.$$
cc -std=c11 -Wall -Wextra -Werror -I"$r/include" -I"$r/supervisor/core" "$d/main.c" -o "$o"
"$o"; rc=$?; rm -f "$o"; exit $rc

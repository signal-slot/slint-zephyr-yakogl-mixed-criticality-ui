#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run all test suites with twister. Source scripts/env.sh first.
set -euo pipefail
: "${MCUI_ROOT:?source scripts/env.sh first}"
X=()
[ -n "${MCUI_EXTRA_MODULES:-}" ] && X=(-x=ZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES")
cd "$ZEPHYR_WORKSPACE"
west twister -T "$MCUI_ROOT/tests" -p qemu_cortex_a53 -p native_sim -O "${1:-$MCUI_ROOT/twister-out}" -v "${X[@]}"

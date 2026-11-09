#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build every image of the PoC. Source scripts/env.sh first.
set -euo pipefail
: "${MCUI_ROOT:?source scripts/env.sh first}"
OUT=${1:-$MCUI_ROOT/build}
X=()
[ -n "${MCUI_EXTRA_MODULES:-}" ] && X=(-- -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES")
west build -p always -b qemu_cortex_a53 -d "$OUT/sup" "$MCUI_ROOT/supervisor" "${X[@]}"
west build -p always -b qemu_cortex_r5 -d "$OUT/fw_r5" "$MCUI_ROOT/platform/fw"
# The Verdin boards and the AM62P54 SoC are yakogl's (its driver/ module):
# the board images need YAKOGL_DIR (scripts/env.sh puts it in the module list).
if [ -n "${YAKOGL_DIR:-}" ]; then
  west build -p always -b verdin_am62p/am62p54/mcu_r5f0_0 -d "$OUT/fw_verdin" "$MCUI_ROOT/platform/fw" "${X[@]}"
  # Without yakogl's PowerVR firmware blob (gitignored, docs/build.md) the
  # Supervisor is built with the software GPU service.
  G=()
  [ -f "$YAKOGL_DIR/driver/src/fw/pvr_fw_blob.h" ] || G=(-DCONFIG_YAKOGL=n -DCONFIG_YAKOGL_DRV_GPU_PVR=n)
  west build -p always -b verdin_am62p/am62p54/a53 -d "$OUT/sup_verdin" "$MCUI_ROOT/supervisor" "${X[@]}" "${G[@]}"
else
  echo "YAKOGL_DIR is unset: the verdin_am62p images are skipped" >&2
fi
echo "images:"; ls -la "$OUT"/*/zephyr/zephyr.elf "$OUT"/sup/apps/*.pkg

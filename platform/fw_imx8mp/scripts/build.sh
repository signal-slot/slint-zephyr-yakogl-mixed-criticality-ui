#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Build the M7 firmware and the Linux-side device tree overlay.
#
#   platform/fw_imx8mp/scripts/build.sh [build dir] [extra cmake args...]
#
# Anything after the build directory goes to CMake, which is how the route-3
# image is built (docs/step4-panel-takeover.md):
#
#   build.sh build/fw_imx8mp_takeover -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y
#
# Needs a Zephyr 4.4 west workspace (ZEPHYR_WORKSPACE), the Zephyr SDK
# (ZEPHYR_SDK_INSTALL_DIR, or Zephyr's own SDK lookup when unset), cargo with
# the thumbv7em-none-eabihf target, and a Slint checkout (MCUI_SLINT_DIR).
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
BUILD=${1:-$MCUI_ROOT/build/fw_imx8mp}
[ $# -gt 0 ] && shift
# west runs from the workspace, so a relative build directory would land there
# instead of where the caller meant it. Resolve it against the caller's cwd.
mkdir -p "$BUILD"
BUILD=$(CDPATH= cd -- "$BUILD" && pwd)
WS=${ZEPHYR_WORKSPACE:?set ZEPHYR_WORKSPACE to the Zephyr west workspace}

export ZEPHYR_BASE=${ZEPHYR_BASE:-$WS/zephyr}
[ -n "${ZEPHYR_SDK_INSTALL_DIR:-}" ] && export ZEPHYR_SDK_INSTALL_DIR
export ZEPHYR_TOOLCHAIN_VARIANT=${ZEPHYR_TOOLCHAIN_VARIANT:-zephyr}
export MCUI_SLINT_DIR=${MCUI_SLINT_DIR:?set MCUI_SLINT_DIR to a Slint checkout}

echo "### zephyr image -> $BUILD"
(cd "$WS" && west build -p always -b verdin_imx8mp/mimx8ml8/m7/ddr -d "$BUILD" \
	"$MCUI_ROOT/platform/fw_imx8mp" -- "$@")

echo "### device tree overlay -> $BUILD/mcui-imx8mp_hmp_overlay.dtbo"
dtc -@ -I dts -O dtb -o "$BUILD/mcui-imx8mp_hmp_overlay.dtbo" \
	"$MCUI_ROOT/platform/fw_imx8mp/dts/mcui-imx8mp_hmp_overlay.dts"

ls -l "$BUILD/zephyr/zephyr.elf" "$BUILD/mcui-imx8mp_hmp_overlay.dtbo"

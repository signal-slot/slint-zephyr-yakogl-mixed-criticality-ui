#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run a built Supervisor image on QEMU.
#   scripts/run-qemu.sh <build dir>                  serial console only
#   scripts/run-qemu.sh <build dir> --gui            plus the ramfb display window and a virtio tablet (build with gui.conf)
#   scripts/run-qemu.sh <build dir> --headless-gui   display device present, no window; QEMU monitor on tcp 127.0.0.1:4455
#                                                    QMP on 127.0.0.1:4457 (scripts/screenshot.sh, scripts/qemu-touch.sh)
set -euo pipefail
BUILD=${1:?build dir}; shift || true
MODE=${1:-}; [ -n "$MODE" ] && shift
ARGS=(-cpu cortex-a53 -machine virt,secure=on,gic-version=3 -net none -serial stdio -kernel "$BUILD/zephyr/zephyr.elf")
GUI=(-device ramfb -vga none -global virtio-mmio.force-legacy=false -device virtio-tablet-device,bus=virtio-mmio-bus.3)
case "$MODE" in
  --gui)          ARGS+=("${GUI[@]}" -display sdl,show-cursor=on -monitor none) ;;
  --headless-gui) ARGS+=("${GUI[@]}" -display none -monitor tcp:127.0.0.1:4455,server,nowait -qmp tcp:127.0.0.1:4457,server,nowait) ;;
  *)              ARGS+=(-nographic -monitor none) ;;
esac
exec qemu-system-aarch64 "${ARGS[@]}" "$@"

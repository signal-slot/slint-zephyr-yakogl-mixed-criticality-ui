#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build and sign one application out of tree, against an exported LLEXT EDK.
#
#   west build -b qemu_cortex_a53 -d build/sup supervisor -t llext-edk   # export the EDK once
#   tar -C build -xf build/sup/zephyr/llext-edk.tar.xz                    # -> build/llext-edk
#   sdk/build-app.sh apps/cluster build/llext-edk [out dir] [key.pem]
#
# The resulting <app_id>.pkg is what gets copied to the SD card
# (/apps/<app_id>/<a|b>/app.pkg).  Requires ZEPHYR_SDK_INSTALL_DIR.
set -euo pipefail
APP=${1:?app dir}; EDK=${2:?extracted llext-edk dir}; OUT=${3:-build/apps}; KEY=${4:-$("$(dirname "$0")/tools/devkey.sh")}
SDK=$(cd "$(dirname "$0")" && pwd)
: "${ZEPHYR_SDK_INSTALL_DIR:?set ZEPHYR_SDK_INSTALL_DIR}"
CC=$ZEPHYR_SDK_INSTALL_DIR/gnu/aarch64-zephyr-elf/bin/aarch64-zephyr-elf-gcc
LD=$ZEPHYR_SDK_INSTALL_DIR/gnu/aarch64-zephyr-elf/bin/aarch64-zephyr-elf-ld
NAME=$(python3 -c "import json,sys; print(json.load(open('$APP/app.json'))['app_id'])")
mkdir -p "$OUT"
EDK_ABS=$(cd "$EDK" && pwd)
# Makefile.cflags quotes every flag and refers to $(LLEXT_EDK_INSTALL_DIR); flatten both.
edk_var() { sed -n "s/^$1 *= *//p" "$EDK/Makefile.cflags" | tr -d '"' | sed "s|\$(LLEXT_EDK_INSTALL_DIR)|$EDK_ABS|g"; }
FLAGS="-Os -D__ZEPHYR_USER__ $(edk_var LLEXT_BASE_CFLAGS) $(edk_var LLEXT_ALL_INCLUDE_CFLAGS) $(edk_var LLEXT_GENERATED_IMACROS_CFLAGS)"
# Zephyr's EDK export (4.4) copies headers but not the *.inc files that the AArch64
# arch headers include; fall back to the Zephyr tree for those when available.
[ -n "${ZEPHYR_BASE:-}" ] && FLAGS="$FLAGS -I$ZEPHYR_BASE/include"
$CC $FLAGS -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
   -I"$SDK/runtime" -I"$SDK/../include" -c "$SDK/runtime/runtime.c" -o "$OUT/$NAME.runtime.o"
$CC $FLAGS -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns -fno-stack-protector \
   -I"$SDK/runtime" -I"$SDK/../include" -c "$APP/main.c" -o "$OUT/$NAME.main.o"
$LD -r -o "$OUT/$NAME.llext" "$OUT/$NAME.runtime.o" "$OUT/$NAME.main.o"
python3 "$SDK/tools/pkgtool.py" sign --key "$KEY" --manifest "$APP/app.json" --elf "$OUT/$NAME.llext" --out "$OUT/$NAME.pkg"

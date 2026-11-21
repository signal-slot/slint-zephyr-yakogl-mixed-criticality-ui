# SPDX-License-Identifier: Apache-2.0
# Source this file to build against a local Zephyr workspace.
#   ZEPHYR_WORKSPACE=<west workspace> source scripts/env.sh
#
# Variables (set them before sourcing; nothing here guesses a personal path):
#   ZEPHYR_WORKSPACE       required: the west workspace (holds zephyr/ and
#                          modules/)
#   ZEPHYR_SDK_INSTALL_DIR the Zephyr SDK; when unset, Zephyr's own lookup
#                          (CMake package registry, ~/zephyr-sdk-*) applies
#   FATFS_MODULE_DIR       the fatfs module (default:
#                          $ZEPHYR_WORKSPACE/modules/fs/fatfs)
#   YAKOGL_DIR             a checkout of https://github.com/signal-slot/yakogl:
#                          the GPU drivers (driver/) and YakoGL itself, needed
#                          only for the real-GPU builds (default: ../yakogl
#                          next to this repository, when it exists)
#   MCUI_SLINT_DIR       a Slint checkout, for the Slint firmware and apps
#   MCUI_HWLAYER_DIR     a hwlayer-manager checkout, for the MCU firmware
#                        (default: the workspace's modules/lib/hwlayer-manager,
#                        found by platform/fw/rust/hwlayer.cmake itself)
#   MCUI_EXTRA_MODULES   overrides the module list built from the above
if [ -z "${ZEPHYR_WORKSPACE:-}" ]; then
  echo "scripts/env.sh: set ZEPHYR_WORKSPACE to the west workspace first" >&2
  return 1 2>/dev/null || exit 1
fi
export ZEPHYR_WORKSPACE
export ZEPHYR_BASE="$ZEPHYR_WORKSPACE/zephyr"
export ZEPHYR_TOOLCHAIN_VARIANT=zephyr
[ -n "${ZEPHYR_SDK_INSTALL_DIR:-}" ] && export ZEPHYR_SDK_INSTALL_DIR
export MCUI_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
# Zephyr modules this repository needs and does not carry:
#  - fatfs
#  - the GPU drivers and YakoGL (a yakogl checkout: driver/ and the root)
_fatfs=${FATFS_MODULE_DIR:-$ZEPHYR_WORKSPACE/modules/fs/fatfs}
if [ -z "${YAKOGL_DIR:-}" ] && [ -d "$MCUI_ROOT/../yakogl" ]; then
  YAKOGL_DIR=$(cd "$MCUI_ROOT/../yakogl" && pwd)
fi
if [ -n "${YAKOGL_DIR:-}" ]; then
  export YAKOGL_DIR
  _mods="$_fatfs;$YAKOGL_DIR/driver;$YAKOGL_DIR"
else
  _mods="$_fatfs"
fi
export MCUI_EXTRA_MODULES="${MCUI_EXTRA_MODULES:-$_mods}"
# Zephyr's Rust support, when the workspace has it (west config
# manifest.project-filter +zephyr-lang-rust; west update). The Rust samples in
# yakogl take this path, and the zephyr crate's bindgen run needs a libclang.
_rust="$ZEPHYR_WORKSPACE/modules/lang/rust"
[ -d "$_rust" ] && export ZEPHYR_LANG_RUST_DIR="${ZEPHYR_LANG_RUST_DIR:-$_rust}"
# (A LIBCLANG_PATH already in the environment is kept. On a host that also has
# an Espressif toolchain, that variable often points at its xtensa clang, which
# may not know the aarch64 target: set it to a system llvm before building.)
if [ -z "${LIBCLANG_PATH:-}" ]; then
  for _d in /usr/lib/llvm/*/lib64 /usr/lib/llvm-*/lib /usr/lib64; do
    [ -e "$_d/libclang.so" ] && { export LIBCLANG_PATH="$_d"; break; }
  done
fi
unset _fatfs _mods _rust _d
[ -f "$ZEPHYR_WORKSPACE/.venv/bin/activate" ] && source "$ZEPHYR_WORKSPACE/.venv/bin/activate"
if [ -n "${MCUI_SLINT_DIR:-}" ]; then
  export MCUI_SLINT_DIR
else
  echo "scripts/env.sh: MCUI_SLINT_DIR is unset; the Slint builds need it" >&2
fi

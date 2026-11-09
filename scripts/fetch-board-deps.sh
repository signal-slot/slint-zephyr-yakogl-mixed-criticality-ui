#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Fetch and prepare what the board builds need besides the west workspace,
# none of which can be in this repository:
#
#   1. the PowerVR firmware the GPU driver boots (TI's DDK firmware for the
#      AM62P's BXS-4-64, rgx.fw.36.53.104.796), from TI's public graphics
#      release, checked against its SHA-256, turned into yakogl's
#      driver/src/fw/pvr_fw_blob.h with yakogl's driver/tools/mkfwblob.sh;
#   2. the no_std Slint tree and the no_std femtovg and glow crates the rich UI
#      links, recreated from upstream sources and yakogl's patches
#      (yakogl examples/nostd/README.md).
#
#   scripts/fetch-board-deps.sh <yakogl checkout> <work directory>
#
# Prints the CMake arguments for the rich UI build at the end. Running it a
# second time reuses what is already there.
set -euo pipefail

YK=$(cd "${1:?usage: $0 <yakogl checkout> <work directory>}" && pwd -P)
mkdir -p "${2:?usage: $0 <yakogl checkout> <work directory>}"
WORK=$(cd "$2" && pwd -P)
NOSTD=$YK/examples/nostd
[ -f "$NOSTD/slint-nostd.patch" ] || { echo "$YK: no examples/nostd/slint-nostd.patch: not a yakogl checkout" >&2; exit 1; }

# --- 1. PowerVR firmware ------------------------------------------------------
# TI's graphics binary release (ti-img-rogue-umlibs, the DDK 25.2 branch); the
# firmware is TI's and Imagination's and is downloaded, never redistributed.
# Not linux-firmware's powervr/rogue_36.53.104.796_v1.fw: that is the open
# driver's firmware, a different binary (yakogl driver/tools/mkfwblob.sh).
FW_URL='https://git.ti.com/cgit/graphics/ti-img-rogue-umlibs/plain/targetfs/am62p_linux/lws-generic/release/lib/firmware/rgx.fw.36.53.104.796?h=linuxws/scarthgap/k6.12/25.2.6850647'
FW_SHA256=32c8b3d7730a523bdf2e392c62a42bcb8c0bef725f6e89b05c06a7cc4ea9a406
fw=$WORK/rgx.fw.36.53.104.796
if ! echo "$FW_SHA256  $fw" | sha256sum -c --status 2>/dev/null; then
	curl -sSfL -o "$fw.part" "$FW_URL"
	echo "$FW_SHA256  $fw.part" | sha256sum -c --status ||
		{ echo "rgx.fw.36.53.104.796: SHA-256 differs from the one the boards ran" >&2; exit 1; }
	mv "$fw.part" "$fw"
fi
"$YK/driver/tools/mkfwblob.sh" "$fw"

# --- 2. no_std Slint, femtovg, glow --------------------------------------------
SLINT_REV=1007c032ca1573e60dce2113e802e0ccb91c2641
slint=$WORK/slint-nostd/slint
if [ ! -f "$slint/.nostd-applied" ]; then
	rm -rf "$slint"
	mkdir -p "$slint"
	git -C "$slint" init -q
	git -C "$slint" fetch -q --depth 1 https://github.com/slint-ui/slint.git "$SLINT_REV"
	git -C "$slint" checkout -q FETCH_HEAD
	(cd "$slint" && patch -s -p1 < "$NOSTD/slint-nostd.patch")
	touch "$slint/.nostd-applied"
fi

crate() { # name version
	local dir=$WORK/nostd/$1
	[ -f "$dir/.nostd-applied" ] && return 0
	rm -rf "$dir" "$WORK/nostd/$1-$2"
	mkdir -p "$WORK/nostd"
	curl -sSfL "https://static.crates.io/crates/$1/$1-$2.crate" | tar xz -C "$WORK/nostd"
	mv "$WORK/nostd/$1-$2" "$dir"
	(cd "$dir" && patch -s -p1 < "$NOSTD/$1-$2-nostd.patch")
	touch "$dir/.nostd-applied"
}
crate femtovg 0.26.0
crate glow 0.18.0
cp "$NOSTD/nostd-workspace.Cargo.toml" "$WORK/nostd/Cargo.toml"

echo
echo "ready. The rich UI build takes:"
echo "  -DSLINT_NOSTD_DIR=$slint -DNOSTD_PATCH_DIR=$WORK/nostd"

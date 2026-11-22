#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Fetch what the Verdin iMX95 boot image needs, none of which is in this
# repository (boot-imx95/deps.lock pins every piece):
#
#   1. Toradex's System Manager, with boot-imx95/patches/imx-sm-toradex/*
#      applied (the display to the M7's logical machine);
#   2. Toradex's OEI (the module's DRAM training);
#   3. NXP's imx-mkimage, NXP's TF-A with Toradex's patch and
#      boot-imx95/patches/imx-atf/*, and Toradex's U-Boot (the A55's side);
#   4. NXP's ELE firmware and LPDDR4X training firmware, unpacked from NXP's
#      archives, which are under NXP's EULA: pass --accept-nxp-eula to accept
#      it (the archives' own --auto-accept); without it they are downloaded
#      and checked but not unpacked, and build.sh stops;
#   5. the Arm GNU Toolchain the SM and the OEI are built with.
#
#   boot-imx95/fetch.sh <work directory> [--accept-nxp-eula]
#
# Host: bash, git, curl, sha256sum, tar, xz. A second run reuses what is
# there. Nothing is written outside <work directory>.
set -euo pipefail

BI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
mkdir -p "${1:?usage: $0 <work directory> [--accept-nxp-eula]}"
WORK=$(cd "$1" && pwd -P)
EULA=${2:-}
# shellcheck source=deps.lock
. "$BI/deps.lock"
DL=$WORK/dl TOOLS=$WORK/tools SRC=$WORK/src FW=$WORK/fw
mkdir -p "$DL" "$TOOLS" "$SRC" "$FW"

for t in git curl sha256sum tar xz; do
	command -v $t >/dev/null || { echo "fetch.sh: $t is missing on this host" >&2; exit 2; }
done

download() { # url sha256 file
	if echo "$2  $3" | sha256sum -c --status 2>/dev/null; then return 0; fi
	echo "fetch: $1"
	curl -sSfL --retry 3 -o "$3.part" "$1"
	echo "$2  $3.part" | sha256sum -c --status ||
		{ echo "fetch.sh: $(basename "$3"): SHA-256 differs from deps.lock" >&2; rm -f "$3.part"; exit 1; }
	mv "$3.part" "$3"
}

git_at() { # dir url commit
	local dir=$1 url=$2 commit=$3
	if [ -d "$dir/.git" ] && [ "$(git -C "$dir" rev-parse HEAD 2>/dev/null)" = "$commit" ]; then return 0; fi
	rm -rf "$dir"
	mkdir -p "$dir"
	git -C "$dir" init -q
	git -C "$dir" fetch -q --depth 1 "$url" "$commit"
	git -C "$dir" checkout -q FETCH_HEAD
	[ "$(git -C "$dir" rev-parse HEAD)" = "$commit" ] || { echo "fetch.sh: $dir is not at $commit" >&2; exit 1; }
}

# --- 1. System Manager, patched ---------------------------------------------------
SM=$SRC/imx-sm-toradex
PATCHES=("$BI"/patches/imx-sm-toradex/*.patch)
PATCH_ID=$(cat "${PATCHES[@]}" | sha256sum | cut -c1-16)
if [ "$(cat "$SM/.mcui-patched" 2>/dev/null)" != "$SM_COMMIT+$PATCH_ID" ]; then
	rm -rf "$SM"
	echo "fetch: $SM_URL"
	git_at "$SM" "$SM_URL" "$SM_COMMIT"
	for p in "${PATCHES[@]}"; do
		echo "patch: $(basename "$p")"
		git -C "$SM" apply "$p"
	done
	echo "$SM_COMMIT+$PATCH_ID" > "$SM/.mcui-patched"
fi

# --- 2. OEI, 3. imx-mkimage ------------------------------------------------------
echo "fetch: $OEI_URL"
git_at "$SRC/imx-oei-toradex" "$OEI_URL" "$OEI_COMMIT"
echo "fetch: $MKIMAGE_URL"
git_at "$SRC/imx-mkimage" "$MKIMAGE_URL" "$MKIMAGE_COMMIT"
echo "fetch: $UBOOT_URL"
git_at "$SRC/u-boot-toradex" "$UBOOT_URL" "$UBOOT_COMMIT"
echo "fetch: $TDX_LAYER_URL"
git_at "$SRC/meta-toradex-nxp" "$TDX_LAYER_URL" "$TDX_LAYER_COMMIT"
# TF-A: Toradex's patch, then this repository's (BL33's entry from the build)
ATF=$SRC/imx-atf
ATF_PATCHES=("$SRC/meta-toradex-nxp/$TDX_ATF_PATCH" "$BI"/patches/imx-atf/*.patch)
ATF_ID=$ATF_COMMIT+$(cat "${ATF_PATCHES[@]}" | sha256sum | cut -c1-16)
if [ "$(cat "$ATF/.mcui-patched" 2>/dev/null)" != "$ATF_ID" ]; then
	rm -rf "$ATF"
	echo "fetch: $ATF_URL"
	git_at "$ATF" "$ATF_URL" "$ATF_COMMIT"
	for p in "${ATF_PATCHES[@]}"; do
		echo "patch: $(basename "$p")"
		git -C "$ATF" apply "$p"
	done
	echo "$ATF_ID" > "$ATF/.mcui-patched"
fi

# --- 4. NXP firmware ----------------------------------------------------------------
download "$NXP_MIRROR/$FW_IMX.bin" "$FW_IMX_SHA256" "$DL/$FW_IMX.bin"
download "$NXP_MIRROR/$FW_ELE.bin" "$FW_ELE_SHA256" "$DL/$FW_ELE.bin"
if [ "$EULA" = --accept-nxp-eula ]; then
	for f in $FW_IMX $FW_ELE; do
		[ -d "$FW/$f" ] || (cd "$FW" && sh "$DL/$f.bin" --auto-accept --force >/dev/null)
	done
else
	echo "fetch.sh: NXP's firmware is downloaded but not unpacked (NXP's EULA; --accept-nxp-eula)"
fi

# --- 5. Arm GNU Toolchain ----------------------------------------------------------
download "$ARM_TC_URL" "$ARM_TC_SHA256" "$DL/$ARM_TC.tar.xz"
[ -x "$TOOLS/$ARM_TC/bin/arm-none-eabi-gcc" ] || tar -C "$TOOLS" -xJf "$DL/$ARM_TC.tar.xz"

echo "fetch.sh: done ($WORK)"

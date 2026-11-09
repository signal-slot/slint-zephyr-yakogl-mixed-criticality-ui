#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Fetch what the Verdin AM62P SBL build needs, none of which is in this
# repository (sbl/deps.lock says why and pins every piece):
#
#   1. TI's MCU+ SDK for AM62Px 12.01.00.28 (mcupsdk-core-k3 and five
#      sub-repositories) at the pinned commits, with sbl/patches/mcupsdk/*
#      applied; the TIFS and the DM come from here, built or packed by the
#      SDK's own tools, never redistributed;
#   2. TI Arm Clang 4.0.5.LTS and SysConfig 1.26.2 (TI's installers,
#      SHA-256-checked, installed under <work>/tools);
#   3. Toradex's Verdin AM62P LPDDR4 dtsi (one file of u-boot-toradex at the
#      pinned commit);
#   4. Toradex's tispl.bin of Torizon OS 7.6.1+build.38, and from it TF-A
#      (atf) and OP-TEE (tee), checked against Toradex's own bl31.bin and
#      bl32.bin hashes;
#   5. MulticoreImageGen, compiled from the SDK's source.
#
#   sbl/fetch.sh <work directory>
#
# Host: bash, git, curl, sha256sum, patch, gcc, make, python3 (with
# pyelftools: the SDK's appimage signing script imports it), openssl. A second
# run reuses what is there. Nothing is written outside <work directory>.
set -euo pipefail

SBL=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
mkdir -p "${1:?usage: $0 <work directory>}"
WORK=$(cd "$1" && pwd -P)
# shellcheck source=deps.lock
. "$SBL/deps.lock"
DL=$WORK/dl TOOLS=$WORK/tools SRC=$WORK/src
mkdir -p "$DL" "$TOOLS/bin" "$SRC"

for t in git curl sha256sum patch gcc make python3 openssl; do
	command -v $t >/dev/null || { echo "fetch.sh: $t is missing on this host" >&2; exit 2; }
done
python3 -c 'import elftools' 2>/dev/null ||
	{ echo "fetch.sh: python3 has no pyelftools (the SDK's appimage_x509_cert_gen.py imports it)" >&2; exit 2; }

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

# --- 1. TI MCU+ SDK -------------------------------------------------------------
SDK=$SRC/mcupsdk-core-k3
PATCHES=("$SBL"/patches/mcupsdk/*.patch)
PATCH_ID=$(cat "${PATCHES[@]}" | sha256sum | cut -c1-16)
if [ "$(cat "$SDK/.yakogl-patched" 2>/dev/null)" != "$MCUSDK_COMMIT+$PATCH_ID" ]; then
	rm -rf "$SDK"
	git_at "$SDK" "$MCUSDK_URL" "$MCUSDK_COMMIT"
	for v in "${!MCUSDK_SUB_@}"; do
		IFS='|' read -r path url tag commit <<<"${!v}"
		echo "fetch: $url $tag"
		git_at "$SDK/$path" "$url" "$commit"
	done
	for p in "${PATCHES[@]}"; do
		echo "patch: $(basename "$p")"
		git -C "$SDK" apply --whitespace=nowarn "$p"
	done
	echo "$MCUSDK_COMMIT+$PATCH_ID" > "$SDK/.yakogl-patched"
fi
for v in "${!SDK_FILE_@}"; do
	IFS='|' read -r path sha <<<"${!v}"
	echo "$sha  $SDK/$path" | sha256sum -c --status ||
		{ echo "fetch.sh: $path differs from deps.lock" >&2; exit 1; }
done

# --- 2. TI toolchains -----------------------------------------------------------
download "$TICLANG_URL" "$TICLANG_SHA256" "$DL/$(basename "$TICLANG_URL")"
download "$SYSCONFIG_URL" "$SYSCONFIG_SHA256" "$DL/$(basename "$SYSCONFIG_URL")"
if [ ! -x "$TOOLS/$TICLANG_DIR/bin/tiarmclang" ]; then
	chmod +x "$DL/$(basename "$TICLANG_URL")"
	"$DL/$(basename "$TICLANG_URL")" --mode unattended --prefix "$TOOLS"
fi
if [ ! -x "$TOOLS/$SYSCONFIG_DIR/nodejs/node" ]; then
	chmod +x "$DL/$(basename "$SYSCONFIG_URL")"
	"$DL/$(basename "$SYSCONFIG_URL")" --mode unattended --prefix "$TOOLS/$SYSCONFIG_DIR"
fi

# --- 3. Toradex DDR dtsi ----------------------------------------------------------
UB=$SRC/u-boot-toradex
if ! echo "$UBOOT_TDX_DDR_DTSI_SHA256  $UB/$UBOOT_TDX_DDR_DTSI" | sha256sum -c --status 2>/dev/null; then
	rm -rf "$UB"
	mkdir -p "$UB"
	git -C "$UB" init -q
	git -C "$UB" fetch -q --depth 1 --filter=blob:none "$UBOOT_TDX_URL" "$UBOOT_TDX_COMMIT"
	git -C "$UB" sparse-checkout set --no-cone "/$UBOOT_TDX_DDR_DTSI"
	git -C "$UB" checkout -q FETCH_HEAD
	echo "$UBOOT_TDX_DDR_DTSI_SHA256  $UB/$UBOOT_TDX_DDR_DTSI" | sha256sum -c --status ||
		{ echo "fetch.sh: $UBOOT_TDX_DDR_DTSI differs from deps.lock" >&2; exit 1; }
fi

# --- 4. Toradex TF-A and OP-TEE -----------------------------------------------------
TDX=$DL/toradex
mkdir -p "$TDX"
download "$TDX_OEDEPLOY/tispl.bin" "$TDX_TISPL_SHA256" "$TDX/tispl.bin"
download "$TDX_OEDEPLOY/tiboot3-am62px-hs-fs-verdin.bin" "$TDX_TIBOOT3_SHA256" "$TDX/tiboot3-am62px-hs-fs-verdin.bin"
K3="python3 -I $SBL/tools/k3image.py"
$K3 fitextract "$TDX/tispl.bin" atf "$TDX/bl31.bin" --strip-ti-cert --sha256 "$TDX_BL31_SHA256"
$K3 fitextract "$TDX/tispl.bin" tee "$TDX/bl32.bin" --strip-ti-cert --sha256 "$TDX_BL32_SHA256"

# --- 5. MulticoreImageGen -----------------------------------------------------------
gcc -O2 -o "$TOOLS/bin/MulticoreImageGen" "$SDK/tools/boot/multicoreImageGen/src/MulticoreImageGen.c"

echo
echo "fetched into $WORK; next: sbl/build.sh $WORK ..."

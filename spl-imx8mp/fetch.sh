#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Fetch what the Verdin iMX8M Plus SPL build needs, none of which is in this
# repository (spl-imx8mp/deps.lock says why and pins every piece):
#
#   1. U-Boot at the commit Toradex builds (upstream v2024.07), with the
#      patches of Toradex's recipe applied in the recipe's order (fetched
#      with the recipe from meta-toradex-bsp-common at the commit their
#      manifest pins), then spl-imx8mp/patches/u-boot/*;
#   2. NXP's TF-A at the tag the board's BL31 names;
#   3. Arm's GNU toolchain for aarch64-none-elf (SHA-256-checked, unpacked
#      under <work>/tools).
#
#   spl-imx8mp/fetch.sh <work directory>
#
# Host: bash, git, curl, sha256sum, tar, xz. A second run reuses what is
# there. Nothing is written outside <work directory>.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
mkdir -p "${1:?usage: $0 <work directory>}"
WORK=$(cd "$1" && pwd -P)
# shellcheck source=deps.lock
. "$HERE/deps.lock"
DL=$WORK/dl TOOLS=$WORK/tools SRC=$WORK/src
mkdir -p "$DL" "$TOOLS" "$SRC"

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
	echo "fetch: $url $commit"
	git -C "$dir" fetch -q --depth 1 "$url" "$commit"
	git -C "$dir" checkout -q FETCH_HEAD
	[ "$(git -C "$dir" rev-parse HEAD)" = "$commit" ] || { echo "fetch.sh: $dir is not at $commit" >&2; exit 1; }
}

# --- 1. U-Boot ---------------------------------------------------------------------
# The recipe and its patches: only recipes-bsp/u-boot of the layer.
LAYER=$SRC/meta-toradex-bsp-common
if [ "$(git -C "$LAYER" rev-parse HEAD 2>/dev/null)" != "$TDX_BSP_COMMON_COMMIT" ] ||
	[ ! -f "$LAYER/$TDX_BSP_COMMON_RECIPE" ]; then
	rm -rf "$LAYER"
	mkdir -p "$LAYER"
	git -C "$LAYER" init -q
	echo "fetch: $TDX_BSP_COMMON_URL $TDX_BSP_COMMON_COMMIT"
	git -C "$LAYER" fetch -q --depth 1 "$TDX_BSP_COMMON_URL" "$TDX_BSP_COMMON_COMMIT"
	git -C "$LAYER" sparse-checkout set --no-cone "/recipes-bsp/u-boot/"
	git -C "$LAYER" checkout -q FETCH_HEAD
fi
# TDX_PATCHES of the recipe, in its order.
mapfile -t TDX_PATCHES < <(grep -o 'file://[^ ]*\.patch' "$LAYER/$TDX_BSP_COMMON_RECIPE" | sed 's,^file://,,')
[ "${#TDX_PATCHES[@]}" = "$TDX_BSP_COMMON_PATCH_COUNT" ] ||
	{ echo "fetch.sh: the recipe lists ${#TDX_PATCHES[@]} patches, deps.lock says $TDX_BSP_COMMON_PATCH_COUNT" >&2; exit 1; }
grep -q "^SRCREV = \"$UBOOT_COMMIT\"" "$LAYER/$TDX_BSP_COMMON_RECIPE" ||
	{ echo "fetch.sh: the recipe's SRCREV is not $UBOOT_COMMIT" >&2; exit 1; }

UB=$SRC/u-boot
OURS=("$HERE"/patches/u-boot/*.patch)
PATCH_ID=$(cat "${OURS[@]}" | sha256sum | cut -c1-16)
STATE="$UBOOT_COMMIT+$TDX_BSP_COMMON_COMMIT+$PATCH_ID"
if [ "$(cat "$UB/.yk-patched" 2>/dev/null)" != "$STATE" ]; then
	rm -rf "$UB" "$SRC/u-boot-toradex"
	git_at "$UB" "$UBOOT_URL" "$UBOOT_COMMIT"
	for p in "${TDX_PATCHES[@]}"; do
		git -C "$UB" apply --whitespace=nowarn "$LAYER/recipes-bsp/u-boot/u-boot-toradex/$p"
	done
	echo "patch: ${#TDX_PATCHES[@]} patches of $TDX_BSP_COMMON_RECIPE"
	# The tree as Toradex builds it, kept as a commit of the work tree:
	# build.sh --verify-unpatched builds it once more without our patches.
	git -C "$UB" add -A
	git -C "$UB" -c user.name=spl-imx8mp -c user.email=spl-imx8mp@localhost commit -q \
		-m "Toradex's patches (meta-toradex-bsp-common $TDX_BSP_COMMON_COMMIT)"
	for p in "${OURS[@]}"; do
		echo "patch: $(basename "$p")"
		git -C "$UB" apply --whitespace=nowarn "$p"
	done
	# classes/toradex-u-boot-localversion.bbclass
	printf '%s' "$UBOOT_SCMVERSION" > "$UB/.scmversion"
	echo "$STATE" > "$UB/.yk-patched"
fi

# --- 2. NXP TF-A --------------------------------------------------------------------
git_at "$SRC/imx-atf" "$ATF_URL" "$ATF_COMMIT"

# --- 3. the compiler -----------------------------------------------------------------
download "$TOOLCHAIN_URL" "$TOOLCHAIN_SHA256" "$DL/$(basename "$TOOLCHAIN_URL")"
if [ ! -x "$TOOLS/$TOOLCHAIN_DIR/bin/${TOOLCHAIN_PREFIX}gcc" ]; then
	echo "unpack: $(basename "$TOOLCHAIN_URL")"
	tar -C "$TOOLS" -xf "$DL/$(basename "$TOOLCHAIN_URL")"
fi

echo
echo "fetched into $WORK; next: spl-imx8mp/build.sh $WORK ..."

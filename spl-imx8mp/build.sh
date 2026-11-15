#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the Verdin iMX8M Plus SPL variants and BL31 (after
# spl-imx8mp/fetch.sh), and, given a boot image, put them into it:
#
#   spl-imx8mp/build.sh <work directory> [--base IMAGE [--mkflash x2-mkflash.py]]
#                       [--verify-unpatched] [--jobs N]
#
# Into <work>/out:
#   spl-own/        the SPL as Toradex builds it: our patch applied, no switch
#   spl-stamps/     SPL_YK_STAMPS: the stamp table, nothing else changed
#   spl-fast/       stamps + direct load (A) + quiet (B) + no CAAM probe (C)
#                   + FIT search at block boundaries (D)
#   spl-fast-f1/    spl-fast + the single-rank LPDDR4 configuration first (F1)
#   spl-direct/     stamps + direct load (A), the console on
#   spl-lean/       spl-fast without the direct load
#                   (spl-fast and spl-direct also write "[yk spl]", "[yk dl]"
#                   and "[yk go]" to UART1, the Mallow carrier's only UART:
#                   SPL_YK_ENTRY_MARK; spl-direct also copies its console
#                   output there: SPL_YK_CONSOLE_UART1)
#                   each with u-boot-spl.bin, u-boot-spl-nodtb.bin,
#                   u-boot-spl.dtb, u-boot-spl.sym and yk.config (the switches
#                   as the build's .config has them)
#   bl31/bl31.bin         NXP's TF-A as the board has it (checked against
#                         deps.lock's SHA-256 of the board's BL31)
#   bl31-quiet/bl31.bin   the same with LOG_LEVEL=10: errors only, no NOTICE
#   readback.txt    what was built: sizes, SHA-256, what each switch changed
#                   in the binary, BL31 quiet against BL31
#   SHA256SUMS
#
# With --base IMAGE (a boot image made by yakogl's tools/x2-mkflash.py build,
# or the board's own boot partition dump), also <work>/out/images:
#   <stem>-spl-own.bin      IMAGE with spl-own in place of its SPL
#   <stem>-spl-stamps.bin   IMAGE with spl-stamps
#   <stem>-spl-fast.bin     IMAGE with spl-fast, BL31 quiet, and the marks the
#                           direct load needs on the FIT's firmware node
#   <stem>-spl-fast-f1.bin  the same with spl-fast-f1
#   <stem>-spl-direct.bin   IMAGE with spl-direct and the marks
#   <stem>-spl-lean.bin     IMAGE with spl-lean and BL31 quiet
#   <name>.txt      per image: its layout, the byte ranges that differ from
#                   IMAGE, and x2-mkflash.py's reading of it (--mkflash)
#   SHA256SUMS, and in readback.txt how close spl-own is to IMAGE's SPL
# The composer does not look at the FIT's payload, so the same command on a
# later IMAGE (another loader or payload) gives that image's four variants.
#
# --verify-unpatched builds the tree once more without our patch (Toradex's
# patches only) and requires spl-own to be that build byte for byte.
set -euo pipefail

HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
WORK=$(cd "${1:?usage: $0 <work directory> [--base IMAGE [--mkflash x2-mkflash.py]] [--verify-unpatched] [--jobs N]}" && pwd -P)
shift
BASE= MKFLASH= VERIFY= JOBS=$(nproc)
while [ $# -gt 0 ]; do
	case $1 in
	--base) BASE=$(realpath "$2"); shift 2 ;;
	--mkflash) MKFLASH=$(realpath "$2"); shift 2 ;;
	--verify-unpatched) VERIFY=1; shift ;;
	--jobs) JOBS=$2; shift 2 ;;
	*) echo "build.sh: unknown argument $1" >&2; exit 2 ;;
	esac
done

# shellcheck source=deps.lock
. "$HERE/deps.lock"
UB=$WORK/src/u-boot
ATF=$WORK/src/imx-atf
OUT=$WORK/out
B=$WORK/build
COMPOSE="python3 -I $HERE/tools/splcompose.py"
CMP="python3 -I $HERE/tools/splcmp.py"
export PATH=$WORK/tools/$TOOLCHAIN_DIR/bin:$PATH
export SOURCE_DATE_EPOCH=$UBOOT_SOURCE_DATE_EPOCH
CROSS=$TOOLCHAIN_PREFIX

PATCH_ID=$(cat "$HERE"/patches/u-boot/*.patch | sha256sum | cut -c1-16)
[ "$(cat "$UB/.yk-patched" 2>/dev/null)" = "$UBOOT_COMMIT+$TDX_BSP_COMMON_COMMIT+$PATCH_ID" ] &&
	[ -x "$WORK/tools/$TOOLCHAIN_DIR/bin/${CROSS}gcc" ] && [ -d "$ATF/.git" ] ||
	{ echo "build.sh: run spl-imx8mp/fetch.sh $WORK first (sources missing, or other patches than spl-imx8mp/patches)" >&2; exit 2; }
[ -z "$BASE" ] || [ -f "$BASE" ] || { echo "build.sh: $BASE is not a file" >&2; exit 2; }
mkdir -p "$OUT" "$B"

# --- the SPL variants ------------------------------------------------------------
# name: switches (common/spl/Kconfig.yk, added by our patch)
VARIANTS=(
	"own:"
	"stamps:SPL_YK_STAMPS"
	"fast:SPL_YK_STAMPS SPL_YK_DIRECT_LOAD SPL_YK_QUIET SPL_YK_NO_CAAM SPL_YK_FIT_PAGE_SCAN SPL_YK_ENTRY_MARK"
	"direct:SPL_YK_STAMPS SPL_YK_DIRECT_LOAD SPL_YK_ENTRY_MARK SPL_YK_CONSOLE_UART1"
	"lean:SPL_YK_STAMPS SPL_YK_QUIET SPL_YK_NO_CAAM SPL_YK_FIT_PAGE_SCAN"
	"fast-f1:SPL_YK_STAMPS SPL_YK_DIRECT_LOAD SPL_YK_QUIET SPL_YK_NO_CAAM SPL_YK_FIT_PAGE_SCAN SPL_YK_SINGLE_RANK_FIRST"
)

build_spl() { # source tree, build directory, output directory, switches...
	local src=$1 o=$2 dst=$3 c
	shift 3
	mkdir -p "$o" "$dst"
	make -C "$src" O="$o" CROSS_COMPILE="$CROSS" "$UBOOT_DEFCONFIG" >/dev/null
	for c in "$@"; do echo "CONFIG_$c=y" >> "$o/.config"; done
	make -C "$src" O="$o" CROSS_COMPILE="$CROSS" olddefconfig >/dev/null
	for c in "$@"; do
		grep -q "^CONFIG_$c=y" "$o/.config" || { echo "build.sh: CONFIG_$c did not take" >&2; exit 1; }
	done
	# CONFIG_PYLIBFDT=n on the command line only: U-Boot's bundled pylibfdt
	# wrapper does not compile against swig 4.3 and later, and only binman
	# uses it. binman is not run here: the composer does its part
	# (tools/splcompose.py). .config and the binaries do not change.
	if ! make -C "$src" O="$o" CROSS_COMPILE="$CROSS" CONFIG_PYLIBFDT=n -j"$JOBS" spl/u-boot-spl.bin > "$o/build.log" 2>&1; then
		tail -30 "$o/build.log" >&2
		echo "build.sh: the SPL build in $o failed (log: $o/build.log)" >&2
		exit 1
	fi
	cp "$o/spl/u-boot-spl.bin" "$o/spl/u-boot-spl-nodtb.bin" "$o/spl/u-boot-spl.dtb" "$o/spl/u-boot-spl.sym" "$dst/"
	grep "SPL_YK_" "$o/.config" > "$dst/yk.config" || true
}

for v in "${VARIANTS[@]}"; do
	name=${v%%:*}
	echo "build: spl-$name"
	# shellcheck disable=SC2086
	build_spl "$UB" "$B/spl-$name" "$OUT/spl-$name" ${v#*:}
done

if [ -n "$VERIFY" ]; then
	echo "build: the tree without our patch"
	UNP=$WORK/src/u-boot-unpatched
	if [ ! -d "$UNP" ]; then
		git -C "$UB" worktree prune
		git -C "$UB" worktree add -q --detach "$UNP" HEAD
		printf '%s' "$UBOOT_SCMVERSION" > "$UNP/.scmversion"
	fi
	build_spl "$UNP" "$B/spl-unpatched" "$B/spl-unpatched/out"
	cmp "$B/spl-unpatched/out/u-boot-spl.bin" "$OUT/spl-own/u-boot-spl.bin" ||
		{ echo "build.sh: spl-own is not the SPL of the tree without our patch" >&2; exit 1; }
fi

# --- BL31 --------------------------------------------------------------------------
build_bl31() { # name, extra make arguments...
	local name=$1
	shift
	echo "build: $name"
	# BUILD_STRING: what "git describe" gives in NXP's tree at the tag (the
	# checkout here is shallow and has no tag).
	if ! make -C "$ATF" -j"$JOBS" CROSS_COMPILE="$CROSS" CC="${CROSS}gcc" LD="${CROSS}ld.bfd" \
		PLAT="$ATF_PLAT" IMX_BOOT_UART_BASE="$ATF_UART_BASE" SYS_PWR_FULL_CTRL=0 \
		BUILD_STRING="$ATF_TAG" BUILD_BASE="$B/$name" "$@" bl31 > "$B/$name.log" 2>&1; then
		tail -30 "$B/$name.log" >&2
		echo "build.sh: the $name build failed (log: $B/$name.log)" >&2
		exit 1
	fi
	mkdir -p "$OUT/$name"
	cp "$B/$name/$ATF_PLAT/release/bl31.bin" "$OUT/$name/bl31.bin"
	cp "$B/$name/$ATF_PLAT/release/bl31/bl31.elf" "$OUT/$name/bl31.elf"
}
build_bl31 bl31
echo "$ATF_BL31_SHA256  $OUT/bl31/bl31.bin" | sha256sum -c --status ||
	{ echo "build.sh: the BL31 built here is not the board's (deps.lock ATF_BL31_SHA256)" >&2; exit 1; }
build_bl31 bl31-quiet LOG_LEVEL=10

# --- read back -----------------------------------------------------------------------
RB=$OUT/readback.txt
strs() { strings -n 6 "$1" | sort -u; }
syms() { grep -o ' \(\.hidden \)\?yk_[A-Za-z0-9_.]*$' "$1" | sed 's/.* //' | sort -u | tr '\n' ' '; }
{
	echo "spl-imx8mp/build.sh: u-boot $UBOOT_COMMIT + meta-toradex-bsp-common $TDX_BSP_COMMON_COMMIT + patches $PATCH_ID"
	echo "compiler: $("${CROSS}gcc" --version | head -1)"
	echo
	for v in "${VARIANTS[@]}"; do
		name=spl-${v%%:*}
		d=$OUT/$name
		echo "== $name: u-boot-spl.bin $(stat -c %s "$d/u-boot-spl.bin") bytes (code and data $(stat -c %s "$d/u-boot-spl-nodtb.bin"), devicetree $(stat -c %s "$d/u-boot-spl.dtb")), sha256 $(sha256sum "$d/u-boot-spl.bin" | cut -d' ' -f1)"
		echo "   switches: $(grep '=y' "$d/yk.config" | tr '\n' ' ')"
		if [ "$name" != spl-own ]; then
			echo "   against spl-own: code and data $(($(stat -c %s "$d/u-boot-spl-nodtb.bin") - $(stat -c %s "$OUT/spl-own/u-boot-spl-nodtb.bin"))) bytes; devicetree $(cmp -s "$d/u-boot-spl.dtb" "$OUT/spl-own/u-boot-spl.dtb" && echo identical || echo DIFFERENT)"
			echo "   yk_* symbols: $(syms "$d/u-boot-spl.sym")"
			echo "   strings only in $name:"
			comm -13 <(strs "$OUT/spl-own/u-boot-spl-nodtb.bin") <(strs "$d/u-boot-spl-nodtb.bin") | sed 's/^/      /'
			echo "   strings only in spl-own: $(comm -23 <(strs "$OUT/spl-own/u-boot-spl-nodtb.bin") <(strs "$d/u-boot-spl-nodtb.bin") | wc -l)"
			comm -23 <(strs "$OUT/spl-own/u-boot-spl-nodtb.bin") <(strs "$d/u-boot-spl-nodtb.bin") | sed 's/^/      /'
		fi
	done
	[ -z "$VERIFY" ] || echo "spl-own is byte for byte the SPL of the tree without our patch (built here)"
	echo
	echo "== bl31: $(stat -c %s "$OUT/bl31/bl31.bin") bytes, sha256 $(sha256sum "$OUT/bl31/bl31.bin" | cut -d' ' -f1): the board's BL31 (deps.lock)"
	echo "== bl31-quiet (LOG_LEVEL=10): $(stat -c %s "$OUT/bl31-quiet/bl31.bin") bytes, sha256 $(sha256sum "$OUT/bl31-quiet/bl31.bin" | cut -d' ' -f1)"
	echo "   strings only in bl31:"
	comm -23 <(strs "$OUT/bl31/bl31.bin") <(strs "$OUT/bl31-quiet/bl31.bin") | sed 's/^/      /'
	echo "   strings only in bl31-quiet: $(comm -13 <(strs "$OUT/bl31/bl31.bin") <(strs "$OUT/bl31-quiet/bl31.bin") | wc -l)"
	echo "   functions (name and size) that differ between the two ELF files:"
	diff <("${CROSS}nm" -S --defined-only "$OUT/bl31/bl31.elf" | awk '$3 ~ /^[tT]$/ {print $4, $2}' | sort) \
		<("${CROSS}nm" -S --defined-only "$OUT/bl31-quiet/bl31.elf" | awk '$3 ~ /^[tT]$/ {print $4, $2}' | sort) |
		grep '^[<>]' | sed 's/^</      bl31:      /; s/^>/      bl31-quiet:/' || true
} > "$RB"

# --- the images -------------------------------------------------------------------------
if [ -n "$BASE" ]; then
	IMG=$OUT/images
	mkdir -p "$IMG"
	stem=$(basename "$BASE")
	stem=${stem%.bin}
	{
		echo
		echo "== spl-own against the SPL in $(basename "$BASE")"
		$CMP --image "$BASE" --spl "$OUT/spl-own/u-boot-spl-nodtb.bin" --sym "$OUT/spl-own/u-boot-spl.sym" \
			--dtb "$OUT/spl-own/u-boot-spl.dtb"
		echo
		echo "== the composer's round trip on $(basename "$BASE")"
	} >> "$RB"
	# Round trip: the image's own SPL, extracted and put back, gives the image.
	$COMPOSE extract "$BASE" -o "$B/base-spl.bin" > /dev/null
	$COMPOSE compose --base "$BASE" --spl "$B/base-spl.bin" --limit 0 -o "$B/roundtrip.bin" > /dev/null
	cmp "$BASE" "$B/roundtrip.bin" || { echo "build.sh: the composer's round trip changed the image" >&2; exit 1; }
	echo "   extract, compose: byte for byte the input ($(stat -c %s "$BASE") bytes)" >> "$RB"
	rm -f "$B/roundtrip.bin"

	one() { # variant, extra composer arguments...
		local v=$1 out
		shift
		out=$IMG/$stem-spl-$v.bin
		echo "compose: $(basename "$out")"
		$COMPOSE compose --base "$BASE" --spl "$OUT/spl-$v/u-boot-spl.bin" --sym "$OUT/spl-$v/u-boot-spl.sym" \
			"$@" -o "$out" > "${out%.bin}.txt"
		if [ -n "$MKFLASH" ]; then
			{ echo; echo "x2-mkflash.py info:"; python3 -I "$MKFLASH" info "$out" | sed "s,$IMG/,,"; } >> "${out%.bin}.txt"
		fi
		sed -i "s,$IMG/,,; s,$(dirname "$BASE")/,," "${out%.bin}.txt"
	}
	one own
	one stamps
	one fast --mark --bl31 "$OUT/bl31-quiet/bl31.bin"
	# the fast variant's switches apart, to tell which one a failing run is about
	one direct --mark
	one lean --bl31 "$OUT/bl31-quiet/bl31.bin"
	one fast-f1 --mark --bl31 "$OUT/bl31-quiet/bl31.bin"
	(cd "$IMG" && sha256sum "$stem"-spl-*.bin > SHA256SUMS)
	{
		echo
		echo "== images from $(basename "$BASE") ($(stat -c %s "$BASE") bytes, sha256 $(sha256sum "$BASE" | cut -d' ' -f1))"
		for f in "$IMG/$stem"-spl-*.bin; do
			echo "   $(basename "$f"): $(stat -c %s "$f") bytes, sha256 $(sha256sum "$f" | cut -d' ' -f1)"
		done
	} >> "$RB"
fi

(cd "$OUT" && sha256sum spl-*/u-boot-spl.bin bl31*/bl31.bin > SHA256SUMS)
echo
cat "$RB"
echo
echo "built into $OUT (readback.txt, SHA256SUMS${BASE:+, images/})"

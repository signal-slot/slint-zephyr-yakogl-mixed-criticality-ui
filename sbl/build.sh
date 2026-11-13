#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the Verdin AM62P SBL boot chain (after sbl/fetch.sh):
#
#   sbl/build.sh <work directory> --r5f-elf <MCU R5F zephyr.elf>
#                (--loader-elf <boot_stage2 zephyr.elf> | --loader-fit <u-boot.img>[@offset])
#                [--quiet | --profile] [--optee]
#
# Into <work>/out:
#   tiboot3.hs_fs.bin           stage1 + TIFS + board configuration (ROM image)
#   stage1-ddrprobe.hs_fs.bin   board step B1: stage1 that stops after DDR/board init
#   stage2.appimage.hs_fs       stage2 + DM
#   uart-sbl.hs_fs.bin          board step B2: UART SBL (XMODEM), loaded over USB DFU
#   mcu-r5f.appimage.hs_fs      the MCU R5F firmware
#   linux.appimage.hs_fs        TF-A, BL32 (see --optee), BL33 stub, the loader
#   linux-park.appimage.hs_fs   board step B2a: TF-A, OP-TEE, BL33 = wfi loop (no loader)
#   bootpart-sbl-4MiB.bin       eMMC boot1 image (+ bootpart.json manifest)
#   readback.txt, SHA256SUMS    every image read back (sbl/tools/k3image.py)
#
# stage2 writes its report to the A53's console two seconds after it started
# the A53. --quiet builds stage2 without the report (YK_SBL_QUIET); the boot
# timeline record is written either way. --profile prints the report with
# TI's boot profile (sixteen [KPI] lines) before the A53 starts
# (YK_SBL_PROFILE): about 90 ms later for the A53.
#
# BL32 is a four-instruction image that hands straight back to TF-A
# (k3image.py bl32none): the Supervisor makes no trusted-OS call, and OP-TEE's
# start is on the A53's way to its first frame. --optee puts Toradex's OP-TEE
# there, as the chain had it until 2026-11-12.
set -euo pipefail

SBL=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
WORK=$(cd "${1:?usage: $0 <work directory> --r5f-elf ELF (--loader-elf ELF | --loader-fit FIT[@off]) [--quiet | --profile] [--optee]}" && pwd -P)
shift
R5F_ELF= LOADER_ELF= LOADER_FIT= QUIET= OPTEE=
while [ $# -gt 0 ]; do
	case $1 in
	--r5f-elf) R5F_ELF=$(realpath "$2"); shift 2 ;;
	--loader-elf) LOADER_ELF=$(realpath "$2"); shift 2 ;;
	--loader-fit) LOADER_FIT=$2; shift 2 ;;
	--quiet) QUIET=-DYK_SBL_QUIET; shift ;;
	--profile) QUIET=-DYK_SBL_PROFILE; shift ;;
	--optee) OPTEE=1; shift ;;
	*) echo "build.sh: unknown argument $1" >&2; exit 2 ;;
	esac
done
[ -n "$R5F_ELF" ] || { echo "build.sh: --r5f-elf is required" >&2; exit 2; }
[ -n "$LOADER_ELF$LOADER_FIT" ] || { echo "build.sh: --loader-elf or --loader-fit is required" >&2; exit 2; }

# shellcheck source=deps.lock
. "$SBL/deps.lock"
SDK=$WORK/src/mcupsdk-core-k3
TOOLS=$WORK/tools
B=$WORK/build
OUT=$WORK/out
GEN=$B/gen
COMMON=$SBL/verdin-am62p/common
K3="python3 -I $SBL/tools/k3image.py"
NODE=$TOOLS/$SYSCONFIG_DIR/nodejs/node
MCIG=$TOOLS/bin/MulticoreImageGen
SIGN="python3 $SDK/tools/boot/signing/appimage_x509_cert_gen.py"
KEY=$SDK/tools/boot/signing/app_degenerateKey.pem
SW_VERSION=0x0A010000 # SDK imports.mak
export TOOLS_PATH=$TOOLS

[ -f "$SDK/.yakogl-patched" ] && [ -x "$NODE" ] && [ -x "$MCIG" ] ||
	{ echo "build.sh: run sbl/fetch.sh $WORK first" >&2; exit 2; }
PATCH_ID=$(cat "$SBL"/patches/mcupsdk/*.patch | sha256sum | cut -c1-16)
[ "$(cat "$SDK/.yakogl-patched")" = "$MCUSDK_COMMIT+$PATCH_ID" ] ||
	{ echo "build.sh: $SDK has other patches than sbl/patches: run sbl/fetch.sh again" >&2; exit 2; }
mkdir -p "$B" "$OUT" "$GEN"

# --- DDR header from Toradex's dtsi --------------------------------------------
python3 -I "$SBL/tools/dtsi2reginit.py" "$WORK/src/u-boot-toradex/$UBOOT_TDX_DDR_DTSI" \
	--ref "$SDK/source/drivers/ddr/v1/soc/am62px/board_ddrReginit.h" --expect-sdram-idx 15 \
	-o "$GEN/board_ddrReginit_verdin_am62p_2g.h"

# --- SDK libraries (with the patches) ------------------------------------------
LIBS="nortos_r5f.ti-arm-clang freertos_r5f.ti-arm-clang drivers_wkup-r5f.ti-arm-clang
sciclient_direct_wkup-r5f.ti-arm-clang sciclient_direct_sbl_wkup-r5f.ti-arm-clang
sciserver_wkup-r5f.ti-arm-clang self_reset_wkup-r5f.ti-arm-clang sdl_sbl_wkup-r5f.ti-arm-clang
dm_stub_wkup-r5f.ti-arm-clang rm_pm_hal_wkup-r5f.ti-arm-clang rm_pm_hal_sbl_wkup-r5f.ti-arm-clang"
if [ "$(cat "$SDK/.yakogl-libs" 2>/dev/null)" != "$PATCH_ID" ]; then
	echo "build: SDK libraries"
	# shellcheck disable=SC2086
	make -s -C "$SDK" -j"$(nproc)" -f makefile.am62px PROFILE=release $LIBS > "$B/libs.log" 2>&1 ||
		{ tail -20 "$B/libs.log"; exit 1; }
	echo "$PATCH_ID" > "$SDK/.yakogl-libs"
fi

# --- the SBL projects ------------------------------------------------------------
EX=$SDK/examples/drivers/boot
project() { # name TI-project-dir our-dir defines
	local name=$1 ti=$2 ours=$3 defs=$4 d=$B/$1
	echo "build: $name"
	rm -rf "$d"
	cp -r "$ti" "$d"
	rm -rf "$d/ti-arm-clang/generated" "$d/ti-arm-clang/obj"
	for f in "$ours"/*.c "$ours"/example.syscfg; do cp "$f" "$d/"; done
	patch -s -d "$d" -p1 < "$ours/makefile.patch"
	make -s -C "$d/ti-arm-clang" MCU_PLUS_SDK_PATH="$SDK" PROFILE=release \
		YK_COMMON="$COMMON" YK_GEN="$GEN" YK_DEFINES="$defs" > "$d/build.log" 2>&1 ||
		{ tail -30 "$d/build.log"; exit 1; }
}
V=$SBL/verdin-am62p
project stage1 "$EX/sbl_emmc_linux_multistage/sbl_emmc_linux_stage1/am62px-sk/wkup-r5fss0-0_nortos" "$V/stage1" ""
project stage1-ddrprobe "$EX/sbl_emmc_linux_multistage/sbl_emmc_linux_stage1/am62px-sk/wkup-r5fss0-0_nortos" "$V/stage1" "-DYK_DDR_PROBE"
project stage2 "$EX/sbl_emmc_linux_multistage/sbl_emmc_linux_stage2/am62px-sk/wkup-r5fss0-0_freertos" "$V/stage2" "$QUIET"
project uart "$EX/sbl_uart_linux/am62px-sk/wkup-r5fss0-0_nortos" "$V/uart" "-DYK_TL_NONE"
cp "$B/stage1/ti-arm-clang/sbl_emmc_linux_stage1.release.hs_fs.tiimage" "$OUT/tiboot3.hs_fs.bin"
cp "$B/stage1-ddrprobe/ti-arm-clang/sbl_emmc_linux_stage1.release.hs_fs.tiimage" "$OUT/stage1-ddrprobe.hs_fs.bin"
cp "$B/stage2/ti-arm-clang/sbl_emmc_linux_stage2.release.appimage.hs_fs" "$OUT/stage2.appimage.hs_fs"
cp "$B/uart/ti-arm-clang/sbl_uart_linux.release.hs_fs.tiimage" "$OUT/uart-sbl.hs_fs.bin"

# --- appimages ---------------------------------------------------------------------
A=$B/appimages
rm -rf "$A"
mkdir -p "$A"
rprc() { "$NODE" "$SDK/tools/boot/out2rprc/elf2rprc.js" "$1" $SW_VERSION "$2" >/dev/null; }
sign() { (cd "$A" && $SIGN --bin "$1" --authtype 0 --loadaddr 84000000 --key "$KEY" --output "$2" --keyversion 1.5 >/dev/null); }

echo "build: MCU R5F appimage"
cp "$R5F_ELF" "$A/mcu-r5f.elf"
rprc "$A/mcu-r5f.elf" "$A/mcu-r5f.rprc"
"$MCIG" LE 55 "$A/mcu-r5f.appimage" 5 "$A/mcu-r5f.rprc" >/dev/null
sign "$A/mcu-r5f.appimage" "$OUT/mcu-r5f.appimage.hs_fs"

echo "build: Linux appimage (TF-A, ${OPTEE:+OP-TEE}${OPTEE:-no trusted OS}, BL33 stub, loader)"
TDX=$WORK/dl/toradex
$K3 bin2elf --load 0x80000000 "$TDX/bl31.bin" "$A/atf.elf"
# BL32 for the loader's chain; the park image below keeps OP-TEE (board step B2a as it was run)
$K3 bin2elf --load 0x9e800000 "$TDX/bl32.bin" "$A/optee.elf"
if [ -n "$OPTEE" ]; then
	cp "$A/optee.elf" "$A/tee.elf"
else
	$K3 bl32none "$A/bl32none.bin"
	$K3 bin2elf --load 0x9e800000 "$A/bl32none.bin" "$A/tee.elf"
fi
# TF-A's K3 platform enters BL33 at PRELOADED_BL33_BASE 0x80080000 (EL2);
# the stub jumps to the loader, linked at 0x80800000
$K3 bl33stub --target 0x80800000 "$A/stub.bin"
$K3 bin2elf --load 0x80080000 "$A/stub.bin" "$A/stub.elf"
if [ -n "$LOADER_ELF" ]; then
	$K3 elfcheck "$LOADER_ELF" --base 0x80800000
	cp "$LOADER_ELF" "$A/loader.elf"
else
	fit=${LOADER_FIT%@*} off=0
	[ "$fit" != "$LOADER_FIT" ] && off=${LOADER_FIT##*@}
	$K3 fitextract "$fit" --offset "$off" uboot "$A/loader.bin" --strip-ti-cert
	$K3 bin2elf --load 0x80800000 "$A/loader.bin" "$A/loader.elf"
	$K3 elfcheck "$A/loader.elf" --base 0x80800000
fi
for n in atf tee optee stub loader; do rprc "$A/$n.elf" "$A/$n.rprc"; done
"$MCIG" LE 55 "$A/linux.appimage" 0 "$A/atf.rprc" 21 "$A/tee.rprc" 21 "$A/stub.rprc" 21 "$A/loader.rprc" >/dev/null
sign "$A/linux.appimage" "$OUT/linux.appimage.hs_fs"
# B2a: the A53 runs TF-A and OP-TEE and then parks, so the panel stays the R5F's
$K3 bl33stub --park "$A/park.bin"
$K3 bin2elf --load 0x80080000 "$A/park.bin" "$A/park.elf"
rprc "$A/park.elf" "$A/park.rprc"
"$MCIG" LE 55 "$A/linux-park.appimage" 0 "$A/atf.rprc" 21 "$A/optee.rprc" 21 "$A/park.rprc" >/dev/null
sign "$A/linux-park.appimage" "$OUT/linux-park.appimage.hs_fs"

# --- the boot partition and the read-back ------------------------------------------
echo "build: boot partition"
{
	$K3 bootpart -o "$OUT/bootpart-sbl-4MiB.bin" --manifest "$OUT/bootpart.json" \
		--stage1-config "$B/stage1/ti-arm-clang/generated/ti_drivers_config.c" \
		--stage2-config "$B/stage2/ti-arm-clang/generated/ti_drivers_config.c" \
		--piece tiboot3="$OUT/tiboot3.hs_fs.bin" --piece stage2="$OUT/stage2.appimage.hs_fs" \
		--piece mcu="$OUT/mcu-r5f.appimage.hs_fs" --piece linux="$OUT/linux.appimage.hs_fs"
	echo
	TIFS="--component-sha256 2=${SDK_FILE_1#*|} --component-sha256 3=${SDK_FILE_2#*|}"
	# shellcheck disable=SC2086
	for r in tiboot3 stage1-ddrprobe uart-sbl; do
		bin=$B/stage1/ti-arm-clang/sbl_emmc_linux_stage1.release.bin
		[ $r = stage1-ddrprobe ] && bin=$B/stage1-ddrprobe/ti-arm-clang/sbl_emmc_linux_stage1.release.bin
		[ $r = uart-sbl ] && bin=$B/uart/ti-arm-clang/sbl_uart_linux.release.bin
		$K3 checkrom "$OUT/$r.hs_fs.bin" --sbl-bin "$bin" $TIFS
		echo
	done
	$K3 magicword "$B/uart/ti-arm-clang/sbl_uart_linux.release.bin"
	echo
	$K3 checkapp "$OUT/stage2.appimage.hs_fs" --expect-cores 4 --loader stage1 --scratch stage2 \
		--elf 4="$B/stage2/ti-arm-clang/sbl_emmc_linux_stage2.release.out"
	echo
	$K3 checkapp "$OUT/mcu-r5f.appimage.hs_fs" --expect-cores 5 --loader stage2 --scratch mcu --elf 5="$A/mcu-r5f.elf"
	echo
	$K3 checkapp "$OUT/linux.appimage.hs_fs" --expect-cores 0,21,21,21 --loader stage2 --scratch linux \
		--elf 0="$A/atf.elf"
	echo
	echo "B2 (UART SBL loads the same three appimages):"
	$K3 checkapp "$OUT/mcu-r5f.appimage.hs_fs" --loader uart >/dev/null && echo "  mcu-r5f: free of the UART SBL's memory"
	$K3 checkapp "$OUT/stage2.appimage.hs_fs" --loader uart >/dev/null && echo "  stage2:  free of the UART SBL's memory"
	$K3 checkapp "$OUT/linux.appimage.hs_fs" --loader uart >/dev/null && echo "  linux:   free of the UART SBL's memory"
	$K3 checkapp "$OUT/linux-park.appimage.hs_fs" --loader uart --expect-cores 0,21,21
} | tee "$OUT/readback.txt"
(cd "$OUT" && sha256sum tiboot3.hs_fs.bin stage1-ddrprobe.hs_fs.bin uart-sbl.hs_fs.bin stage2.appimage.hs_fs \
	mcu-r5f.appimage.hs_fs linux.appimage.hs_fs linux-park.appimage.hs_fs bootpart-sbl-4MiB.bin > SHA256SUMS)
echo
cat "$OUT/SHA256SUMS"

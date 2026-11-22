#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the Verdin iMX95 boot image from what boot-imx95/fetch.sh fetched:
# the patched System Manager, Toradex's OEI, TF-A and Toradex's U-Boot, and
# imx-mkimage's container with NXP's ELE firmware, the OEI with the LPDDR4X
# training firmware, the SM, the M7's image at 0x80000000 in DDR, U-Boot's
# SPL, and TF-A with U-Boot (imx-mkimage's flash_all_ddr).
#
#   boot-imx95/build.sh <work directory> --m7-bin <zephyr.bin> [--m7-only]
#
# <zephyr.bin>: platform/fw built for verdin_imx95/mimx9596/m7/ddr.
# --m7-only: no A55 chain (imx-mkimage's flash_m7_ddr): only the SM and the
# M7 start; the SM skips the A55's logical machine, which has no image
# (skip=1 in the SM's configuration).
# Output: <work directory>/out/flash.bin, for the eMMC boot partition at
# offset 0 (the boot ROM reads the container at 32 KiB, imx-mkimage's
# IVT offset included in the file).
#
# Host: make, gcc, git, the Zephyr SDK (ZEPHYR_SDK_INSTALL_DIR, for
# aarch64-zephyr-elf), and what U-Boot's build needs (bison, flex, python3,
# OpenSSL's headers).
#
# U-Boot is Toradex's, with its own environment: it boots Torizon as before;
# starting the Supervisor from it is not set up here. Not run on a board
# (2026-11-22).
set -euo pipefail

BI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
WORK=$(cd "${1:?usage: $0 <work directory> --m7-bin <zephyr.bin>}" && pwd -P)
shift
M7_BIN= TARGET=flash_all_ddr
while [ $# -gt 0 ]; do
	case $1 in
	--m7-bin) M7_BIN=$(realpath "$2"); shift 2 ;;
	--m7-only) TARGET=flash_m7_ddr; shift ;;
	*) echo "build.sh: unknown argument $1" >&2; exit 2 ;;
	esac
done
[ -f "$M7_BIN" ] || { echo "build.sh: --m7-bin <zephyr.bin> is needed" >&2; exit 2; }
# shellcheck source=deps.lock
. "$BI/deps.lock"
SRC=$WORK/src FW=$WORK/fw TOOLS=$WORK/tools OUT=$WORK/out
[ -f "$FW/$FW_ELE/mx95${SOC_REV,,}-ahab-container.img" ] ||
	{ echo "build.sh: NXP's firmware is not unpacked (fetch.sh --accept-nxp-eula)" >&2; exit 2; }
PATCHES=("$BI"/patches/imx-sm-toradex/*.patch)
[ "$(cat "$SRC/imx-sm-toradex/.mcui-patched" 2>/dev/null)" = "$SM_COMMIT+$(cat "${PATCHES[@]}" | sha256sum | cut -c1-16)" ] ||
	{ echo "build.sh: the SM tree is not the patched one of deps.lock (run fetch.sh)" >&2; exit 2; }
MK=(TOOLS="$TOOLS" TC_VERSION="$ARM_TC_VERSION")
rm -rf "$OUT" && mkdir -p "$OUT"

echo "build: System Manager ($SM_CONFIG)"
make -C "$SRC/imx-sm-toradex" config="$SM_CONFIG" cfg > "$OUT/sm.log" 2>&1
make -C "$SRC/imx-sm-toradex" config="$SM_CONFIG" "${MK[@]}" clean >> "$OUT/sm.log" 2>&1
make -C "$SRC/imx-sm-toradex" config="$SM_CONFIG" "${MK[@]}" -j"$(nproc)" img >> "$OUT/sm.log" 2>&1 ||
	{ tail -20 "$OUT/sm.log"; exit 1; }

echo "build: OEI ($OEI_BOARD, ddr, $SOC_REV)"
rm -rf "$SRC/imx-oei-toradex/build"
make -C "$SRC/imx-oei-toradex" board="$OEI_BOARD" oei=ddr r="$SOC_REV" "${MK[@]}" -j"$(nproc)" > "$OUT/oei.log" 2>&1 ||
	{ tail -20 "$OUT/oei.log"; exit 1; }

if [ $TARGET = flash_all_ddr ]; then
	XC=${ZEPHYR_SDK_INSTALL_DIR:?build.sh: ZEPHYR_SDK_INSTALL_DIR is not set}/gnu/aarch64-zephyr-elf/bin/aarch64-zephyr-elf-
	[ -x "${XC}gcc" ] || { echo "build.sh: no ${XC}gcc" >&2; exit 2; }
	[ "$(cat "$SRC/imx-atf/.mcui-patched" 2>/dev/null)" = "$ATF_COMMIT+$(sha256sum "$SRC/meta-toradex-nxp/$TDX_ATF_PATCH" | cut -c1-16)" ] ||
		{ echo "build.sh: the TF-A tree is not the patched one of deps.lock (run fetch.sh)" >&2; exit 2; }

	echo "build: TF-A (imx95)"
	rm -rf "$SRC/imx-atf/build"
	make -C "$SRC/imx-atf" PLAT=imx95 SYS_PWR_FULL_CTRL=0 CROSS_COMPILE="$XC" -j"$(nproc)" bl31 \
		> "$OUT/atf.log" 2>&1 || { tail -20 "$OUT/atf.log"; exit 1; }

	echo "build: U-Boot ($UBOOT_DEFCONFIG)"
	rm -rf "$WORK/u-boot"
	make -C "$SRC/u-boot-toradex" O="$WORK/u-boot" CROSS_COMPILE="$XC" "$UBOOT_DEFCONFIG" \
		> "$OUT/u-boot.log" 2>&1 &&
		make -C "$SRC/u-boot-toradex" O="$WORK/u-boot" CROSS_COMPILE="$XC" -j"$(nproc)" \
		>> "$OUT/u-boot.log" 2>&1 || { tail -20 "$OUT/u-boot.log"; exit 1; }
fi

echo "build: container (imx-mkimage $TARGET)"
rm -rf "$WORK/mkimage"
git clone -q "$SRC/imx-mkimage" "$WORK/mkimage"
D=$WORK/mkimage/iMX95
cp "$FW/$FW_ELE/mx95${SOC_REV,,}-ahab-container.img" "$D/"
cp "$FW/$FW_IMX"/firmware/ddr/synopsys/"$LPDDR_TYPE"_{imem,dmem,imem_qb,dmem_qb}"$LPDDR_FW_VERSION".bin "$D/"
cp "$SRC/imx-oei-toradex/build/$OEI_BOARD/ddr/oei-m33-ddr.bin" "$D/"
cp "$SRC/imx-sm-toradex/build/$SM_CONFIG/m33_image.bin" "$D/"
cp "$M7_BIN" "$D/m7_image.bin"
if [ $TARGET = flash_all_ddr ]; then
	cp "$SRC/imx-atf/build/imx95/release/bl31.bin" "$WORK/u-boot/u-boot.bin" \
		"$WORK/u-boot/spl/u-boot-spl.bin" "$D/"
fi
# its Makefile finds its own tool through $(PWD): run it from there
(cd "$WORK/mkimage" && make SOC=iMX95 REV="$SOC_REV" OEI=YES LPDDR_TYPE="$LPDDR_TYPE" \
	LPDDR_FW_VERSION="$LPDDR_FW_VERSION" $TARGET) > "$OUT/mkimage.log" 2>&1 ||
	{ tail -20 "$OUT/mkimage.log"; exit 1; }
grep -q 'CM7:.*entry addr: 0x80000000 load addr: 0x80000000' "$OUT/mkimage.log" ||
	{ echo "build.sh: the M7 image is not at 0x80000000 in the container" >&2; exit 1; }
if [ $TARGET = flash_all_ddr ]; then
	grep -q 'AP:.*u-boot-spl.bin.*a55' "$OUT/mkimage.log" && grep -q 'append u-boot-atf-container.img' "$OUT/mkimage.log" ||
		{ echo "build.sh: the A55's chain is not in the container" >&2; exit 1; }
fi
cp "$D/flash.bin" "$OUT/flash.bin"
(cd "$OUT" && sha256sum flash.bin)

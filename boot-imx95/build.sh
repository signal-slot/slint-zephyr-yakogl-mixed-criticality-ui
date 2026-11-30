#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the Verdin iMX95 boot image from what boot-imx95/fetch.sh fetched:
# imx-mkimage's container with NXP's ELE firmware, Toradex's OEI with the
# LPDDR4X training firmware, Toradex's System Manager with this
# repository's patch, and the M7's image at 0x80000000 in DDR, then the
# A55's side by one of three routes:
#
#   boot-imx95/build.sh <work directory> --m7-bin <zephyr.bin> --a55-bin <zephyr.bin>
#       the fastest start (mkimage-mcui.mak's flash_mcui_direct): TF-A and
#       the Supervisor in the first container, which the boot ROM loads; the
#       System Manager starts the A55 at TF-A and TF-A enters the
#       Supervisor at 0xD0000000 (built with PLAT_NS_IMAGE_OFFSET,
#       patches/imx-atf). No SPL, no U-Boot.
#   boot-imx95/build.sh <work directory> --m7-bin <zephyr.bin> --spl-a55-bin <zephyr.bin>
#       Toradex's SPL, then TF-A and the Supervisor: imx-mkimage's
#       flash_all_ddr with the Supervisor in U-Boot's place in the second
#       container, at 0xD0000000 (UBOOT_LOAD_ADDR), and TF-A built as for
#       --a55-bin. The SPL sets up what the direct route leaves out.
#   boot-imx95/build.sh <work directory> --m7-bin <zephyr.bin> --uboot
#       Toradex's chain (imx-mkimage's flash_all_ddr): U-Boot's SPL, TF-A,
#       Toradex's U-Boot, whose default boot command
#       (u-boot-supervisor.config) starts the Supervisor from
#       /mcui/supervisor.bin on the eMMC's first partition if it is there,
#       else boots as Toradex's does (Torizon).
#   boot-imx95/build.sh <work directory> --m7-bin <zephyr.bin> --m7-only
#       no A55 image (imx-mkimage's flash_m7_ddr): only the SM and the M7
#       start; the SM skips the A55's logical machine (skip=1 in its
#       configuration).
#
# --m7-bin: platform/fw built for verdin_imx95/mimx9596/m7/ddr.
# --a55-bin: the Supervisor built for verdin_imx95/mimx9596/a55 (linked at
# 0xD0000000).
# Output: <work directory>/out/flash.bin, for the eMMC boot partition at
# offset 0 (the boot ROM reads the container at 32 KiB, imx-mkimage's
# IVT offset included in the file).
#
# Host: make, gcc, git, the Zephyr SDK (ZEPHYR_SDK_INSTALL_DIR, for
# aarch64-zephyr-elf), and for --uboot what U-Boot's build needs (bison,
# flex, python3, OpenSSL's headers).
#
# Not run on a board (2026-11-22).
set -euo pipefail

BI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
USAGE="usage: $0 <work directory> --m7-bin <zephyr.bin> (--a55-bin <zephyr.bin> | --spl-a55-bin <zephyr.bin> | --uboot | --m7-only)"
WORK=$(cd "${1:?$USAGE}" && pwd -P)
shift
M7_BIN= A55_BIN= ROUTE=
while [ $# -gt 0 ]; do
	case $1 in
	--m7-bin) M7_BIN=$(realpath "$2"); shift 2 ;;
	--a55-bin) A55_BIN=$(realpath "$2"); ROUTE=${ROUTE:+many}${ROUTE:-direct}; shift 2 ;;
	--spl-a55-bin) A55_BIN=$(realpath "$2"); ROUTE=${ROUTE:+many}${ROUTE:-spl}; shift 2 ;;
	--uboot) ROUTE=${ROUTE:+many}${ROUTE:-uboot}; shift ;;
	--m7-only) ROUTE=${ROUTE:+many}${ROUTE:-m7}; shift ;;
	*) echo "build.sh: unknown argument $1" >&2; exit 2 ;;
	esac
done
[ -f "$M7_BIN" ] || { echo "$USAGE" >&2; exit 2; }
case $ROUTE in
direct) [ -f "$A55_BIN" ] || { echo "build.sh: no $A55_BIN" >&2; exit 2; }
	TARGET=flash_mcui_direct ;;
spl) [ -f "$A55_BIN" ] || { echo "build.sh: no $A55_BIN" >&2; exit 2; }
	TARGET=flash_all_ddr ;;
uboot) TARGET=flash_all_ddr ;;
m7) TARGET=flash_m7_ddr ;;
*) echo "$USAGE" >&2; exit 2 ;;
esac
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

if [ $ROUTE != m7 ]; then
	XC=${ZEPHYR_SDK_INSTALL_DIR:?build.sh: ZEPHYR_SDK_INSTALL_DIR is not set}/gnu/aarch64-zephyr-elf/bin/aarch64-zephyr-elf-
	[ -x "${XC}gcc" ] || { echo "build.sh: no ${XC}gcc" >&2; exit 2; }
	ATF_PATCHES=("$SRC/meta-toradex-nxp/$TDX_ATF_PATCH" "$BI"/patches/imx-atf/*.patch)
	[ "$(cat "$SRC/imx-atf/.mcui-patched" 2>/dev/null)" = "$ATF_COMMIT+$(cat "${ATF_PATCHES[@]}" | sha256sum | cut -c1-16)" ] ||
		{ echo "build.sh: the TF-A tree is not the patched one of deps.lock (run fetch.sh)" >&2; exit 2; }
	ATF_BL33=()
	[ $ROUTE = direct ] || [ $ROUTE = spl ] && ATF_BL33=(PLAT_NS_IMAGE_OFFSET=0xD0000000)
	# The M7's pins stay with the secure world: the LVDS panel's backlight,
	# GPIO2_IO06 and GPIO5_IO04 (patches/imx-atf 0002; the M7 board's
	# backlight-gpios).
	ATF_BL33+=(PLAT_GPIO2_SECURE_PINS=0x40 PLAT_GPIO5_SECURE_PINS=0x10)

	echo "build: TF-A (imx95, BL33 at ${ATF_BL33[*]:-0x90200000})"
	rm -rf "$SRC/imx-atf/build"
	make -C "$SRC/imx-atf" PLAT=imx95 SYS_PWR_FULL_CTRL=0 "${ATF_BL33[@]}" CROSS_COMPILE="$XC" \
		-j"$(nproc)" bl31 > "$OUT/atf.log" 2>&1 || { tail -20 "$OUT/atf.log"; exit 1; }
fi

if [ $ROUTE = uboot ] || [ $ROUTE = spl ]; then
	echo "build: U-Boot ($UBOOT_DEFCONFIG)"
	rm -rf "$WORK/u-boot"
	# Toradex's configuration with the boot command of u-boot-supervisor.config
	make -C "$SRC/u-boot-toradex" O="$WORK/u-boot" CROSS_COMPILE="$XC" "$UBOOT_DEFCONFIG" \
		> "$OUT/u-boot.log" 2>&1 &&
		(cd "$WORK/u-boot" && "$SRC/u-boot-toradex/scripts/kconfig/merge_config.sh" -m \
			.config "$BI/u-boot-supervisor.config") >> "$OUT/u-boot.log" 2>&1 &&
		make -C "$SRC/u-boot-toradex" O="$WORK/u-boot" CROSS_COMPILE="$XC" olddefconfig \
		>> "$OUT/u-boot.log" 2>&1 &&
		make -C "$SRC/u-boot-toradex" O="$WORK/u-boot" CROSS_COMPILE="$XC" -j"$(nproc)" \
		>> "$OUT/u-boot.log" 2>&1 || { tail -20 "$OUT/u-boot.log"; exit 1; }
	grep -qxF "$(grep '^CONFIG_BOOTCOMMAND=' "$BI/u-boot-supervisor.config")" "$WORK/u-boot/.config" ||
		{ echo "build.sh: U-Boot's boot command is not u-boot-supervisor.config's" >&2; exit 1; }
fi

echo "build: container ($TARGET)"
rm -rf "$WORK/mkimage"
git clone -q "$SRC/imx-mkimage" "$WORK/mkimage"
D=$WORK/mkimage/iMX95
cp "$FW/$FW_ELE/mx95${SOC_REV,,}-ahab-container.img" "$D/"
cp "$FW/$FW_IMX"/firmware/ddr/synopsys/"$LPDDR_TYPE"_{imem,dmem,imem_qb,dmem_qb}"$LPDDR_FW_VERSION".bin "$D/"
cp "$SRC/imx-oei-toradex/build/$OEI_BOARD/ddr/oei-m33-ddr.bin" "$D/"
cp "$SRC/imx-sm-toradex/build/$SM_CONFIG/m33_image.bin" "$D/"
cp "$M7_BIN" "$D/m7_image.bin"
case $ROUTE in
direct) cp "$SRC/imx-atf/build/imx95/release/bl31.bin" "$D/"
	cp "$A55_BIN" "$D/supervisor.bin"
	cp "$BI/mkimage-mcui.mak" "$D/mcui.mak" ;;
uboot) cp "$SRC/imx-atf/build/imx95/release/bl31.bin" "$WORK/u-boot/u-boot.bin" \
		"$WORK/u-boot/spl/u-boot-spl.bin" "$D/" ;;
# the Supervisor in U-Boot's place in the second container, at its own address
spl) cp "$SRC/imx-atf/build/imx95/release/bl31.bin" "$WORK/u-boot/spl/u-boot-spl.bin" "$D/"
	cp "$A55_BIN" "$D/u-boot.bin" ;;
esac
MKARGS=(SOC=iMX95 REV="$SOC_REV" OEI=YES LPDDR_TYPE="$LPDDR_TYPE" LPDDR_FW_VERSION="$LPDDR_FW_VERSION")
[ $ROUTE = spl ] && MKARGS+=(UBOOT_LOAD_ADDR=0xD0000000)
# imx-mkimage's Makefile finds its tool through $(PWD): run it from there.
# The direct route builds the tool and the OEI with the DRAM firmware through
# flash_m7_ddr first, then composes with mcui.mak over the same soc.mak.
if [ $ROUTE = direct ]; then
	(cd "$WORK/mkimage" && make "${MKARGS[@]}" flash_m7_ddr &&
		make -C iMX95 -f mcui.mak SOC_DIR=iMX95 "${MKARGS[@]}" flash_mcui_direct) \
		> "$OUT/mkimage.log" 2>&1 || { tail -20 "$OUT/mkimage.log"; exit 1; }
else
	(cd "$WORK/mkimage" && make "${MKARGS[@]}" $TARGET) > "$OUT/mkimage.log" 2>&1 ||
		{ tail -20 "$OUT/mkimage.log"; exit 1; }
fi
grep -q 'CM7:.*entry addr: 0x80000000 load addr: 0x80000000' "$OUT/mkimage.log" ||
	{ echo "build.sh: the M7 image is not at 0x80000000 in the container" >&2; exit 1; }
case $ROUTE in
direct) grep -q 'AP:.*bl31.bin.*a55 addr: 0x8a200000' "$OUT/mkimage.log" &&
	grep -q 'Data:.*supervisor.bin.*a55' "$OUT/mkimage.log" ||
		{ echo "build.sh: TF-A and the Supervisor are not in the first container" >&2; exit 1; } ;;
uboot | spl) grep -q 'AP:.*u-boot-spl.bin.*a55' "$OUT/mkimage.log" &&
	grep -q 'append u-boot-atf-container.img' "$OUT/mkimage.log" ||
		{ echo "build.sh: the A55's chain is not in the container" >&2; exit 1; } ;;
esac
cp "$D/flash.bin" "$OUT/flash.bin"
(cd "$OUT" && sha256sum flash.bin)

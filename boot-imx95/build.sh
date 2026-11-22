#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# Build the Verdin iMX95 boot image from what boot-imx95/fetch.sh fetched:
# the patched System Manager, Toradex's OEI, and imx-mkimage's container
# with NXP's ELE firmware, the OEI with the LPDDR4X training firmware, the
# SM and the M7's image at 0x80000000 in DDR (imx-mkimage's flash_m7_ddr).
#
#   boot-imx95/build.sh <work directory> --m7-bin <zephyr.bin>
#
# <zephyr.bin>: platform/fw built for verdin_imx95/mimx9596/m7/ddr.
# Output: <work directory>/out/flash.bin, for the eMMC boot partition at
# offset 0 (the boot ROM reads the container at 32 KiB, imx-mkimage's
# IVT offset included in the file).
#
# Not yet: the A55's side (SPL, TF-A and what they start; imx-mkimage's
# flash_all_ddr). With this image only the SM and the M7 start; the SM skips
# the A55's logical machine, which has no image (skip=1 in the SM's
# configuration). Not run on a board (2026-11-22).
set -euo pipefail

BI=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
WORK=$(cd "${1:?usage: $0 <work directory> --m7-bin <zephyr.bin>}" && pwd -P)
shift
M7_BIN=
while [ $# -gt 0 ]; do
	case $1 in
	--m7-bin) M7_BIN=$(realpath "$2"); shift 2 ;;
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

echo "build: container (imx-mkimage flash_m7_ddr)"
rm -rf "$WORK/mkimage"
git clone -q "$SRC/imx-mkimage" "$WORK/mkimage"
D=$WORK/mkimage/iMX95
cp "$FW/$FW_ELE/mx95${SOC_REV,,}-ahab-container.img" "$D/"
cp "$FW/$FW_IMX"/firmware/ddr/synopsys/"$LPDDR_TYPE"_{imem,dmem,imem_qb,dmem_qb}"$LPDDR_FW_VERSION".bin "$D/"
cp "$SRC/imx-oei-toradex/build/$OEI_BOARD/ddr/oei-m33-ddr.bin" "$D/"
cp "$SRC/imx-sm-toradex/build/$SM_CONFIG/m33_image.bin" "$D/"
cp "$M7_BIN" "$D/m7_image.bin"
# its Makefile finds its own tool through $(PWD): run it from there
(cd "$WORK/mkimage" && make SOC=iMX95 REV="$SOC_REV" OEI=YES LPDDR_TYPE="$LPDDR_TYPE" \
	LPDDR_FW_VERSION="$LPDDR_FW_VERSION" flash_m7_ddr) > "$OUT/mkimage.log" 2>&1 ||
	{ tail -20 "$OUT/mkimage.log"; exit 1; }
grep -q 'CM7:.*entry addr: 0x80000000 load addr: 0x80000000' "$OUT/mkimage.log" ||
	{ echo "build.sh: the M7 image is not at 0x80000000 in the container" >&2; exit 1; }
cp "$D/flash.bin" "$OUT/flash.bin"
(cd "$OUT" && sha256sum flash.bin)

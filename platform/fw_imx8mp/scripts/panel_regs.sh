#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Read the display chain's registers from Linux and name them.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/panel_regs.sh [label]
#
# This is the measurement docs/step4-panel-takeover.md quotes before and after
# each step: who is scanning out of what, whether the panel is still on, and
# whether the backlight is lit. It only reads.
#
# Only offsets that are known to answer are read. Reserved offsets in the
# LCDIF bus-error rather than returning zero, and mmio_rd dumps core on them,
# so the windows below stop short: 0x000..0x01c, then 0x200 on its own, then
# 0x208..0x214. **0x204 and 0x2c are two of the reserved ones** -- reading
# 0x200 with a count of six kills the reader at its second word. (The
# scan-out address is at 0x20c, not 0x1c0.)
set -e

HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}
: "${BOARD_PW:?set BOARD_PW to the board sudo password}"
[ -n "$1" ] && echo "--- $1"

printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes "$HOST" '
read -r P
sudo() { printf "%s\n" "$P" | command sudo -S -p "" "$@"; }
sudo ./mmio_rd 0x32e80000 8      # LCDIF CTRL..VSYN_HSYN_WIDTH
sudo ./mmio_rd 0x32e80200 1      # LCDIF CTRLDESCL0_1 (0x204 bus-errors)
sudo ./mmio_rd 0x32e80208 4      # LCDIF CTRLDESCL0_3..CTRLDESCL0_5
sudo ./mmio_rd 0x32e60004 1      # DSIM STATUS
sudo ./mmio_rd 0x30680000 1      # PWM3 PWMCR
' | awk '
BEGIN {
	n["0x32e80000"] = "LCDIF CTRL           (0x08 = INV_PXCK)"
	n["0x32e80010"] = "LCDIF DISP_PARA      bit31 DISP_ON"
	n["0x32e80014"] = "LCDIF DISP_SIZE      (h<<16)|w"
	n["0x32e80018"] = "LCDIF HSYN_PARA"
	n["0x32e8001c"] = "LCDIF VSYN_PARA"
	n["0x32e80200"] = "LCDIF CTRLDESCL0_1   (h<<16)|w"
	n["0x32e80208"] = "LCDIF CTRLDESCL0_3   pitch in the low half"
	n["0x32e8020c"] = "LCDIF CTRLDESCL_LOW0_4   ** the scan-out address **"
	n["0x32e80210"] = "LCDIF CTRLDESCL_HIGH0_4"
	n["0x32e80214"] = "LCDIF CTRLDESCL0_5   bit31 layer EN, bit30 SHADOW_LOAD"
	n["0x32e60004"] = "DSIM  STATUS         bit31 PLL stable"
	n["0x30680000"] = "PWM3  PWMCR          bit0 backlight EN"
}
/^0x/ {
	a = $1; sub(":", "", a)
	if (a in n) printf "%-12s %s   %s\n", a, $2, n[a]
	else        printf "%-12s %s\n", a, $2
}'

#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# One-time board provisioning for the M7 firmware. Needs a reboot.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/provision.sh [build dir]
#
# What it changes, and why:
#   * installs mcui-imx8mp_hmp_overlay.dtbo next to Toradex's overlays and
#     puts it in overlays.txt, keeping every overlay already listed. Without an
#     HMP overlay Linux has no imx8mp-cm7 node and no remoteproc at all; with
#     Toradex's the M7 gets 16 MiB, which is not enough (see the .dts).
#   * appends clk-imx8mp.mcore_booted=1 to tdxargs, keeping whatever is already
#     there. The i.MX8MP clock driver gates the M7's clocks without it.
# It does not touch bootcmd or /boot/m7fw.bin: the U-Boot bootaux prime that
# the M7 needs must already be set up (Toradex's Cortex-M remoteproc set-up).
#
# overlays.txt is the board's only record of which overlays to apply and an
# empty one costs the panel, so it is rewritten through a temporary file and
# the result is checked before the old one is replaced.
#
# Undo: remove mcui-imx8mp_hmp_overlay.dtbo from overlays.txt and reboot.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
BUILD=${1:-$MCUI_ROOT/build/m7}
. "$(dirname -- "$0")/board_sh.sh"
DTBO=mcui-imx8mp_hmp_overlay.dtbo

scp -o BatchMode=yes "$BUILD/$DTBO" "$HOST:/home/torizon/$DTBO"

board_sh '
DTBO='"$DTBO"'
DTB=$(ls -d /boot/ostree/*/dtb | head -1)

sudo cp "/home/torizon/$DTBO" "$DTB/overlays/$DTBO"

# Keep every overlay already listed; add ours, and drop the Toradex HMP one if
# the board has it, because the two would reserve the same addresses twice.
NEW=""
for o in $(sed -n "s/^fdt_overlays=//p" "$DTB/overlays.txt"); do
	[ "$o" = "verdin-imx8mp_hmp_overlay.dtbo" ] && continue
	[ "$o" = "$DTBO" ] && continue
	NEW="$NEW $o"
done
NEW="${NEW# } $DTBO"

printf "fdt_overlays=%s\n" "$NEW" > /tmp/overlays.txt.new
for o in $(sed -n "s/^fdt_overlays=//p" /tmp/overlays.txt.new); do
	[ -f "$DTB/overlays/$o" ] || { echo "missing overlay $o, not installing" >&2; exit 1; }
done
sudo cp "$DTB/overlays.txt" "$DTB/overlays.txt.mcui-backup"
sudo cp /tmp/overlays.txt.new "$DTB/overlays.txt"

# Keep the existing kernel arguments and add the one the M7 needs. A failed
# read must not turn into "the variable was empty": tdxargs carries settings
# that belong to other work on this board, and overwriting it costs them.
sudo fw_printenv -n tdxargs > /tmp/tdxargs.old
ARGS=$(cat /tmp/tdxargs.old)
[ -n "$ARGS" ] || { echo "tdxargs read back empty, refusing to write" >&2; exit 1; }
case " $ARGS " in
*" clk-imx8mp.mcore_booted=1 "*) ;;
*) sudo fw_setenv tdxargs "$ARGS clk-imx8mp.mcore_booted=1" ;;
esac

echo "=== overlays.txt ==="; cat "$DTB/overlays.txt"
echo "=== tdxargs     ==="; sudo fw_printenv tdxargs
echo "=== bootcmd     ==="; sudo fw_printenv bootcmd
echo "=== m7fw.bin    ==="; ls -l /boot/m7fw.bin
'

echo
echo "### provisioned. U-Boot applies the overlay on the next boot."

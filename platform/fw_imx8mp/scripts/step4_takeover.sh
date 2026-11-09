#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
#
# Step 4 of docs/integration.md's boot order, one phase per run: Linux lets go
# of the panel and the M7 takes it over. docs/step4-panel-takeover.md is the
# write-up, with the register reads each phase produces.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/step4_takeover.sh <phase> [build dir]
#
# Phases, in order:
#   check     is the board still provisioned the way the M7 needs?
#   start     load the M7 firmware through remoteproc; it does not touch the
#             panel yet (M7_CONTROL->takeover is 0)
#   release   stop the demo container so Linux's DRM has no client, and show
#             that the LCDIF, the DSIM and the backlight all keep running
#   takeover  set the takeover knob; the M7 adopts the live LCDIF and starts
#             flipping between its own two scan-out buffers
#   restore   give the panel back: point the LCDIF at the address Linux was
#             scanning, stop the M7 flipping, restart the demo container
#   regs      read the chain's registers and stop
#
# The board is shared, so take the board lock around each run.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
HERE=$(CDPATH= cd -- "$(dirname -- "$0")" && pwd)
PHASE=${1:?usage: step4_takeover.sh check|start|release|takeover|restore|regs [build dir]}
BUILD=${2:-$MCUI_ROOT/build/fw_imx8mp}
HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}
: "${BOARD_PW:?set BOARD_PW to the board sudo password}"
. "$HERE/board_sh.sh"

# struct m7_control at M7_CTRL_ADDR, one word per field (src/m7_mem.h).
CTRL_TAKEOVER=0x81000820

# LCDIFv3 registers this script writes, on the restore path only.
LCDIF_LOW0_4=0x32e8020c
LCDIF_HIGH0_4=0x32e80210
LCDIF_DESC5=0x32e80214
# CTRLDESCL0_5 with EN | SHADOW_LOAD_EN | BPP_32_ARGB8888, i.e. the value the
# board's own Linux keeps there (0x89000000) plus the latch bit.
LCDIF_DESC5_LATCH=0xc9000000

# The container that draws the Torizon demo, i.e. Linux's DRM client.
DEMO=${DEMO:-sarta}

case "$PHASE" in
check)
	board_sh '
	echo "== /proc/cmdline"; cat /proc/cmdline
	echo "== remoteproc"; ls /sys/class/remoteproc/; cat /sys/class/remoteproc/remoteproc0/state
	echo "== uptime"; uptime
	echo "== DRM client"; docker ps --format "{{.Names}} {{.Image}} {{.Status}}"
	'
	;;
start)
	"$HERE/start.sh" "$BUILD"
	# Slint needs a moment to lay the safety layer out for the first time.
	board_sh 'sleep 3; echo "remoteproc: $(cat /sys/class/remoteproc/remoteproc0/state)"'
	"$HERE/status.sh"
	;;
release)
	# Stopping the demo drops the last DRM master. Linux's fbdev emulation
	# takes the CRTC over and keeps it enabled, so this is the operation
	# that gets DRM out of the way *without* stopping the chain -- unlike
	# unbinding the driver, which runs the full disable path.
	board_sh "docker stop $DEMO; sleep 2; docker ps --format '{{.Names}} {{.Status}}'"
	"$HERE/panel_regs.sh" "after the demo container stopped"
	;;
takeover)
	board_sh "sudo ./mmio_rd $CTRL_TAKEOVER = 1; sleep 2"
	"$HERE/status.sh"
	"$HERE/panel_regs.sh" "after the M7 took the panel"
	;;
restore)
	# Put back the address Linux was scanning when the M7 adopted the
	# chain, then stop the M7 flipping, then let the demo have it again.
	PREV=$("$HERE/status.sh" | awk '$1 == "lcdif_prev_fb" { print $2 }')
	echo "restoring the scan-out address Linux had: $PREV"
	board_sh "sudo ./mmio_rd $CTRL_TAKEOVER = 0; sleep 1"
	case "$PREV" in
	0x[0-9a-f]*)
		board_sh "
		sudo ./mmio_rd $LCDIF_LOW0_4 = $PREV
		sudo ./mmio_rd $LCDIF_HIGH0_4 = 0
		sudo ./mmio_rd $LCDIF_DESC5 = $LCDIF_DESC5_LATCH
		sleep 1
		"
		;;
	*) echo "no address on record; leaving the LCDIF where it is" >&2 ;;
	esac
	board_sh "docker start $DEMO; sleep 3; docker ps --format '{{.Names}} {{.Status}}'"
	"$HERE/panel_regs.sh" "after the panel went back to Linux"
	;;
regs)
	"$HERE/panel_regs.sh" "${2:-registers}"
	;;
*)
	echo "unknown phase '$PHASE'" >&2; exit 1 ;;
esac

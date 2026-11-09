#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Load and start the M7 firmware through Linux remoteproc.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/start.sh [build dir]
#
# `stop` first because U-Boot's bootaux prime leaves the M7 running the prime
# firmware, which imx_rproc reports as detached rather than offline.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
BUILD=${1:-$MCUI_ROOT/build/m7}
. "$(dirname -- "$0")/board_sh.sh"

scp -o BatchMode=yes "$BUILD/zephyr/zephyr.elf" "$HOST:/home/torizon/mcui_m7.elf"

board_sh '
sudo sh -c "
	echo stop > /sys/class/remoteproc/remoteproc0/state 2>/dev/null || true
	printf /home/torizon > /sys/module/firmware_class/parameters/path
	echo mcui_m7.elf > /sys/class/remoteproc/remoteproc0/firmware
	echo start > /sys/class/remoteproc/remoteproc0/state
"
sleep 1
echo "remoteproc state: $(cat /sys/class/remoteproc/remoteproc0/state)"
'

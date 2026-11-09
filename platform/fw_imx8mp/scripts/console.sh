#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Read the M7's console ring out of DDR and print it.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/console.sh [--raw]
#
# The M7 has no serial console on this carrier, so printk goes to a 16 KiB ring
# in the non-cacheable part of its carveout (CONFIG_RAM_CONSOLE, src/m7_mem.h).
# Two ways to it, and the second is why this script exists:
#
#   /sys/kernel/debug/remoteproc/remoteproc0/trace0 -- the same memory, exposed
#   by remoteproc because the ring is an RSC_TRACE entry. Easiest, and it needs
#   remoteproc to have loaded the firmware IN THIS BOOT.
#
#   mmio_rd over the ring's physical address -- works whatever remoteproc
#   thinks, including when the M7 was started by an earlier boot, when the
#   trace file has gone, and when the firmware has stopped running. A firmware
#   that died has its last words here and nowhere else.
#
# This is the tool for "the M7 stopped": a Zephyr fatal error prints its
# reason, its faulting PC and a register dump into this ring before it halts,
# and that survives for as long as the DDR is powered.
set -e

HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}
RAMLOG=0x81001000
WORDS=4096          # 16 KiB, M7_RAMLOG_SIZE
: "${BOARD_PW:?set BOARD_PW to the board sudo password}"

raw=$(printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes -o ConnectTimeout=10 "$HOST" "
read -r P
sudo() { printf '%s\n' \"\$P\" | command sudo -S -p '' \"\$@\"; }
if [ -r /sys/kernel/debug/remoteproc/remoteproc0/trace0 ] ||
   sudo test -r /sys/kernel/debug/remoteproc/remoteproc0/trace0; then
	echo '### trace0'
	sudo cat /sys/kernel/debug/remoteproc/remoteproc0/trace0 2>/dev/null || true
fi
echo '### ring at $RAMLOG'
sudo ./mmio_rd $RAMLOG $WORDS raw 2>/dev/null | base64
")

if [ "${1:-}" = "--raw" ]; then
	printf '%s\n' "$raw"
	exit 0
fi

# The words come back base64'd so that a ring full of arbitrary bytes cannot
# be mangled by the ssh channel or by a locale. Everything before the marker is
# already text.
printf '%s\n' "$raw" | sed -n '1,/^### ring at/p'
printf '%s\n' "$raw" | sed -n '/^### ring at/,$p' | tail -n +2 |
	base64 -d 2>/dev/null | tr -c '\11\12\15\40-\176' '.' |
	sed 's/\.\{4,\}/\n/g' | grep -v '^\s*$' || true

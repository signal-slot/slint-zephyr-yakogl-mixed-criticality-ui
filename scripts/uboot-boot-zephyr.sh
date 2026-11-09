#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Boot the Zephyr images (A53 Supervisor + MCU R5F firmware) from U-Boot
# on the Verdin AM62P / Dahlia over the X18 debug UARTs.  Images must already be
# in /mcui/ on the eMMC root (see docs/uboot-boot.md).
#   usage: uboot-boot-zephyr.sh [--reboot [user@]<board>] [--capture-seconds N]
set -u
# Environment:
#   BOARD_UART  /dev/serial/by-id prefix of the Dahlia X18 FT4232HL, without
#               the -ifNN-port0 suffix, e.g.
#               /dev/serial/by-id/usb-Toradex_AG_Dahlia_V1.1C_<serial>
#               (or set A53_TTY / R5_TTY directly)
#   BOARD_PW    the board's sudo password, needed with --reboot only; it goes
#               on ssh's standard input, never on a command line.  ssh itself
#               logs in with a key (BatchMode).
HERE=$(cd "$(dirname "$0")" && pwd)
A53=${A53_TTY:-${BOARD_UART:?set BOARD_UART=/dev/serial/by-id/usb-Toradex_AG_Dahlia_<rev>_<serial> or A53_TTY}-if03-port0}   # UART_3: U-Boot / A53 console
R5=${R5_TTY:-${BOARD_UART:?set BOARD_UART=/dev/serial/by-id/usb-Toradex_AG_Dahlia_<rev>_<serial> or R5_TTY}-if02-port0}     # UART_4: MCU R5F console
PROMPT="Verdin AM62P # "
LOG=${LOG_DIR:-/tmp}
CAP=30
REBOOT_HOST=""
while [ $# -gt 0 ]; do case "$1" in --reboot) REBOOT_HOST=$2; shift 2;; --capture-seconds) CAP=$2; shift 2;; *) shift;; esac; done
if [ -n "$REBOOT_HOST" ]; then : "${BOARD_PW:?set BOARD_PW to the board sudo password}"; fi
python3 "$HERE/uboot-serial.py" "$R5" log $((CAP + 120)) > "$LOG/uart4_r5f.log" 2>&1 &
echo $! > "$LOG/uart4_logger.pid"
# arm the autoboot catcher before triggering the reboot: U-Boot's window is 1 s
timeout 300 python3 "$HERE/uboot-serial.py" "$A53" wait-prompt --prompt "$PROMPT" --timeout 280 > "$LOG/uboot_wait.log" 2>&1 &
WAIT_PID=$!
sleep 1
if [ -n "$REBOOT_HOST" ]; then
  case "$REBOOT_HOST" in *@*) ;; *) REBOOT_HOST=torizon@$REBOOT_HOST;; esac
  printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes -o ConnectTimeout=8 "$REBOOT_HOST" \
    'sudo -S -p "" systemctl reboot' >/dev/null 2>&1
fi
wait $WAIT_PID || { echo "U-Boot prompt not reached"; exit 1; }
timeout 150 python3 "$HERE/uboot-serial.py" "$A53" cmd --prompt "$PROMPT" --timeout 40 \
  'ext4load mmc 0:1 0xa0000000 /mcui/r5_ddr.bin' 'cp.b 0xa0000000 0x9b900000 ${filesize}' \
  'ext4load mmc 0:1 0xa0000000 /mcui/r5_tcm.bin' 'cp.b 0xa0000000 0x9b880000 ${filesize}' \
  'ext4load mmc 0:1 0x82000000 /mcui/zephyr_a53.bin' 'dcache off' 'icache off' 2>&1 | tr -d '\r' | grep -E "bytes read|Fail|Unknown"
echo "=== A53 (UART_3) ==="
timeout $((CAP + 10)) python3 "$HERE/uboot-serial.py" "$A53" cmd --prompt "@@never@@" --timeout "$CAP" 'go 0x82000000' 2>&1 | sed 's/\x1b\[[0-9;]*m//g' | tr -d '\r' | grep -vE "^\s*$|timeout waiting"
echo "=== R5F (UART_4) ==="
sed 's/\x1b\[[0-9;]*m//g' "$LOG/uart4_r5f.log" | tr -d '\r' | grep -vE "^\s*$" | tail -60

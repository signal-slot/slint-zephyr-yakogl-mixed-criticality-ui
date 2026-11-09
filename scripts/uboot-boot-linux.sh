#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# With the Zephyr auto-boot persisted (bootcmd boots Zephyr directly),
# this catches U-Boot and runs the saved original bootcmd to boot Torizon Linux
# once (e.g. to deploy new images).  bootdelay=1 leaves a 1 s catch window.
#   usage: uboot-boot-linux.sh [--reboot [user@]<board>]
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
A53=${A53_TTY:-${BOARD_UART:?set BOARD_UART=/dev/serial/by-id/usb-Toradex_AG_Dahlia_<rev>_<serial> or A53_TTY}-if03-port0}
PROMPT="Verdin AM62P # "
LOG=${LOG_DIR:-/tmp}
REBOOT_HOST=""
while [ $# -gt 0 ]; do case "$1" in --reboot) REBOOT_HOST=$2; shift 2;; *) shift;; esac; done
if [ -n "$REBOOT_HOST" ]; then : "${BOARD_PW:?set BOARD_PW to the board sudo password}"; fi
# bootdelay=0 leaves no countdown, so spam CR continuously to catch U-Boot,
# then run the saved original bootcmd (Linux).  The reboot is triggered by the
# caller (from Linux with --reboot, or send 'kernel reboot cold' on the Zephyr
# shell first).
if [ -n "$REBOOT_HOST" ]; then
  case "$REBOOT_HOST" in *@*) ;; *) REBOOT_HOST=torizon@$REBOOT_HOST;; esac
  printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes -o ConnectTimeout=8 "$REBOOT_HOST" \
    'sudo -S -p "" systemctl reboot' >/dev/null 2>&1
fi
python3 - "$A53" <<'PY'
import sys, os, time, select, importlib.util
spec=importlib.util.spec_from_file_location("us","scripts/uboot-serial.py"); us=importlib.util.module_from_spec(spec); spec.loader.exec_module(us)
fd=us.open_tty(sys.argv[1]); end=time.time()+90; buf=b""; got=False
while time.time()<end:
    os.write(fd,b"\r")
    r,_,_=select.select([fd],[],[],0.02)
    if r:
        try: buf+=os.read(fd,4096)
        except BlockingIOError: pass
        if b"Verdin AM62P #" in buf: got=True; break
if got:
    os.write(fd,b"run bootcmd_orig\r"); time.sleep(0.5); print("booting Linux...")
else:
    sys.exit("U-Boot prompt not reached")
PY

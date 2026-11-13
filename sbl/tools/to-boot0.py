#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Send the Verdin AM62P from the SBL chain (eMMC boot1) back to the chain in
boot0 (Toradex's, to Torizon) over the A53 console, without the recovery
button.

  to-boot0.py <port> [--no-reboot] [--seconds N] [--word WORD] [--log FILE]

<port> as for uart-send.py: a tty device (set to 115200 8N1 raw here),
rfc2217://<host>:<port> (needs pyserial) or tcp:<host>:<port>. Take the
address from the environment, never from a file.

What it does: types `kernel reboot cold` into the Supervisor's shell (unless
--no-reboot: then reset or power-cycle the board yourself after starting
this), then sends the request word every 10 ms. The second-stage loader
(yakogl driver/samples/zephyr/boot_stage2, BOOT_STAGE2_BOOT0_ON_REQUEST) looks
at its console while it runs; on the word (BOOT_STAGE2_BOOT0_WORD, the default
is the one here) it writes EXT_CSD PARTITION_CONFIG = 0x48 (boot0), reads it
back and resets the SoC. Sending stops the moment the loader says it saw the
word: Toradex's U-Boot is next on this console, and a key there stops its
autoboot. It also stops when the loader's own line ("bs2: ...") shows that it
went on without the word. (The request was a single 'T' until 2026-11-13; a
serial adapter plugged into a PC was enough to send one.)

Exit status 0 when the loader reported PARTITION_CONFIG ... -> 0x48, 1 when it
reported a failure, 2 when nothing was seen in time or the loader went on
without the word. The console text is
shown (and logged with --log) for 15 s after the switch.

Back to this chain, in Torizon:
  sudo mmc bootpart enable 2 1 /dev/mmcblk0     (PARTITION_CONFIG 0x50)
"""
import argparse
import os
import select
import socket
import sys
import termios
import time


class Port:
    def __init__(self, spec):
        self.ser = None
        self.fd = None
        if spec.startswith('rfc2217://'):
            import serial
            # one timeout, set at open (uart-send.py: the bridge did not
            # answer a renegotiation in time)
            self.ser = serial.serial_for_url(spec, baudrate=115200, timeout=0.01)
            self.write = self.ser.write
        elif spec.startswith('tcp:'):
            _, host, port = spec.split(':')
            self.s = socket.create_connection((host, int(port)), timeout=10)
            self.s.setblocking(False)
            self.fd = self.s.fileno()
            self.write = self.s.sendall
        else:
            self.fd = os.open(spec, os.O_RDWR | os.O_NOCTTY)
            a = termios.tcgetattr(self.fd)
            a[0] = 0
            a[1] = 0
            a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            a[3] = 0
            a[4] = a[5] = termios.B115200
            a[6][termios.VMIN] = 0
            a[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, a)
            self.write = lambda b: os.write(self.fd, b)

    def read(self, wait):
        """Whatever arrives within `wait` seconds (maybe nothing)."""
        if self.ser is not None:
            return self.ser.read(4096)  # blocks for the port's 10 ms at most
        r, _, _ = select.select([self.fd], [], [], wait)
        if not r:
            return b''
        try:
            return os.read(self.fd, 4096)
        except BlockingIOError:
            return b''


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('port')
    ap.add_argument('--no-reboot', action='store_true',
                    help="do not type 'kernel reboot cold' first")
    ap.add_argument('--seconds', type=float, default=20.0,
                    help="how long to keep sending the word (default 20)")
    ap.add_argument('--word', default='YK-BOOT0-9E3A71C5',
                    help="the loader's BOOT_STAGE2_BOOT0_WORD")
    ap.add_argument('--log')
    args = ap.parse_args()
    port = Port(args.port)
    word = args.word.encode('ascii')
    log = open(args.log, 'ab') if args.log else None

    def show(data):
        if data:
            sys.stdout.write(data.decode('ascii', 'replace'))
            sys.stdout.flush()
            if log:
                log.write(data)
                log.flush()

    if not args.no_reboot:
        port.write(b'\r\nkernel reboot cold\r\n')
        end = time.monotonic() + 0.2
        while time.monotonic() < end:
            show(port.read(0.01))

    seen = b''
    result = 2
    end = time.monotonic() + args.seconds
    sending = True
    while time.monotonic() < end:
        if sending:
            port.write(word)
        data = port.read(0.01)
        show(data)
        seen = (seen + data)[-4096:]
        if sending and b'on the console: eMMC boot partition 1 (boot0)' in seen:
            # the loader has it: not one more byte, U-Boot is next
            sending = False
            end = time.monotonic() + 15.0
        elif sending and b'bs2: ' in seen:
            # the loader's line of a normal boot: it went on without the word
            result = 3
            break
        if not sending and result == 2:
            if b'-> 0x48 (wanted 0x48)' in seen:
                result = 0
            elif b'boot0 request failed' in seen:
                result = 1
    sys.stdout.write('\n')
    print({0: "to-boot0: the loader switched the eMMC to boot0 and reset the SoC",
           1: "to-boot0: the loader saw the word but the switch failed; the board boots the SBL chain",
           2: "to-boot0: no answer from the loader"
              if sending else "to-boot0: the loader saw the word; no result line",
           3: "to-boot0: the loader started the SBL chain without seeing the word"}[result])
    return min(result, 2)


if __name__ == '__main__':
    sys.exit(main())

#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Feed the Verdin UART SBL (board step B2) its appimages over XMODEM-1K and
then show the console.

  uart-send.py <port> <file> [<file> ...] [--log FILE] [--console SECONDS]

<port> is a tty device (/dev/ttyUSB0; set to 115200 8N1 raw here) or
rfc2217://<host>:<port> for an RFC 2217 bridge (needs pyserial),
tcp:<host>:<port> for a raw TCP serial bridge (the bridge's own line
settings apply; no RFC 2217). Take the address from the environment, never
from a file.

The protocol is TI's (tools/boot/uart_bootloader.py with the UART SBL's
drivers/bootloader/xmodem.c): per file, the SBL receives it with XMODEM
(CRC, 1024-byte blocks), loads it, and answers with a 4-byte status it
sends with XMODEM (128-byte block): "SUCC", "FAIL" or "EXCD". After the last
file the word "EOFT" is sent as a file of its own; the SBL then waits 5 s
and starts the cores. TI's script also sends the SBL itself over the ROM's
UART boot; here the ROM got it over USB DFU, so only the files are sent.

Text the board prints before the first transfer (the [YKUART] report) is
shown: a 'C' counts as the receiver's request only when 0.3 s of silence
follows it. Exit status 0 when every file was answered SUCC.
"""
import argparse
import os
import select
import socket
import struct
import sys
import termios
import time

SOH, STX, EOT, ACK, NAK, CAN = 0x01, 0x02, 0x04, 0x06, 0x15, 0x18
STATUS = {0x53554343: 'SUCC', 0x4641494C: 'FAIL', 0x45584344: 'EXCD'}


def crc16(data):
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


class Port:
    def __init__(self, spec, log):
        self.log = log
        self.ser = None
        if spec.startswith('rfc2217://'):
            # an RFC 2217 serial bridge (pyserial); the bridge sets 115200 8N1
            import serial
            # The timeout is fixed at open: pyserial's RFC 2217 port renegotiates
            # the line parameters with the bridge on every timeout change, and
            # the ESP32 bridge did not answer one in time (a send aborted at
            # 457 KiB, 2026-11-10). read() loops on this short timeout instead.
            self.ser = serial.serial_for_url(spec, baudrate=115200, timeout=0.05)
            self.s = None
            self.fd = None
            self.write = self.ser.write
        elif spec.startswith('tcp:'):
            _, host, port = spec.split(':')
            self.s = socket.create_connection((host, int(port)), timeout=10)
            self.s.setblocking(False)
            self.fd = self.s.fileno()
            self.write = self.s.sendall
        else:
            self.s = None
            self.fd = os.open(spec, os.O_RDWR | os.O_NOCTTY)
            a = termios.tcgetattr(self.fd)
            a[0] = 0                                   # iflag: raw
            a[1] = 0                                   # oflag
            a[2] = termios.CS8 | termios.CREAD | termios.CLOCAL
            a[3] = 0                                   # lflag
            a[4] = a[5] = termios.B115200
            a[6][termios.VMIN] = 0
            a[6][termios.VTIME] = 0
            termios.tcsetattr(self.fd, termios.TCSANOW, a)
            termios.tcflush(self.fd, termios.TCIOFLUSH)
            self.write = lambda b: os.write(self.fd, b)

    def read(self, timeout):
        if self.ser is not None:
            end = time.monotonic() + timeout
            b = b''
            while True:
                b = self.ser.read(1)
                if b or time.monotonic() >= end:
                    break
            if b:
                n = self.ser.in_waiting
                if n:
                    b += self.ser.read(n)
            if b and self.log:
                self.log.write(b)
                self.log.flush()
            return b
        r, _, _ = select.select([self.fd], [], [], timeout)
        if not r:
            return b''
        b = self.s.recv(4096) if self.s else os.read(self.fd, 4096)
        if self.log:
            self.log.write(b)
            self.log.flush()
        return b


class Link:
    def __init__(self, port):
        self.p = port
        self.buf = bytearray()

    def getc(self, timeout):
        end = time.monotonic() + timeout
        while not self.buf:
            left = end - time.monotonic()
            if left <= 0:
                return None
            self.buf += self.p.read(left)
        return self.buf.pop(0)

    def reply(self, timeout):
        """The next ACK, NAK or CAN (anything else is skipped), or None."""
        end = time.monotonic() + timeout
        while True:
            c = self.getc(max(0.0, end - time.monotonic()))
            if c is None or c in (ACK, NAK, CAN):
                return c

    def wait_request(self, timeout, show=True):
        """Until a 'C' (or NAK) followed by 0.3 s of silence; text before it is shown."""
        end = time.monotonic() + timeout
        text = bytearray()
        while time.monotonic() < end:
            c = self.getc(end - time.monotonic())
            if c is None:
                break
            if c in (ord('C'), NAK):
                quiet = self.p.read(0.3)
                if not quiet and not self.buf:
                    if show and text:
                        sys.stdout.write(text.decode('latin-1'))
                        sys.stdout.flush()
                    return c
                self.buf += quiet  # not the request: a 'C' in the text
            text.append(c)
            if show and c == 0x0A:
                sys.stdout.write(text.decode('latin-1'))
                sys.stdout.flush()
                text.clear()
        if show and text:
            sys.stdout.write(text.decode('latin-1'))
        return None

    def send_file(self, data, first):
        """Over the serial bridge the link stalls for one or two minutes at a
        time (2026-11-11: two transfers lost that way). A block is retried for
        up to 4 minutes, and when the board has given up meanwhile (CAN, then
        it asks again with C/NAK) the file is started over, up to 3 times."""
        for attempt in range(1, 4):
            req = self.wait_request((60 if first else 30) if attempt == 1 else 180)
            if req is None:
                raise SystemExit('uart-send: the board never asked for the file (no C)')
            if self._send_blocks(data, crc=(req == ord('C'))):
                return
            print(f'\n[uart-send] the board cancelled; starting the file over ({attempt} of 3)')
        raise SystemExit('uart-send: the transfer was cancelled 3 times')

    def _send_blocks(self, data, crc):
        n = 1
        for off in range(0, len(data), 1024):
            blk = data[off:off + 1024].ljust(1024, b'\x1a')
            pkt = bytes([STX, n & 0xFF, 0xFF - (n & 0xFF)]) + blk
            pkt += struct.pack('>H', crc16(blk)) if crc else bytes([sum(blk) & 0xFF])
            for _ in range(48):  # 48 x 5 s: a 4-minute stall survives
                self.p.write(pkt)
                c = self.reply(5)
                if c == ACK:
                    break
                if c == CAN:
                    self.buf.clear()
                    return False
            else:
                raise SystemExit(f'uart-send: block {n} not acknowledged for 4 minutes')
            n += 1
            if n % 64 == 0:
                sys.stdout.write(f'\r  {off + 1024} of {len(data)} bytes')
                sys.stdout.flush()
        for _ in range(40):
            self.p.write(bytes([EOT]))
            if self.reply(3) == ACK:
                break
        else:
            raise SystemExit('uart-send: EOT not acknowledged')
        sys.stdout.write(f'\r  {len(data)} bytes sent\n')
        return True

    def recv_status(self, timeout=120):
        """The SBL's 4-byte answer, an XMODEM transfer from the board."""
        end = time.monotonic() + timeout
        got = bytearray()
        n = 1
        text = bytearray()  # what the board prints while we wait (its log lines)
        next_c = 0.0
        while time.monotonic() < end:
            # ask with 'C' at most once in 3 s: one per received byte (as before
            # 2026-11-11) flooded the board's transmit handshake as soon as the
            # SBL printed a log line before its status, and the status was lost
            if n == 1 and time.monotonic() >= next_c:
                self.p.write(b'C')
                next_c = time.monotonic() + 3.0
            c = self.getc(0.5)
            if c is None:
                continue
            if c >= 0x20 or c in (0x0A, 0x0D):
                text.append(c)
                if c == 0x0A:
                    sys.stdout.write('  board: ' + text.decode('latin-1'))
                    sys.stdout.flush()
                    text.clear()
            if c == SOH:
                body = bytearray()
                for _ in range(128 + 4):
                    x = self.getc(1)
                    if x is None:
                        break
                    body.append(x)
                if len(body) == 132 and body[0] == (0xFF - body[1]) and \
                        struct.unpack('>H', body[130:132])[0] == crc16(body[2:130]):
                    if body[0] == (n & 0xFF):
                        got += body[2:130]
                        n += 1
                    self.p.write(bytes([ACK]))
                else:
                    self.p.write(bytes([NAK]))
            elif c == EOT:
                self.p.write(bytes([ACK]))
                if got:
                    w, = struct.unpack('<I', bytes(got[:4]))
                    return STATUS.get(w, f'0x{w:08x}')
        if text:
            sys.stdout.write('  board: ' + text.decode('latin-1') + '\n')
        raise SystemExit('uart-send: no status from the board')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    ap.add_argument('port')
    ap.add_argument('files', nargs='+')
    ap.add_argument('--log', help='raw copy of every byte received')
    ap.add_argument('--console', type=float, default=120, help='seconds to show the console after EOFT')
    a = ap.parse_args()
    log = open(a.log, 'ab') if a.log else None
    link = Link(Port(a.port, log))
    ok = True
    t0 = time.monotonic()
    for i, f in enumerate(a.files):
        data = open(f, 'rb').read()
        print(f'[uart-send] {os.path.basename(f)}: {len(data)} bytes')
        link.send_file(data, first=(i == 0))
        st = link.recv_status()
        print(f'[uart-send] {os.path.basename(f)}: board answered {st} ({time.monotonic() - t0:.0f} s)')
        ok &= st == 'SUCC'
        if st != 'SUCC':
            break
    if ok:
        print('[uart-send] EOFT')
        link.send_file(b'EOFT', first=False)
        print(f'[uart-send] console for {a.console:.0f} s')
        end = time.monotonic() + a.console
        while time.monotonic() < end:
            b = link.p.read(0.5)
            if b:
                sys.stdout.write(b.decode('latin-1'))
                sys.stdout.flush()
    sys.exit(0 if ok else 1)


main()

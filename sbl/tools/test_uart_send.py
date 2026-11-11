#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Desk test of uart-send.py against the UART SBL's side of the protocol,
ported from TI's drivers/bootloader/xmodem.c (xmodemReceive, xmodemTransmit)
and sbl_uart_linux main.c: a report with 'C' characters in it, then per file
receive / "load" (a delay) / send the 4-byte status, then EOFT. Runs over a
pty; no hardware.

  test_uart_send.py             (exit 0 = every file arrived byte for byte, SUCC each)
  test_uart_send.py --rfc2217   the same through an RFC 2217 server (pyserial's
                                PortManager) on 127.0.0.1, as the board's serial
                                bridge presents the console; needs pyserial
"""
import os
import select
import subprocess
import sys
import tempfile
import threading
import time
import tty

SOH, STX, EOT, ACK, NAK, CAN, CTRLZ = 0x01, 0x02, 0x04, 0x06, 0x15, 0x18, 0x1A
HERE = os.path.dirname(os.path.abspath(__file__))


def crc16(data):
    c = 0
    for b in data:
        c ^= b << 8
        for _ in range(8):
            c = ((c << 1) ^ 0x1021) & 0xFFFF if c & 0x8000 else (c << 1) & 0xFFFF
    return c


class Board:
    def __init__(self, fd):
        self.fd = fd

    def out(self, b):
        os.write(self.fd, bytes([b]) if isinstance(b, int) else b)

    def inbyte(self, ms):
        r, _, _ = select.select([self.fd], [], [], ms / 1000)
        return os.read(self.fd, 1)[0] if r else -1

    def flushinput(self):
        while self.inbyte(1) >= 0:   # TI: read until 1 s... shortened, same effect here
            pass

    def receive(self):  # xmodem.c xmodemReceive, line for line
        trychar, packetno, out, crc = ord('C'), 1, bytearray(), 0
        retrans = 25
        while True:
            c = -1
            for _ in range(16):
                if trychar:
                    self.out(trychar)
                c = self.inbyte(2000)
                if c in (SOH, STX):
                    break
                if c == EOT:
                    self.flushinput()
                    self.out(ACK)
                    return bytes(out)
            else:
                if trychar == ord('C'):
                    trychar = NAK
                    continue
                return None
            bufsz = 128 if c == SOH else 1024
            if trychar == ord('C'):
                crc = 1
            trychar = 0
            x = [c]
            ok = True
            for _ in range(bufsz + (1 if crc else 0) + 3):
                c = self.inbyte(1000)
                if c < 0:
                    ok = False
                    break
                x.append(c)
            data = bytes(x[3:3 + bufsz])
            if ok and x[1] == (~x[2] & 0xFF) and x[1] in (packetno & 0xFF, (packetno - 1) & 0xFF) and \
                    (x[3 + bufsz] << 8 | x[4 + bufsz]) == crc16(data):
                if x[1] == packetno & 0xFF:
                    out += data
                    packetno += 1
                    retrans = 26
                retrans -= 1
                self.out(ACK)
                continue
            self.flushinput()
            self.out(NAK)

    def transmit(self, src):  # xmodem.c xmodemTransmit (128-byte blocks)
        crc = -1
        for _ in range(16):
            c = self.inbyte(2000)
            if c == ord('C'):
                crc = 1
                break
            if c == NAK:
                crc = 0
                break
        else:
            return -2
        packetno, ln = 1, 0
        while True:
            c = len(src) - ln
            if c > 128:
                c = 128
            if c >= 0:
                blk = bytearray(128)
                if c == 0:
                    blk[0] = CTRLZ
                else:
                    blk[:c] = src[ln:ln + c]
                    if c < 128:
                        blk[c] = CTRLZ
                pkt = bytes([SOH, packetno & 0xFF, ~packetno & 0xFF]) + bytes(blk) + \
                    bytes([crc16(blk) >> 8, crc16(blk) & 0xFF])
                for _ in range(25):
                    self.out(pkt)
                    r = self.inbyte(1000)
                    if r == ACK:
                        packetno += 1
                        ln += 128
                        break
                else:
                    return -4
            else:
                for _ in range(10):
                    self.out(EOT)
                    if self.inbyte(2000) == ACK:
                        break
                self.flushinput()
                return ln


def rfc2217_server(tty_path):
    """A one-client RFC 2217 server on the pty's slave (pyserial's PortManager does
    the telnet COM-PORT negotiation, as a serial bridge does). Returns the port."""
    import socket
    import serial
    import serial.rfc2217
    class PtySerial(serial.Serial):
        # a pty has no modem lines (TIOCMGET is ENOTTY); PortManager reports them
        cts = dsr = ri = cd = property(lambda self: False)
        # nor can RTS, DTR or a break be driven on it (TIOCMBIS is ENOTTY)
        rts = dtr = break_condition = property(lambda self: False, lambda self, v: None)

    ser = PtySerial(tty_path, 115200, timeout=0.05)
    ls = socket.socket()
    ls.bind(('127.0.0.1', 0))
    ls.listen(1)

    def serve():
        conn, _ = ls.accept()
        conn.settimeout(0.05)

        class Side:
            def write(self, data):  # PortManager's telnet replies
                conn.sendall(data)
        pm = serial.rfc2217.PortManager(ser, Side())

        def to_board():
            while True:
                try:
                    d = conn.recv(4096)
                except socket.timeout:
                    continue
                if not d:
                    return
                ser.write(b''.join(pm.filter(d)))
        threading.Thread(target=to_board, daemon=True).start()
        while True:
            d = ser.read(ser.in_waiting or 1)
            if d:
                try:
                    conn.sendall(b''.join(pm.escape(d)))
                except OSError:
                    return
    threading.Thread(target=serve, daemon=True).start()
    return ls.getsockname()[1]


def main():
    files = [os.urandom(n) for n in (1359362, 240074, 3000)]
    m, s = os.openpty()
    tty.setraw(s)  # no echo of the board's own output back to it
    got, status = [], []

    def board():
        b = Board(m)
        time.sleep(1.0)  # the sender opens (and flushes) the port first
        b.out(b'\r\n[YKUART] yakogl Verdin AM62P UART SBL (test)\r\nSYSFW ABI: 4.0 (Clever Cat)\r\n'
              b'[VERDIN] CLKOUT0 ... CTRL_SLEEP_MOCI# high\r\n')
        for _ in files:
            d = b.receive()
            got.append(d)
            time.sleep(1.5)  # "load and authenticate"
            # the instrumented SBL prints progress lines before its status
            b.out(b'[YKLD] parsed: status 0, cores 0x1\r\n[YKLD] a53: request 0; set clock 1250000000 Hz\r\n')
            status.append(b.transmit((0x53554343).to_bytes(4, 'little')))
        eoft = b.receive()
        got.append(eoft)
        b.out(b'\r\nNOTICE:  BL31: v2.13.0 (test console)\r\n')

    t = threading.Thread(target=board, daemon=True)
    t.start()
    port_spec, argv0 = os.ttyname(s), [sys.executable, '-I']
    if '--rfc2217' in sys.argv:
        port_spec = f'rfc2217://127.0.0.1:{rfc2217_server(os.ttyname(s))}'
        argv0 = [sys.executable]  # the sender imports pyserial from PYTHONPATH
    with tempfile.TemporaryDirectory() as d:
        paths = []
        for i, f in enumerate(files):
            p = os.path.join(d, f'f{i}')
            open(p, 'wb').write(f)
            paths.append(p)
        r = subprocess.run([*argv0, os.path.join(HERE, 'uart-send.py'), port_spec, *paths,
                            '--console', '3'], capture_output=True, text=True, timeout=1200)
    t.join(5)
    print(r.stdout[-1500:])
    ok = r.returncode == 0 and len(got) == 4
    for i, f in enumerate(files):
        # the receiver keeps the padded last block, as the SBL does (len is a multiple of 1024)
        good = i < len(got) and got[i] is not None and got[i][:len(f)] == f and set(got[i][len(f):]) <= {0x1A}
        print(f'file {i}: {len(f)} bytes {"arrived intact" if good else "DIFFERS"}')
        ok &= good
    eoft = len(got) == 4 and got[3] is not None and got[3][:4] == b'EOFT'
    ok &= eoft
    print('EOFT', 'ok' if eoft else 'MISSING')
    print('PASS' if ok else 'FAIL', r.stderr[-500:])
    sys.exit(0 if ok else 1)


main()

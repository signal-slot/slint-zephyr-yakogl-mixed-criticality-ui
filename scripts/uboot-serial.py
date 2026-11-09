#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Minimal U-Boot serial driver (stdlib only, no pyserial).

Usage:
  uboot-serial.py /dev/ttyUSB0 wait-prompt            # interrupt autoboot, print banner
  uboot-serial.py /dev/ttyUSB0 cmd "ext4load mmc 0:1 0x82000000 /mcui/zephyr_a53.bin" ...
  uboot-serial.py /dev/ttyUSB0 log 30                 # dump whatever arrives for N seconds
Each 'cmd' waits for the "=> " prompt (or the given --prompt) and prints the output.
"""
import os, sys, termios, time, select, argparse

def open_tty(path, baud=115200):
    fd = os.open(path, os.O_RDWR | os.O_NOCTTY | os.O_NONBLOCK)
    attr = termios.tcgetattr(fd)
    attr[0] = 0                      # iflag
    attr[1] = 0                      # oflag
    attr[2] = termios.CS8 | termios.CREAD | termios.CLOCAL   # cflag
    attr[3] = 0                      # lflag (raw)
    attr[4] = attr[5] = getattr(termios, "B%d" % baud)
    attr[6][termios.VMIN] = 0
    attr[6][termios.VTIME] = 0
    termios.tcsetattr(fd, termios.TCSANOW, attr)
    termios.tcflush(fd, termios.TCIOFLUSH)
    return fd

def read_until(fd, needle, timeout, echo=True):
    buf = b""
    end = time.time() + timeout
    while time.time() < end:
        r, _, _ = select.select([fd], [], [], 0.05)
        if r:
            try:
                chunk = os.read(fd, 4096)
            except BlockingIOError:
                chunk = b""
            if chunk:
                buf += chunk
                if echo:
                    sys.stdout.write(chunk.decode("utf-8", "replace")); sys.stdout.flush()
                if needle and needle.encode() in buf:
                    return buf, True
    return buf, False

def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("tty"); ap.add_argument("action", choices=["wait-prompt", "cmd", "log"])
    ap.add_argument("args", nargs="*"); ap.add_argument("--prompt", default="=> ")
    ap.add_argument("--timeout", type=float, default=60); ap.add_argument("--baud", type=int, default=115200)
    a = ap.parse_args()
    fd = open_tty(a.tty, a.baud)
    if a.action == "log":
        read_until(fd, None, float(a.args[0]) if a.args else 30)
        return
    if a.action == "wait-prompt":
        # Passive until U-Boot announces autoboot, then interrupt it: typing
        # blindly earlier only feeds the Linux login prompt during shutdown.
        _, ok = read_until(fd, "Hit any key to stop autoboot", a.timeout)
        if not ok:
            sys.exit("no U-Boot autoboot banner")
        for _ in range(5):
            os.write(fd, b"\r")
            time.sleep(0.05)
        _, ok = read_until(fd, a.prompt, 10)
        if not ok:
            sys.exit("no U-Boot prompt")
        return
    for c in a.args:
        os.write(fd, c.encode() + b"\n")
        _, ok = read_until(fd, a.prompt, a.timeout)
        if not ok:
            sys.exit("timeout waiting for prompt after: " + c)

if __name__ == "__main__":
    main()

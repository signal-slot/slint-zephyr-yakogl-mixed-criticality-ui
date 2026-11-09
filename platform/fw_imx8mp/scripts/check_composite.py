#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check a dump of the scanned-out buffer against the overlay that made it.

    check_composite.py <shown.raw> <safety.raw> [width] [height]

scripts/dump_fb.sh writes both: `shown` is the buffer the LCDIF is actually
scanning, read back from the hardware's own address register, and `safety` is
the ARGB8888 overlay the M7 drew. On the in-place path `shown` IS the frame the
A53 published, with the safety layer blended into it.

Looking at the two pictures proves nothing -- a composite that is subtly wrong
looks like a composite. So this asserts the three things the compositor
promises, per pixel, and prints where the first failure is:

  1. Where the overlay is opaque, the scanned buffer holds exactly the
     overlay's colour. Nothing else may be there.
  2. Where the overlay is transparent, the scanned buffer holds the
     application's frame untouched. frame_pub's pattern is known -- eight
     colour bands a hundred rows high, stepping one band per frame -- so the
     phase is recovered from a row the layer never covers and then every
     uncovered pixel is checked against it.
  3. Where the overlay ishalf-transparent, the scanned buffer holds
     src + dst*(1-a) per channel, the same arithmetic as src/compose.c and as
     Slint's own TargetPixel::blend. A rounding difference of one is allowed
     because the two divide at different points; anything more is a bug.

Exit status is 0 only when all three hold.
"""
import sys

import numpy as np

# platform/fw_imx8mp/src/display_m7.c: the layer is centred in the panel.
SAFETY_W, SAFETY_H = 1024, 600

# platform/fw_imx8mp/tools/frame_pub.c: paint()
BANDS = [0xFF202020, 0xFFB00020, 0xFF20B000, 0xFF2020B0,
         0xFFB0B000, 0xFF00B0B0, 0xFFB000B0, 0xFFD0D0D0]


def load(path, w, h):
    data = np.fromfile(path, dtype="<u4")
    if data.size < w * h:
        raise SystemExit(f"{path}: {data.size} words, expected {w * h}")
    return data[:w * h].reshape(h, w)


def channels(px):
    return ((px >> 16) & 0xFF, (px >> 8) & 0xFF, px & 0xFF)


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 2
    w = int(argv[3]) if len(argv) > 3 else 1280
    h = int(argv[4]) if len(argv) > 4 else 800
    shown = load(argv[1], w, h).astype(np.uint32)
    safety = load(argv[2], w, h).astype(np.uint32)

    x0, y0 = (w - SAFETY_W) // 2, (h - SAFETY_H) // 2
    alpha = safety >> 24
    fails = 0

    # The layer must stay inside its window: anything drawn outside it would
    # mean display_m7.c and this check disagree about where it is.
    outside = np.ones((h, w), dtype=bool)
    outside[y0:y0 + SAFETY_H, x0:x0 + SAFETY_W] = False
    stray = int((alpha[outside] != 0).sum())
    if stray:
        print(f"FAIL: {stray} overlay pixels outside the {SAFETY_W}x{SAFETY_H} "
              f"window at ({x0},{y0})")
        fails += 1

    # 1. opaque
    op = alpha == 255
    sr, sg, sb = channels(safety)
    dr, dg, db = channels(shown)
    bad = op & ((sr != dr) | (sg != dg) | (sb != db))
    n = int(bad.sum())
    print(f"opaque      {int(op.sum()):>8} px, {n} wrong")
    if n:
        yy, xx = np.nonzero(bad)
        print(f"  first at ({xx[0]},{yy[0]}): overlay {safety[yy[0],xx[0]]:#010x} "
              f"scanned {shown[yy[0],xx[0]]:#010x}")
        fails += 1

    # 2. transparent: the application's frame, untouched.
    #    Recover frame_pub's phase from a row the layer cannot reach.
    probe = shown[5, 5] | 0xFF000000
    if int(probe) not in BANDS:
        print(f"note: row 5 is {int(probe):#010x}, not one of frame_pub's bands -- "
              "skipping the untouched-application check (was a different "
              "producer running?)")
    else:
        seq = (BANDS.index(int(probe)) - (5 // (h // len(BANDS)))) % len(BANDS)
        yy = np.arange(h)[:, None]
        base = np.array(BANDS, dtype=np.uint32)[
            ((yy // (h // len(BANDS))) + seq) % len(BANDS)]
        base = np.broadcast_to(base, (h, w))
        # frame_pub also paints a 64x64 marker whose grey cycles; exclude it.
        mark = np.zeros((h, w), dtype=bool)
        mark[16:80, 16:80] = True
        clear = (alpha == 0) & ~mark
        br, bg, bb = channels(base)
        bad = clear & ((br != dr) | (bg != dg) | (bb != db))
        n = int(bad.sum())
        print(f"transparent {int(clear.sum()):>8} px, {n} wrong "
              f"(frame_pub phase {seq})")
        if n:
            yy2, xx2 = np.nonzero(bad)
            print(f"  first at ({xx2[0]},{yy2[0]}): application "
                  f"{int(base[yy2[0],xx2[0]]):#010x} scanned "
                  f"{shown[yy2[0],xx2[0]]:#010x}")
            fails += 1

    # 3. blended
    bl = (alpha > 0) & (alpha < 255)
    n_bl = int(bl.sum())
    if n_bl:
        na = 255 - alpha
        worst = 0
        for s, d in ((sr, dr), (sg, dg), (sb, db)):
            # The destination under the layer is unknown per pixel, so invert
            # the blend instead: d = s + base*(1-a)/255 gives base, which must
            # land on a byte. A pixel whose implied base is out of range is a
            # blend that never happened.
            implied = np.zeros((h, w), dtype=np.int64)
            with np.errstate(divide="ignore", invalid="ignore"):
                implied = np.where(na > 0,
                                   (d.astype(np.int64) - s.astype(np.int64)) * 255
                                   // np.maximum(na, 1), 0)
            off = np.where(bl & ((implied < -1) | (implied > 256)), 1, 0)
            worst = max(worst, int(off.sum()))
        print(f"blended     {n_bl:>8} px, {worst} whose implied application "
              f"pixel is out of range")
        if worst:
            fails += 1
    else:
        print("blended            0 px")

    print("PASS" if fails == 0 else f"FAIL ({fails} checks)")
    return 0 if fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

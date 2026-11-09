#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Turn a raw M7 framebuffer dump into a PNG.

    fb_to_png.py <raw> <out.png> [width] [height] [--keep-alpha]

scripts/dump_fb.sh produces the raw file: little-endian 32-bit words, one per
pixel, straight out of DDR. ARGB8888 and XRGB8888 are the same word layout
(0xAARRGGBB); the safety overlay's alpha is premultiplied, so it is composited
onto a checkerboard here rather than shown straight, which would hide every
half-transparent pixel against whatever the viewer's background happens to be.
Pass --keep-alpha to write the straight RGBA instead.
"""
import sys

import numpy as np
from PIL import Image


def main(argv):
    if len(argv) < 3:
        print(__doc__, file=sys.stderr)
        return 1
    raw, out = argv[1], argv[2]
    args = [a for a in argv[3:] if not a.startswith("--")]
    width = int(args[0]) if args else 1280
    height = int(args[1]) if len(args) > 1 else 800
    keep_alpha = "--keep-alpha" in argv

    data = np.fromfile(raw, dtype="<u4")
    want = width * height
    if data.size < want:
        print(f"{raw}: {data.size} words, expected {want}", file=sys.stderr)
        return 1
    px = data[:want].reshape(height, width)

    a = (px >> 24).astype(np.uint8)
    r = ((px >> 16) & 0xFF).astype(np.uint8)
    g = ((px >> 8) & 0xFF).astype(np.uint8)
    b = (px & 0xFF).astype(np.uint8)

    if keep_alpha:
        Image.fromarray(np.dstack([r, g, b, a]), "RGBA").save(out)
    else:
        # Premultiplied over a checkerboard: what is transparent stays visible
        # as the checks, what the safety layer drew covers them.
        yy, xx = np.mgrid[0:height, 0:width]
        check = np.where(((xx // 16) + (yy // 16)) % 2 == 0, 64, 96).astype(np.uint16)
        na = (255 - a).astype(np.uint16)
        comp = [
            np.clip(c.astype(np.uint16) + check * na // 255, 0, 255).astype(np.uint8)
            for c in (r, g, b)
        ]
        Image.fromarray(np.dstack(comp), "RGB").save(out)

    opaque = int((a == 255).sum())
    clear = int((a == 0).sum())
    print(f"{out}: {width}x{height}, {opaque} opaque, {clear} transparent, "
          f"{want - opaque - clear} blended pixels")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

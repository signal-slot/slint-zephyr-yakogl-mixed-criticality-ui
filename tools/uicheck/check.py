#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Do the rich UI and the safety layer line up on this panel?

Two Slint designs on two cores draw one picture. The rich UI (A53, GPU) draws
everything except the safety-critical readouts; the safe core (R5F / M7) draws
those into an overlay that is composited on top. If the two disagree about
where a readout goes, the panel shows the speed twice, or not at all, and
nothing in either build fails.

So this checks the agreement directly, from four host renders:

  rich.png             the rich UI as the product builds it  (standalone = 0)
  rich_standalone.png  the same, but also drawing the readouts (standalone = 1)
  safety.png           the safety layer, RGBA, transparent where it draws nothing
  safety_rects.json    the rectangles the safe core's renderer reported

and asks five questions.

1. WHERE DOES THE RICH DESIGN EXPECT THE READOUTS?
   Exactly where rich_standalone differs from rich. Call that D. It is the
   rich design's own opinion, taken from its own pixels, with nothing typed in
   here that could be wrong about it.

2. DOES THE SAFE CORE PUT THEM THERE?  (the alignment test)
   D must be inside S, the pixels where safety.png is not transparent, grown by
   a few pixels for antialiasing and the glyph weight (COVER_SLACK). A design
   that still thought the panel was 1024x600 would fail this by hundreds of
   pixels, not by a few.

3. DOES THE RICH UI KEEP OUT OF THE SAFE CORE'S PIXELS?  (the ownership test)
   The safe core writes its readouts last, into the frame the A53 published, so
   anything the rich UI drew underneath them is either hidden or flickering.
   No pixel of S may be a pixel the rich UI drew. "Drew" means "differs from
   the window's background gradient", so the dark inset the rich UI paints
   inside the fuel bar is correctly not a drawing -- it is the background.

4. DOES THE SAFE CORE KEEP OUT OF THE RICH UI'S?  (the other half)
   With `alive` set, the safety layer is supposed to contribute its readouts
   and nothing else, so S must stay inside D. Allow four pixels here rather
   than two: at the 140 px speed face the two rasterisers disagree about a
   glyph edge by up to three, which is measured, not assumed.

5. IS THE LAYER THE WHOLE PANEL, AT THE ORIGIN?
   Every reported rectangle must lie inside the panel, and the readouts the
   named coordinates in the layout point at must have opaque pixels on them.
   This is what the 1280x800 work was for: the layer used to be a 1024x600
   window centred in the framebuffer, so its rectangles were all offset by
   (128, 100) from where a full-panel rich UI wanted them.

The same five questions are asked of either design the two layers share:
--scene cluster (the meter cluster) or --scene medical (the medical monitor:
the rich UI draws the patient bar, the waveforms and the alarm limits on
black, the safe core the vital values, their tiles and the alarm pills).

Exits non-zero, and says which of the three failed, with numbers.
"""
import argparse
import json
import os
import pathlib
import re
import sys

from PIL import Image

# How far a pixel of D may sit from the nearest pixel of S and still count as
# covered. Two renderers (FemtoVG on a GPU, the software renderer on an MCU)
# antialias the same glyph edge differently, so the outermost pixel of a
# character can land one either way. And the safety layer's glyphs are
# pre-rendered at build time, where Slint embeds a family of static font files
# once, in its regular face (internal/compiler/passes/embed_glyphs.rs, "Static
# font: embed once"; Noto Sans here), while the host render of the rich design
# draws the semibold face: at the medical monitor's 56 px vitals (72 px on
# 1280x800) a stroke one to two pixels wider on each side. Measured, the
# uncovered pixels reach zero at four. Still far too small to hide a layout
# that moved, which uncovers whole glyphs.
COVER_SLACK = 4
# After the slack, how many stray pixels of D may still be uncovered. A layout
# that moved takes whole glyphs with it -- hundreds of pixels at least -- so a
# handful is the two rasterisers disagreeing about where a right-aligned string
# starts, not the geometry. The actual count is printed either way, so a
# regression from 3 to 300 is visible even though both "pass" the bound.
STRAY_FRACTION = 0.001
# The same idea in the other direction (check 4). Four because
# the speed face is 140 px on this panel, where a sub-pixel metric difference
# between the two rasterisers becomes three whole pixels of glyph edge. Measured
# by dilating until the count reaches zero, which it does at four.
GLYPH_SLACK = 4
# The window background: @linear-gradient(180deg, bg-top, bg-bottom) down the
# window, which is what Slint paints behind everything in both designs.
BG_TOP = (0x0B, 0x10, 0x18)
BG_BOTTOM = (0x04, 0x06, 0x0A)
# A channel difference this small between the two rich renders is the GPU
# renderer's own noise, not an element being drawn.
DIFF_TOL = 8
# Below this alpha the safety layer is showing the rich UI through, not drawing.
ALPHA_ON = 24


def load_layout(path):
    """The panel's generated Slint layout, as a name -> number dict."""
    text = pathlib.Path(path, "cluster-layout.slint").read_text()
    out = {}
    for name, value in re.findall(
            r"out property <(?:length|int|float)> ([a-z0-9-]+): (-?[0-9.]+)", text):
        out[name] = float(value)
    return out


def alpha_mask(img):
    return [a > ALPHA_ON for a in img.convert("RGBA").tobytes()[3::4]]


# The medical monitor is drawn on black, standalone or not (medmon.slint).
MEDICAL_BG = (0, 0, 0)


def background_diff_mask(img, w, h, flat=False, colour=None):
    """Pixels where this render is not simply the window background -- the
    gradient, or with `flat` the flat bottom colour the product's rich UI
    clears to (cluster.slint, `standalone` false), or `colour` when given
    (the medical monitor's black) -- that is, where something was drawn."""
    px = img.convert("RGB").tobytes()
    out = [False] * (w * h)
    for y in range(h):
        g = colour if colour is not None else BG_BOTTOM if flat else [
            round(BG_TOP[c] + (BG_BOTTOM[c] - BG_TOP[c]) * y / (h - 1)) for c in range(3)]
        for x in range(w):
            p = (y * w + x) * 3
            out[y * w + x] = max(abs(px[p] - g[0]), abs(px[p + 1] - g[1]),
                                 abs(px[p + 2] - g[2])) > DIFF_TOL
    return out


def diff_mask(a, b):
    """Pixels where the two rich renders differ by more than the renderer's noise."""
    pa, pb = a.convert("RGB").tobytes(), b.convert("RGB").tobytes()
    return [max(abs(pa[i] - pb[i]), abs(pa[i + 1] - pb[i + 1]), abs(pa[i + 2] - pb[i + 2])) > DIFF_TOL
            for i in range(0, len(pa), 3)]


def dilate(mask, w, h, r):
    """Grow a mask by r pixels, separably (a box, not a disc: it only has to be
    an over-approximation of "within r")."""
    if r <= 0:
        return mask
    rows = [mask[y * w:(y + 1) * w] for y in range(h)]
    for y in range(h):
        row, out = rows[y], [False] * w
        run = 0
        for x in range(w):            # left-to-right reach
            run = r + 1 if row[x] else run - 1
            out[x] = run > 0
        run = 0
        for x in range(w - 1, -1, -1):  # and right-to-left
            run = r + 1 if row[x] else run - 1
            out[x] = out[x] or run > 0
        rows[y] = out
    grown = [False] * (w * h)
    for y in range(h):
        lo, hi = max(0, y - r), min(h - 1, y + r)
        for x in range(w):
            grown[y * w + x] = any(rows[yy][x] for yy in range(lo, hi + 1))
    return grown


def bbox(mask, w, h):
    xs = [x for i, m in enumerate(mask) if m for x in (i % w,)]
    ys = [y for i, m in enumerate(mask) if m for y in (i // w,)]
    return (min(xs), min(ys), max(xs), max(ys)) if xs else None


def composite(rich, safety, out_path):
    """Exactly what the panel shows: the safety layer's pixels are
    premultiplied (Slint's software renderer; the DSS plane is flagged
    premultiplied, the M7 blends them so), so out = src + dst * (1 - a).
    PIL's alpha_composite takes straight alpha and multiplied them a second
    time: every half-transparent element of the layer came out too dark."""
    d = rich.convert("RGB").tobytes()
    sp = safety.convert("RGBA").tobytes()
    out = bytearray(len(d))
    for i in range(len(d) // 3):
        a = sp[4 * i + 3]
        for c in range(3):
            out[3 * i + c] = min(255, sp[4 * i + c] + (d[3 * i + c] * (255 - a) + 127) // 255)
    Image.frombytes("RGB", rich.size, bytes(out)).save(out_path)


# The application draws the fuel gauge (the route-3 cluster, and what the M7
# sets): the safety layer then has no litres or segments of its own.
APP_DRAWS_FUEL = os.environ.get("UICHECK_APP_DRAWS_FUEL", "1") != "0"


def readout_boxes(L):
    """Each safety-owned element's box, named, derived from the layout itself.

    Boxes rather than points: the middle of an '8' at 140 px is a hole, so a
    point probe says "nothing here" about a glyph that is plainly there. These
    are the same numbers the two designs use -- the boxes add no opinion about
    the design, only a name to attach to a failure."""
    sp, sm, g, lb = L["speed"], L["small"], L["gear-size"], L["label"]
    out = [
        ("speed digits", L["speed-cx"] - sp, L["speed-top"], 2 * sp, sp),
        ("speed unit", L["speed-cx"] - 2 * sm, L["speed-unit-y"], 4 * sm, 1.6 * sm),
        ("gear", L["gear-cx"] - g, L["gear-y"], 2 * g, 1.4 * g),
        ("READY pill", L["ready-x"], L["ready-y"], L["ready-w"], L["ready-h"]),
    ]
    if not APP_DRAWS_FUEL:
        out.append(("litres", L["fuel-text-rx"] - 5 * lb, L["fuel-text-y"], 5 * lb, 1.4 * lb))
        for i in (0, int(L["fuel-segs"]) - 1):
            out.append(("fuel segment %d" % i,
                        L["fuel-bar-x"] + i * L["fuel-seg-dx"], L["fuel-bar-y"],
                        L["fuel-seg-w"], L["fuel-bar-h"]))
    # only the slots the safe core owns, and only the ones lit in this pose
    for i, name in ((0, "turn-left telltale"), (1, "low-beam telltale")):
        out.append((name, L["tt-x0"] + i * L["tt-slot-w"], L["tt-y"],
                    L["tt-slot-w"], L["tt-h"]))
    return out


def medical_boxes(L):
    """The medical monitor's safety-owned elements, named, from the layout:
    each tile's label and value (safety.slint, "medical monitor")."""
    u, lb, v = L["u"], L["label"], L["vitals"]
    out = []
    for i, name in enumerate(("HR", "SpO2", "RESP")):
        ty, th = L["md-tile%d-y" % i], L["md-tile%d-h" % i]
        out.append(("%s label" % name, L["md-col-x"] + 16 * u, ty + L["md-wave-label-dy"], 3 * lb, 1.4 * lb))
        # the value is centred down its tile
        out.append(("%s value" % name, L["md-value-rx"] - 2 * v, ty + (th - v) / 2, 2 * v, v))
    return out


# A box with fewer drawn pixels than this is not showing its element.
MIN_BOX_PX = 20


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--panel", required=True)
    ap.add_argument("--dir", required=True)
    ap.add_argument("--layout", required=True)
    ap.add_argument("--scene", choices=("cluster", "medical"), default="cluster")
    args = ap.parse_args()
    d = pathlib.Path(args.dir)
    medical = args.scene == "medical"
    bg = MEDICAL_BG if medical else None

    L = load_layout(args.layout)
    pw, ph = int(L["w"]), int(L["h"])
    want_w, want_h = (int(v) for v in args.panel.split("x"))
    failures = []

    rich = Image.open(d / "rich.png")
    rich_sa = Image.open(d / "rich_standalone.png")
    safety = Image.open(d / "safety.png")
    safety_alone = Image.open(d / "safety_alone.png")
    for name, img in (("rich", rich), ("rich_standalone", rich_sa), ("safety", safety)):
        if img.size != (want_w, want_h):
            failures.append("%s.png is %dx%d, not the %s panel" % (name, *img.size, args.panel))
    if (pw, ph) != (want_w, want_h):
        failures.append("the layout is for %dx%d, not %s" % (pw, ph, args.panel))
    if failures:
        print("\n".join("FAIL: " + f for f in failures))
        return 1

    w, h = want_w, want_h
    composite(rich, safety, d / "composite.png")
    composite(Image.new("RGBA", (w, h), (0, 0, 0, 255)), safety_alone, d / "safety_alone_flat.png")

    # ---- 1. what the rich design expects the safe core to draw
    # Where the standalone render draws something (not its gradient) and the
    # product render draws nothing (its flat colour). Not "where the two
    # differ": the product clears to a flat colour and the standalone demo to
    # a gradient, so every pixel differs a little, and every element both draw
    # (the time's rule, say) differs by its antialiased edge over the two
    # backgrounds.
    # And where the two renders differ at all: the antialiased rim of an
    # element both draw (a dial face) is blended over the gradient in one and
    # the flat colour in the other, and lands on either side of DIFF_TOL
    # against its own background without being an element of either.
    D = [a and not b and c for a, b, c in zip(background_diff_mask(rich_sa, w, h, colour=bg),
                                              background_diff_mask(rich, w, h, flat=True, colour=bg),
                                              diff_mask(rich_sa, rich))]
    if APP_DRAWS_FUEL and not medical:
        # The safety layer's frame counter in the footer is drawn only while
        # no application is alive (safety.slint: one number changing every
        # frame dirtied, merged with the speed, half the panel); the
        # standalone demo still draws it, as a stand-in for the M7.
        sm = L["small"]
        fx0, fy0 = int(L["footer-rx"] - 5 * sm), int(L["footer-y"])
        fx1, fy1 = int(L["footer-rx"] + 2), int(min(h, L["footer-y"] + 1.6 * sm))
        for yy in range(fy0, fy1):
            for xx in range(max(0, fx0), min(w, fx1)):
                D[yy * w + xx] = False
    n_d = sum(D)
    print("rich design leaves %d px (%.2f%% of the panel) to the safe core, bbox %s"
          % (n_d, 100.0 * n_d / (w * h), bbox(D, w, h)))
    if n_d == 0:
        failures.append("the two rich renders are identical: `standalone` drew nothing, "
                        "so there is nothing to check alignment against")

    # ---- 2. does the safe core draw them there
    S = alpha_mask(safety)
    n_s = sum(S)
    print("safety layer covers  %d px (%.2f%% of the panel), bbox %s"
          % (n_s, 100.0 * n_s / (w * h), bbox(S, w, h)))
    if n_d:
        S_grown = dilate(S, w, h, COVER_SLACK)
        missed = [i for i, m in enumerate(D) if m and not S_grown[i]]
        print("of the %d px the rich design leaves out, %d are not drawn by the safety layer"
              % (n_d, len(missed)))
        allowed = max(4, int(n_d * STRAY_FRACTION))
        if len(missed) > allowed:
            pts = ", ".join("(%d,%d)" % (i % w, i // w) for i in missed[:6])
            failures.append("%d px the rich UI leaves to the safe core are not covered by it "
                            "(at most %d would be antialiasing) -- the two layers are not "
                            "aligned. First: %s" % (len(missed), allowed, pts))

    # ---- 3. the rich UI keeps out of the safe core's pixels
    # "Drew" is "differs from the window background gradient at that row", which
    # is what makes the fuel bar's dark inset count as background rather than as
    # an element: it IS the background colour, deliberately.
    drawn_by_rich = background_diff_mask(rich, w, h, flat=True, colour=bg)
    both = [i for i in range(w * h) if S[i] and drawn_by_rich[i]]
    print("rich UI draws %d px; %d of them are under the safety layer"
          % (sum(drawn_by_rich), len(both)))
    if both:
        pts = ", ".join("(%d,%d)" % (i % w, i // w) for i in both[:6])
        xs = [i % w for i in both]
        ys = [i // w for i in both]
        failures.append("%d px are drawn by BOTH layers, in x %d..%d y %d..%d. The safe core "
                        "writes last, so the rich UI's pixels there are hidden or flickering. "
                        "First: %s" % (len(both), min(xs), max(xs), min(ys), max(ys), pts))

    # ---- 4. and the safe core keeps out of the rich UI's
    if n_d:
        D_grown = dilate(D, w, h, GLYPH_SLACK)
        stray = [i for i, m in enumerate(S) if m and not D_grown[i]]
        print("of the %d px the safety layer covers, %d are outside what the rich UI omits"
              % (n_s, len(stray)))
        if stray:
            pts = ", ".join("(%d,%d)" % (i % w, i // w) for i in stray[:6])
            failures.append("%d px the safety layer draws are outside the space the rich UI "
                            "leaves for it: with `alive` set it must contribute its readouts "
                            "and nothing else. First: %s" % (len(stray), pts))

    # ---- 5. is the layer the whole panel, at the origin
    reported = json.loads((d / "safety_rects.json").read_text())
    full_rects, inc_rects = reported["full"], reported["incremental"]
    print("safety renderer reported %d rectangles for the full layer, %d after one tick"
          % (len(full_rects), len(inc_rects)))
    for kind, rects in (("full", full_rects), ("incremental", inc_rects)):
        for x, y, rw, rh in rects:
            if x + rw > w or y + rh > h:
                failures.append("a %s dirty rectangle (%d,%d %dx%d) falls outside the %dx%d "
                                "panel" % (kind, x, y, rw, rh, w, h))
    # What the M7 would composite on a steady-state frame in which only the
    # speed changed. Two things make that worth asserting: the rectangle has to
    # land on the speed digits (it is the 1280x800 coordinates that are new),
    # and it has to be local -- a layer that gave up and repainted everything
    # would also "cover" the speed, and would cost the M7 the whole panel.
    inc = [False] * (w * h)
    inc_px = 0
    for x, y, rw, rh in inc_rects:
        for yy in range(y, min(y + rh, h)):
            base = yy * w
            lo, hi = base + x, base + min(x + rw, w)
            inc_px += sum(1 for v in inc[lo:hi] if not v)
            inc[lo:hi] = [True] * (hi - lo)
    print("one changed readout dirties %d px (%.2f%% of the panel)"
          % (inc_px, 100.0 * inc_px / (w * h)))

    boxes = dict((name, (int(bx), int(by), int(bx + bw), int(by + bh)))
                 for name, bx, by, bw, bh in (medical_boxes(L) if medical else readout_boxes(L)))
    for name, (x0, y0, x1, y1) in boxes.items():
        if x0 < 0 or y0 < 0 or x1 > w or y1 > h:
            failures.append("%s spans (%d,%d)-(%d,%d), off the %s panel"
                            % (name, x0, y0, x1, y1, args.panel))
            continue
        drawn = sum(S[yy * w + xx] for yy in range(y0, y1) for xx in range(x0, x1))
        if drawn < MIN_BOX_PX:
            failures.append("%s (%d,%d %dx%d) has %d safety-layer pixels on it, fewer than the %d "
                            "that would mean it is drawn" % (name, x0, y0, x1 - x0, y1 - y0,
                                                             drawn, MIN_BOX_PX))

    # The one readout that changed (safety.rs): the speed, or in the medical
    # monitor the heart rate; and a far element that must stay out of it.
    changed, far = ("HR value", "RESP value") if medical else ("speed digits", None)
    x0, y0, x1, y1 = boxes[changed]
    if not any(inc[yy * w + xx] for yy in range(y0, y1) for xx in range(x0, x1)):
        failures.append("the %s changed and no reported dirty rectangle touches it at "
                        "(%d,%d)-(%d,%d): the safe core would composite the old value"
                        % (changed, x0, y0, x1, y1))
    if far:
        fx0, fy0, fx1, fy1 = boxes[far]
        what = far
    else:
        fx0, fy0, fx1, fy1 = (int(L["fuel-bar-x"]), int(L["fuel-bar-y"]),
                              int(L["fuel-bar-x"] + L["fuel-seg-w"]),
                              int(L["fuel-bar-y"] + L["fuel-bar-h"]))
        what = "fuel bar"
    if all(inc[yy * w + xx] for yy in range(fy0, fy1) for xx in range(fx0, fx1)):
        failures.append("only the %s changed, yet the dirty region also covers the %s "
                        "at (%d,%d)-(%d,%d): the layer is repainting the whole panel and the "
                        "M7's per-rectangle composite buys nothing"
                        % (changed, what, fx0, fy0, fx1, fy1))
    if not failures:
        print("PASS: %s %s -- the rich UI and the safety layer are the same design on the same "
              "panel" % (args.panel, args.scene))
        return 0
    print("\n".join("FAIL: " + f for f in failures))
    return 1



if __name__ == "__main__":
    sys.exit(main())

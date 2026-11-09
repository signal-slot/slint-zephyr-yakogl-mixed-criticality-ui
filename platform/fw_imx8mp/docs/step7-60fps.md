# Step 7 — the M7 compositor at the panel's rate

The safety layer is drawn and composited by the Cortex-M7 and reaches the
panel without passing through the A53 or its GPU. Step 6 made that work at the
AM62P design's 10 fps. This step is about making it fit in a panel frame:
16.51 ms at the Verdin DSI panel's 60.57 Hz.

**Status: measured on the board, 2026-09-22.** The M7's own work is
**6 072 us against a 16 510 us panel frame**, and the panel ran at 57.76 fps
with a stand-in producer. The numbers and how to reproduce them are at the
bottom; the 2026-09-21 board measurement of step 6 is the *before*.

> **Measured at both geometries.** The table below is the 1024x600 layer; the
> safety layer is now the whole 1280x800 panel and the re-measurement is at
> the end, under "The same, at 1280x800". The prediction made here — that a
> composite costs the pixels the layer *draws*, not the window it sits in —
> held: the window grew 1.67x and the frame's work grew 1.22x.

## Where the 20 ms went

From the 2026-09-21 report, both from the firmware's counters on the board:

| | render | composite | pixels written |
| --- | --- | --- | --- |
| rich UI alive, blend into the scan-out buffer | 5 978 us | 14 913 us | 11 233 |
| no rich UI: the safety layer owns the screen | 20 905 us | 23 052 us | 614 400 |

The second row is the fallback and is honest work: with no application under
it the layer is opaque and 614 400 is every pixel of its 1024x600 window.

The first row is the one that had to change, and the interesting part is that
its two numbers do not go together. It wrote 11 233 pixels — 1.1% of the
screen — and spent 14.9 ms doing it. The blend was never the cost. The cost
was *looking*: the compositor scanned the layer's whole 1024x600 window every
frame searching for runs of transparent pixels, 614 400 cached reads, to find
the 11 000 it would actually write. On top of that every frame flushed the
whole 4 MiB scan-out buffer, and with a frame from the A53 it first copied
that buffer in, another 4 MiB.

So the frame was about 20 ms of which perhaps 1 ms was the work the design
asks for.

## What changed

### 1. The renderer says what it drew

Slint's software renderer returns the region it painted. `platform/fw/rust`
threw it away. It now keeps it, and `safety_ui_last_dirty()` hands the
rectangles to C (more than fit come back as one rectangle covering them all,
so the answer is always a superset, never less).

`safety_ui_set_reused_buffer()` is the other half. The M7 keeps one overlay
buffer and never clears it, but the crate told Slint it renders into swapped
buffers, so Slint's dirty-region history reached one frame further back than
this buffer's did — a region drawn two frames ago and clean now would keep its
old pixels. The firmware worked around that by repainting the whole layer
every frame (`M7_CONTROL->full_redraw`, and the "Redraw mode" section of the
2026-09-21 report, which measured a dirty-region redraw as *no cheaper*
precisely because of this). Telling Slint the truth makes the dirty-region
path both correct and cheap, and `full_redraw` now defaults to 0.

The R5F firmware shares this crate, and is unaffected: it never calls either
function, because its DSS blends the plane in hardware and it never needed to
know what changed. Checked rather than assumed, as far as this host allows —
the crate builds for `armv7r-none-eabihf`, the R5F's own triple, and exports
both new symbols, so an R5F link resolves them:

```
$ nm -g libmcui_fw_slint.a | grep safety_ui_
00000000 T safety_ui_init
00000000 T safety_ui_last_dirty
00000000 T safety_ui_render
00000000 T safety_ui_set_reused_buffer
```

**The R5F firmware image itself is not built here**, and that is a gap, not a
claim: `CONFIG_MCUI_FW_SLINT` follows `MCUI_FW_DISPLAY_DSS`, which needs
the AM62P board, and this host's Zephyr workspace has no TI K3 SoC support at
all (`soc/ti/k3/common` is missing, so even `-b verdin_am62p/...` fails to
configure — before and after this change alike). What is verified is that the
one C file both firmwares share, `platform/fw/src/display_slint.c`, compiles
as part of the M7 image, and that the crate builds for both triples.

### 2. The compositor knows where to look

`struct compose_cover` (`src/compose.h`) is one bit per 32 pixels of every row
of the layer window, set when that segment holds a pixel the overlay is not
fully transparent in. `compose_covered()` walks it and touches nothing else.

A bitmap rather than a list of runs, on purpose. A bit is positional, so a
rectangle that the renderer redrew is folded in by recomputing the bits it
covers — no list to splice, no order to preserve. That is what lets Slint's
rectangles be applied to the map directly. 32 pixels is also 128 bytes, four
of this core's cache lines, so a covered run is a whole number of lines and
the cache maintenance can go run by run instead of over the whole buffer.

A map of what the overlay contains is a cache, and a cache that disagrees with
the overlay is a wrong picture on a safety display. `tests/compose` therefore
asserts agreement first: for every overlay it builds, the map walk must write
exactly the pixels the old exhaustive scan wrote and nothing outside the
window, and an incremental rectangle update must leave the map saying exactly
what a full rebuild would say — including when the layer shrinks and the map
has to forget.

One more case asserts that the map is still *worth* having, because every
other test would pass if it stopped saving work: a map with every bit set
composites perfectly correctly and scans the whole window, which is what the
firmware did before. At the layer's real 1024x600, with a shape chosen to be
hard rather than flattering — two three-pixel dial rings, which put a few lit
pixels into a great many segments — it reports:

```
layer draws 28490 px of 614400 (4.63%); the map sends the compositor at 70016 (11.39%)
```

8.8 times less than the 614 400 the old scan read every frame. **That layer is
synthetic**: it is the shape of the cluster, not the cluster, and what it pins
is the property, not a number. The measured layer covers 1.1% of its window,
so the real reduction should be larger. The number that settles the speed
comes off the board.

11 cases on native_sim.

### 3. Nothing is copied, and the panel sets the pace

With a usable frame from the ring, the safety layer is blended straight into
the buffer the A53 published and the LCDIF is pointed at that buffer. There is
no copy and no second buffer. The safety pixels still never pass through the
A53 or its GPU: the M7 writes them, the M7 flips, and nothing reaches the
panel that the M7 did not write.

`lcdif_m7_set_fb()` already blocked until the LCDIF latches the address at a
vblank. That is the clock; the loop only had to stop sleeping after a flip
that had already waited. `CONFIG_MCUI_M7_RENDER_HZ` now paces the fallback
picture alone — the case where the M7 paints the whole screen itself — and
keeps its 10 Hz default, because a core whose other job is a control loop
should not spend all of itself repainting a picture nobody is waiting for.

## One composite per published frame, but not one flip

The layer is blended *into* the A53's buffer, so blending a second time into
the same buffer would compound every half-transparent pixel in it. A tick that
finds no new frame therefore does nothing at all — and there is nothing to
show in any case, since the panel is already scanning that composite.

**"Composited" is not "on the panel", and conflating them deadlocks the two
cores.** If the flip does not latch, `shown` never moves; the producer waits
for `shown` to move past the sequence a slot holds; and a consumer that
treats the frame as done never tries again. Both sides then wait, and the
symptom is a frozen panel with nothing to point at. So the firmware keeps two
numbers, and a composite whose flip did not latch is retried on its own,
without blending again.

That decision — composite, retry the flip, repaint the whole screen, or
nothing — is `src/frame_policy.c`, a file with no Zephyr and no MMIO in it for
the same reason `app_frame.c` has none: it is a decision about a pair of
sequence numbers, so `tests/frame_policy` walks it exhaustively on native_sim
rather than leaving it to be guessed at through a panel. Nine cases, including
the deadlock from both sides and a producer that restarts at sequence 1 and
must not be mistaken for the sequence 1 already composited.

The consequence, stated plainly: **the safety layer advances at the producer's
rate.** With the A53 publishing at 60 Hz the panel runs at 60. With the A53
publishing at 10 Hz the layer moves at 10 — which is the rate the AM62P
firmware runs the same layer at by design, so it is inside the envelope, but
it is a dependency the AM62P port does not have, because there the DSS blends
two hardware planes and the layer is independent of the application by
construction. If the producer stops for `CLUSTER_FRAME_RING_TIMEOUT_MS` the
ring declares it gone and the M7 takes the whole screen back at its own rate.

The alternative was to keep a journal of the pixels the composite overwrote,
so the M7 could restore the A53's frame and re-blend into the buffer the panel
is scanning. It was written and removed: it costs a restore-and-reblend inside
the live buffer, which tears the safety layer — the one thing this design
exists to protect — and it buys a case that does not arise while the producer
keeps up. If the layer's independence from the producer's rate turns out to
matter, the honest fix is a third scan-out buffer for the M7, not a journal.

## No second release rule

The M7 writes into buffers the A53 owns, so the A53 has to know when a buffer
is its own again. That rule already exists and is already tested: a buffer
holding sequence S is the producer's again once `shown` has moved **past** S
(`tests/frame_ring`, commit a014989). "Past" is strict, which is what makes it
cover both cases at once — the buffer being composited (nothing is shown past
it yet) and the buffer the LCDIF is still scanning (`shown` names it).

A `held` bitmask was written into `frame_ring.h` during this step and then
deleted. Two rules for one thing is how two cores come to disagree.

What the ring did gain is `consumer_writes`: the M7 says, once, that it blends
into the buffers it is given, so a producer that would otherwise redraw only
what changed knows it must redraw in full. `cluster_frame_ring_init()`
deliberately leaves it alone, because a producer restart does not change a
property of the consumer.

## The carveout had to grow

With one application buffer the A53's GPU draws into the very frame the M7 is
blending into and the panel is scanning. Three is the least that works: the
A53 renders one, the M7 blends a second, the LCDIF shows a third. Three do not
fit in 32 MiB, so the carveout is 64 MiB — the change
`docs/step6-a53-producer.md` specified, applied here as the overlay
reservation, `M7_CACHEABLE_SIZE`, and the `tests/app_frame` assertion that
existed to make it a deliberate act.

U-Boot applies the reservation from `overlays.txt`, so it needs
`provision.sh` and a **reboot**; Linux will not resize a `no-map` region at
runtime. The producer's own `CONFIG_GC_COMMON_MCUI_RING_BUFFERS` has to go
from 1 to 3 in the driver repository.

## Reading the evidence

Status block version 4 (`src/m7_mem.h`); `scripts/status.sh` decodes all of it.

| field | what it answers |
| --- | --- |
| `scan_px` | how many pixels the coverage map says to look at |
| `compose_px` | how many were actually written |
| `dirty_rects` | how many rectangles the last render reported |
| `render_us`, `compose_us` | the two halves of the work |
| `work_us` | model + render + composite, without the vblank wait: what has to fit in 16 510 us |
| `frame_us` | measured flip to flip — a flip returns at a vblank, so this is a whole number of panel frames |
| `fps_x100`, `missed` | derived from `frame_us` over a one-second window |
| `inplace` | frames blended into the A53's own buffer |
| `lcdif_err`, `lcdif_wait_us` | whether flips are latching at all, and how long they wait |
| `ring_flags` | `attached`, `A53-alive`, `frame`, `in-place` |

One caveat on reading `compose_us` against the 2026-09-21 report: it is not
the same measurement. There, the composite was timed and the 4 MiB flush that
followed it was not. Here the cache maintenance is part of the composite --
invalidate the run before reading it, flush it after writing it -- so it is
inside the number. The new `compose_us` therefore covers strictly more work
than the old one did, which is the direction that makes a comparison safe.

`scan_px` against `compose_px` is the pair that says whether the map is doing
its job: before this step the compositor effectively scanned 614 400 to write
11 233. `ring_pa` against `lcdif_fb` is the pair that says nothing was copied
— on the in-place path they are the same address, and
`scripts/dump_fb.sh ring` and `scripts/dump_fb.sh shown` dump the same buffer.

Two knobs make the comparison on one image, with no reload:

- `M7_CONTROL->inplace = 0` — back to the old path through the M7's own
  scan-out buffers.
- `M7_CONTROL->full_redraw = 1` — back to repainting the whole layer.

```sh
BOARD_PW=... platform/fw_imx8mp/scripts/status.sh
BOARD_PW=... platform/fw_imx8mp/scripts/dump_fb.sh shown evidence/step7_shown.png
```

## Measured on the board

2026-09-22, route 3 installed from `build/fw_60fps` (this repository f1f5a6b, status
version 4, ring version 2), one running image, four settings walked in one
board session by `scripts/measure_60fps.sh`. The producer is `frame_pub`
rotating three buffers, which is what the 64 MiB carveout is for.

| `inplace` | `full_redraw` | render | composite | **work** | frame | `scan_px` | `compose_px` | rects | fps |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 0 | 4 539 us | **1 480 us** | **6 072 us** | 16 983 us | 27 136 | 12 768 | 5 | 57.76 |
| 1 | 1 | 20 079 us | 1 304 us | 21 437 us | 34 024 us | 22 784 | 11 806 | 0 | 29.38 |
| 0 | 0 | 3 860 us | 43 433 us | 48 496 us | 85 103 us | 21 952 | 11 114 | 5 | 9.96 |
| 0 | 1 | 18 944 us | 44 025 us | 64 154 us | 102 105 us | 19 104 | 9 740 | 0 | 9.97 |

The first row is the firmware as it ships. **6 072 us is 37% of a panel
frame**, and `frame_us` — measured flip to flip, so a whole number of panel
periods — is 16 983 us against the panel's 16 510. The M7 can hold 60 Hz with
room to spare.

Reading across the rows, each knob costs what it was expected to:

- **The composite: 1 480 us against 43 433 us**, a factor of 29, and the
  comparison is conservative twice over. The old path's number excludes the
  gradient fill (charged before the timer), and the new one *includes* the
  cache maintenance the old one did not — 4 MiB of whole-buffer flush that
  measured about 17 ms on its own, ~130 ns a cache line.
- **The scan: 27 136 pixels against the window's 614 400**, a factor of 22.6,
  which is the coverage map doing exactly what `tests/compose` predicted — and
  better than the synthetic test's 8.8, because the real layer is sparser than
  the two dial rings that test uses.
- **The render: 4 539 us against 20 079 us**, a factor of 4.4. This is the one
  that overturns a previous finding rather than improving on it. The
  2026-09-21 report measured a dirty-region redraw as *no cheaper* than a full
  one and concluded the speed digits change every frame anyway. That was an
  artefact of the crate telling Slint it rendered into swapped buffers when
  the M7 keeps one: the firmware could only be correct by repainting
  everything, and a dirty-region redraw that repaints everything is not
  cheaper. Told the truth, it repaints 5 rectangles and costs a quarter.
- **The two together**: 6 072 us against 64 154 us, a factor of 10.6. Either
  knob alone leaves the frame over budget.

### That nothing is copied, from the hardware's own registers

The buffer the LCDIF is scanning is the A53's, not the M7's. Read back out of
`CTRLDESCL_LOW0_4` rather than assumed:

| setting | `ring_flags` | `lcdif_fb` | whose buffer |
| --- | --- | --- | --- |
| `inplace=1` | `0xf` — attached, alive, frame, **in-place** | `0x8200_8000` | the producer's |
| `inplace=1` | `0xf` | `0x8240_8000` | the producer's |
| `inplace=0` | `0x7` — no in-place bit | `0x8180_8000` | `fb_scanout[0]` |
| `inplace=0` | `0x7` | `0x8180_8000` | `fb_scanout[0]` |

`lcdif_fb` and `ring_pa` are not equal in a single sample and should not be:
`ring_pa` is the newest frame published, `lcdif_fb` is the one latched, which
is a frame behind. What matters is *which set* it is drawn from, and with
`inplace=1` the panel is scanning out of the producer's rotation while the
M7's own scan-out buffers go untouched. The `inplace` counter stops rising the
moment the knob goes to 0 (564 in both fallback rows), and `lcdif_err` is 0
throughout with `lcdif_wait_us` between 4 700 and 12 450 — real vblank waits,
not a stalled chain.

`0x8200_8000` and `0x8240_8000` are also the proof that the carveout change is
live: both are above the old 32 MiB end at `0x8200_0000`, so the M7 accepted
and scanned out of memory that exists only because the reservation grew.

### The composite itself, checked per pixel

Dumped from the board with the model frozen, so both buffers are one frame:
`docs/evidence/step7_shown.png` is what the LCDIF was scanning,
`step7_safety.png` the overlay that made it. Looking at them proves nothing —
a composite that is subtly wrong looks like a composite — so
`scripts/check_composite.py` asserts the three promises per pixel
(`docs/evidence/step7_composite_check.txt`):

```
opaque          8314 px, 0 wrong
transparent  1007341 px, 0 wrong (frame_pub phase 5)
blended         4249 px, 0 whose implied application pixel is out of range
PASS
```

Every opaque pixel of the layer is in the scanned buffer exactly as the
renderer drew it; every one of the 1 007 341 pixels the layer left alone still
holds the application's frame, checked against `frame_pub`'s band pattern with
the phase recovered from a row the layer cannot reach; and every
half-transparent pixel inverts to an application pixel that lands on a byte.
The scanned address was `0x8200_8000` — the producer's buffer, not one of the
M7's.

The script is self-tested against synthetic data before being trusted on this
one: a correct composite passes, a single wrong opaque pixel is caught and
located, a single clobbered application pixel is caught.

### What these numbers do not say

- **fps is the producer's, not the M7's ceiling.** The M7 flips once per
  published frame, and `frame_pub` paints 4 MiB of uncached DDR through
  `/dev/mem`. 57.76 is what that producer sustained. `work_us` is the figure
  that does not depend on it, and it is the one that carries the claim.
- **The `missed` column is not in the table on purpose.** The counter is
  cumulative since the M7 started, and `measure_60fps.sh` reports the rise
  during each setting by differencing consecutive readings — which makes the
  *first* row a total since boot rather than a delta, including the fallback
  frames before the producer started. The rate for the first row follows from
  the other two columns instead: 60.57/57.76 means about 4.6% of frames took
  two panel periods, ~13 of the ~290 in that window.
- **A stand-in is not the application.** These are `frame_pub`'s frames, not
  Slint on the GPU. What they settle is the M7's side of the budget.

### Reproducing it

```sh
BOARD_PW=... PUB_HZ=200 SETTLE=5 platform/fw_imx8mp/scripts/measure_60fps.sh build/step7
```

Raw `mmio_rd` output in `build/step7/raw.txt`; the script restores both knobs
to their defaults on the way out, including when interrupted.

## The same, at 1280x800

Step 8 made the safety layer the whole panel, at origin (0,0), so the window
the compositor walks went from 614 400 pixels to 1 024 000 — 1.67x. Measured
the same way, on build 0x5cf16970, one running image, four settings in one
session (`docs/evidence/step8_measure_raw.txt`):

| `inplace` | `full_redraw` | render | composite | **work** | frame | `scan_px` | `compose_px` | rects | fps |
| --- | --- | --- | --- | --- | --- | --- | --- | --- | --- |
| 1 | 0 | 5 121 us | **2 151 us** | **7 379 us** | 17 032 us | 37 792 | 20 202 | 1 | 56.77 |
| 1 | 1 | 31 866 us | 1 963 us | 33 937 us | 34 011 us | 35 072 | 18 394 | 0 | 29.38 |
| 0 | 0 | 5 133 us | 43 907 us | 50 268 us | 102 107 us | 39 072 | 19 868 | 5 | 9.96 |
| 0 | 1 | 30 745 us | 44 120 us | 75 464 us | 102 091 us | 29 600 | 15 749 | 0 | 9.98 |

**7 379 us is 45% of a panel frame.** The claim survives the bigger layer with
more than half the budget still free.

Against the 1024x600 row, which is the useful comparison:

| | 1024x600 | 1280x800 | |
| --- | --- | --- | --- |
| window | 614 400 px | 1 024 000 px | 1.67x |
| `scan_px` | 27 136 | 37 792 | 1.39x |
| `compose_px` | 12 768 | 20 202 | 1.58x |
| composite | 1 480 us | 2 151 us | 1.45x |
| render | 4 539 us | 5 121 us | 1.13x |
| **work** | **6 072 us** | **7 379 us** | **1.22x** |

The window grew 1.67x and the frame's work grew 1.22x, which is the prediction
this page made before the measurement existed. The composite did not scale
with the window because it never looks at the window — it walks the coverage
map, and what grew was the layer's own drawing: the full-panel design draws
20 202 pixels where the centred one drew 12 768.

Two things are worth noticing beyond the headline:

- **`rects` is 1, not 5.** The full-panel design redraws as a single
  rectangle, where the centred one produced five. That makes the dirty-region
  path *more* valuable here, not less: the full-redraw row costs 31 866 us
  against 5 121, a factor of 6.2, where at 1024x600 it was 4.4.
- **`missed` is 4** during that setting, and this is the first run where the
  first row's figure is a true rise rather than a total since boot — the
  baseline reading added to `measure_60fps.sh` after the last round. Four
  frames over a five-second window.

The caveats from the 1024x600 run all still apply, unchanged: `fps` is the
producer's rate and not the M7's ceiling, because the M7 flips once per
published frame and `frame_pub` paints 4 MiB of uncached DDR through
`/dev/mem`; and a stand-in is not the application.

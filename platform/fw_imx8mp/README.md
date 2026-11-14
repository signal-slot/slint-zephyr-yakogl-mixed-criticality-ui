# Platform Firmware — Cortex-M7, Toradex Verdin iMX8M Plus

The MCU half of the platform, ported from the AM62P Cortex-R5F firmware
in [`../fw`](../fw). The M7 runs the same portable safety model
(`lib/platform_core`) and draws the same safety layer
([`../fw/ui/safety.slint`](../fw/ui/safety.slint)) with Slint's software
renderer, then **composites that layer over the rich UI's frame itself**,
because this SoC has neither a second display plane nor a PXP.

Nothing outside this directory is modified. The Slint crate
(`../fw/rust`), the UI (`../fw/ui/*.slint`) and the Slint runtime glue
(`../fw/src/display_slint.c`) are reused verbatim; only the Rust target triple
differs (`thumbv7em-none-eabihf` instead of `armv7r-none-eabihf`).

## Why the compositor is software

On the AM62P the R5F owns two DSS planes: the A53's frame on one, the safety
layer on an ARGB8888 overlay on the other, blended in hardware. The i.MX8M
Plus has no equivalent:

- **LCDIF v3 scans out one plane.** There is no hardware overlay on the
  scan-out path.
- **There is no PXP on this SoC.** The i.MX 8M Plus reference manual has no
  PXP chapter (chapter 13 "Display, Imaging and Camera" is MEDIA BLK_CTRL,
  LCDIF, ISI, MIPI CSI/DSI/DPHY, LDB, HDMI, ISP, DeWarp, NPU; chapter 15 is
  GPU2D and GPU3D). The live Linux device tree has no `pxp` node, `0x32f00000`
  is the PCIe PHY, and NXP's own MIMX8ML8 M7 headers define no PXP base
  although the MCUXpresso SDK ships `fsl_pxp.c` for the RT parts. PXP is an
  i.MX6/7/RT/8ULP block; it was not carried into the 8M family.
- **The only 2D blender is the Vivante GC520L** at `0x38500000`, which Linux's
  galcore driver owns and for which no bare-metal M7 driver exists.

So the safety core blends in software ([`src/compose.c`](src/compose.c)).
That is also the arrangement that keeps it in charge: nothing reaches the
panel that the M7 did not write. The cost is paid only where the safety layer
draws — it is transparent over most of the screen, so the compositor skips
whole runs of fully transparent pixels, and in the integrated shape it blends
straight into the buffer the A53 filled and the LCDIF scans out, touching
nothing else at all.

## The DDR map

[`src/m7_mem.h`](src/m7_mem.h) is the single definition, shared with the
Linux-side overlay and with the dump scripts:

| address | size | what | cacheable |
| --- | --- | --- | --- |
| `0x8000_0000` | 2 MiB | `ddr_code` — Zephyr text/rodata | yes |
| `0x8020_0000` | 14 MiB | `ddr_sys` — data, bss, heap, stacks, the 3 MiB Slint UI heap | yes |
| `0x8100_0000` | 4 KiB | status block (`struct m7_status`) and control block (`struct m7_control`) | **no** |
| `0x8100_1000` | 16 KiB | Zephyr console ring | **no** |
| `0x8100_5000` | 4 KiB | frame ring, for the A53 (reserved) | **no** |
| `0x8100_8000` | ~4 MiB | `fb_safety` — ARGB8888 safety overlay | yes |
| `0x8140_8000` | ~4 MiB | `fb_app` — XRGB8888 rich-UI frame | yes |
| `0x8180_8000` | ~4 MiB | `fb_scanout[0]` — XRGB8888, read by the LCDIF | yes |
| `0x81C0_8000` | ~4 MiB | `fb_scanout[1]` — the other one | yes |

Two scan-out buffers, because the LCDIF reads one of them for the whole frame
it is scanning: compositing into that one would tear. The M7 writes the other
and flips at a frame boundary
([`docs/step4-panel-takeover.md`](docs/step4-panel-takeover.md)).

These addresses moved when the second scan-out buffer was added, so nothing
should hard-code them. The firmware publishes all four in its status block and
`scripts/dump_fb.sh` reads them from there.

Cacheability is decided by [`src/m7_mpu.c`](src/m7_mpu.c), because the SoC's
static MPU table leaves everything from `0x8000_0000` non-cacheable except a
4 MiB code window. Two extra MPU regions make the whole 32 MiB carveout
write-back cacheable and then carve the 32 KiB Linux polls back out. The
framebuffers are flushed by hand once per frame; the status block and the log
ring need no maintenance on either side.

## Console and status, with no serial port

The M7 has no serial console on the Mallow carrier. Everything it reports goes
into DDR:

- `CONFIG_RAM_CONSOLE` puts Zephyr's `printk` (and, through
  `CONFIG_LOG_MODE_MINIMAL`, every log line) into the ring at `0x8100_1000`.
- The resource table carries one `RSC_TRACE` entry pointing at that same ring,
  so Linux's remoteproc also exposes it as
  `/sys/kernel/debug/remoteproc/remoteproc0/trace0`.
- `struct m7_status` at `0x8100_0000` holds a heartbeat, the frame counters and
  the measured render and composite times.
- `struct m7_control` at `0x8100_0800` is written from Linux to steer the
  running firmware without reloading it.

There is no RPMsg, no vring and no Messaging Unit traffic, so the M7 side
cannot disturb whatever the A53 is doing.

## Build

```sh
scripts/build.sh build/fw_imx8mp
scripts/build.sh build/fw_imx8mp_takeover -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y   # the route-3 image
```

Needs a Zephyr 4.4 west workspace at `ZEPHYR_WORKSPACE`, the Zephyr SDK
(`ZEPHYR_SDK_INSTALL_DIR`, or Zephyr's own SDK lookup when it is unset),
`cargo` with the `thumbv7em-none-eabihf` target, a Slint checkout at
`MCUI_SLINT_DIR`, and `dtc` for the overlay. The scripts run from the
repository root (`platform/fw_imx8mp/scripts/...`); the board-side ones take
`BOARD_HOST` and `BOARD_PW`.
It produces `build/fw_imx8mp/zephyr/zephyr.elf` and
`build/fw_imx8mp/mcui-imx8mp_hmp_overlay.dtbo`.

## Run

```sh
export BOARD_PW=<board sudo password> BOARD_HOST=torizon@<board>
scripts/provision.sh build/fw_imx8mp     # once: install the overlay, set tdxargs
#   reboot the board here
scripts/start.sh build/fw_imx8mp         # every boot: remoteproc load + start
```

`provision.sh` makes two additive changes and touches neither `bootcmd` nor
`/boot/m7fw.bin`: it installs `mcui-imx8mp_hmp_overlay.dtbo` alongside
Toradex's overlays and adds it to `overlays.txt` keeping every overlay already
listed, and it appends `clk-imx8mp.mcore_booted=1` to `tdxargs` keeping
whatever is already there. To undo it, drop the `.dtbo` from `overlays.txt`
and reboot.

The overlay is Toradex's `verdin-imx8mp_hmp_overlay.dtbo` with one change: the
M7's carveout is 32 MiB instead of 16 MiB, because 16 MiB cannot hold the
image plus four 1280x800x4 buffers. Everything else — the clock, the
Messaging Unit channels, the SRC syscon, the vring and resource-table
addresses, the peripherals handed to the M7 — is identical, so the existing
runbook still applies. It also depends on the U-Boot `bootaux` prime of Toradex's Cortex-M
remoteproc set-up, which this repository does not carry; without that prime
the remoteproc kick to the M7 times out.

## Evidence

```sh
# is it alive?  magic 'SAF7', heartbeat, frame counters, timings, the panel
scripts/status.sh                 # decoded;  --raw for mmio_rd's own output
# what the display chain is doing, read-only
scripts/panel_regs.sh
# the console
ssh "$BOARD_HOST" 'sudo cat /sys/kernel/debug/remoteproc/remoteproc0/trace0'
# the pictures.  `shown` is whatever the LCDIF is scanning right now, so it is
# a picture of the panel taken without looking at the panel.
scripts/dump_fb.sh safety   out/safety.png
scripts/dump_fb.sh app      out/app.png
scripts/dump_fb.sh scanout0 out/scanout0.png
scripts/dump_fb.sh shown    out/shown.png
```

`struct m7_control` steers what those show, without reloading the firmware:

| address | field | effect |
| --- | --- | --- |
| `0x8100_0804` | `app_alive` | `1` — the safety layer draws transparent, as it will over the A53's frame; `0` — it paints its own background, the "application is gone" picture |
| `0x8100_0808` | `scene` | `0` meter cluster, `1` medical monitor |
| `0x8100_080c` | `demo` | `1` runs the built-in drive cycle |
| `0x8100_0810` | `compose_mode` | Only the fallback path reads this. `0` blends `fb_app`+overlay into the scan-out buffer, keeping `fb_app` intact for the dumps; `1` copies `fb_app` first, then blends in place; `2` blends only, copying nothing |
| `0x8100_0814` | `freeze` | `1` stops the model, so a dump of the buffers is one consistent frame — and stops the flipping, so the panel keeps what it has |
| `0x8100_0818` | `diag_flush` | `1` (the default) also flushes the overlay and the rich-UI frame, which only a dump from Linux needs; see below |
| `0x8100_081c` | `full_redraw` | `1` repaints the whole safety layer every frame. The default is `0` — repaint what Slint says changed — which became both correct and cheap once the crate was told the overlay is one reused buffer; see below |
| `0x8100_0820` | `takeover` | `1` — drive the panel: adopt the running LCDIF and flip it to the M7's scan-out buffers. `0` (the default) — touch no display register at all, not even a read, which is what the M7 must do while Linux's DRM owns the chain. `CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y` starts at `1` instead |
| `0x8100_0824` | `backlight` | `1` (the default) turns PWM3 on if it is found off — a previous owner's shutdown leaves a live picture behind a dark backlight |
| `0x8100_0828` | `standin` | what goes under the safety layer when there is no usable A53 frame: `1` (the default) the moving gradient, `0` black. A shipped system wants `0` — when the A53 is gone, the screen around the safety window must not keep showing something that looks like a running application |
| `0x8100_082c` | `inplace` | `1` (the default) blends the safety layer straight into the frame the A53 published and points the LCDIF at that buffer — nothing is copied, which is what makes the panel's rate reachable. `0` is the older path through the M7's own scan-out buffers, kept so the two can be measured against each other on one image |

**These addresses are an interface.** Shell scripts and runbooks write them by
number and cannot be recompiled against the header, so `struct m7_control` is
append-only and `tests/app_frame` pins the ones written down here. A field
inserted in the middle moves `takeover`, and the only symptom is a panel that
never lights.

```sh
ssh "$BOARD_HOST" 'sudo ./mmio_rd 0x81000804 = 1'    # pretend a rich UI is running
```

## What it costs

From the firmware's own counters, 1280x800, one M7 at 800 MHz. `pixels written`
is what the compositor actually wrote; everything else it leaves alone.

| | render | composite | pixels written |
| --- | --- | --- | --- |
| rich UI alive, blend into the scan-out buffer | 5 978 us | 14 913 us | 11 233 |
| the same, without the dump-only cache flush | 4 967 us | 15 148 us | 11 968 |
| no rich UI: the safety layer owns the screen | 20 905 us | 23 052 us | 614 400 |

**These are the numbers before step 7**, kept because they are what the change
was aimed at. The second row was the shape the integrated system used — about
**20 ms a frame**, so the 10 fps the AM62P design uses cost a fifth of the M7.
The third row's 614 400 is exactly 1024x600: with no application underneath,
the layer is opaque and covers its whole window.

11 233 of 1 024 000 is 1.1% of the screen, so the blend was never where the
15 ms went. Most of it was the scan across the layer's own 1024x600 rectangle
looking for transparent runs — 614 400 cached reads to find 11 000 pixels.

`docs/step7-60fps.md` is what replaced it: the renderer says which rectangles
it drew, a coverage map turns that into where the compositor has to look, and
the layer is blended straight into the frame the A53 published rather than
copied into a buffer of the M7's own. Read the numbers from a running board
with `scripts/measure_60fps.sh`, not from this table.

Those numbers depend on `src/m7_mpu.c` enabling the caches. Before it did, the
same work took 378 ms to render and 519 ms to composite.

### Which buffers need cache maintenance

Only one of the three, for correctness:

- **the overlay** — the renderer writes it and the compositor reads it, both on
  the M7 through the same D-cache. Coherent with each other whatever the cache
  holds.
- **the rich-UI frame** — the same while the M7 paints the stand-in. In the
  integrated system the A53 writes it, and the M7 must then *invalidate* before
  reading, not flush.
- **the scan-out buffer** — read by the display, which is not a cache
  participant. Must be flushed, always.

The first two are flushed only so a dump from Linux sees the frame just drawn,
which is what `M7_CONTROL->diag_flush` turns off: 1.0 ms of the 6.0 ms render.

### Redraw mode

`full_redraw` used to have to be `1`, and this file used to say a dirty-region
redraw was no cheaper anyway — 6 805 us against 6 305 us. Both were symptoms of
the same thing. The overlay is a single buffer that is never cleared between
frames, while the shared Rust crate told Slint it renders into swapped buffers
(`RepaintBufferType::SwappedBuffers`, right for the R5F's two DSS buffers), so
Slint's dirty-region history reached one frame further back than this buffer's:
a region drawn two frames ago and clean now would keep its old pixels. The
firmware could only be correct by repainting everything, and a "dirty-region"
redraw that repaints everything is not cheaper.

`fw_display_slint_reused_buffer()` tells Slint the truth, `display_m7.c` calls
it at init, and the default is now `0`. Setting it to `1` is how the two are
measured against each other on one image. That fix is the one this file used to
call "a change to `../fw/rust/src/lib.rs`, a file this port deliberately does
not touch": the port does touch it now, by adding two entry points the R5F
never calls.

## Where it stands

Parts of this file predate steps 6 to 9, which changed three things:

- **The design is the panel's.** The safety layer is built against
  `ui/1280x800` on this board, from the same `include/cluster/ui_layout.h` as
  the AM62P's 1024x600 ([`docs/step8-1280x800.md`](docs/step8-1280x800.md)).
- **The A53 publishes into the frame ring.** The producer is yakogl's Slint
  example on the A53; [`tools/frame_pub.c`](tools/frame_pub.c) remains as a
  stand-in from Linux ([`docs/step6-a53-producer.md`](docs/step6-a53-producer.md)).
  This repository's Supervisor has a producer of its own
  (`supervisor/core/link_ring.c`, `link_ring_core.c`), which is to replace
  that example. It reads this firmware's map from [`src/m7_mem.h`](src/m7_mem.h)
  (the A53's buffers are `M7_FB_A53_ADDR`, four of them), publishes the ring's
  format code `CLUSTER_FRAME_RING_FMT_XRGB8888`, checks the status block and
  the page before it publishes, and is run on the host against
  [`src/app_frame.c`](src/app_frame.c) and
  [`src/frame_policy.c`](src/frame_policy.c) (`tests/link_ring`). It has not
  run on a board.
  One thing it does that the example never did: while the application slot is
  down it publishes a frame with `app_alive = 0` and no buffer (`pa = 0`), so
  that this firmware refuses it and shows its fallback picture; the status
  block then reads `ring_verdict` 5 (bad address) and `ring_rejected` counts
  for as long as the application is down.
- **The Supervisor can start this firmware** (its `route3.conf`;
  `supervisor/core/m7_boot.c`, `panel_imx8mp.c`). It takes the firmware from
  a blob the second-stage loader places in DDR
  (`sdk/tools/m7split.py` makes it from this build's ELF: one record per
  loadable segment, the vector table for the ITCM among them), copies it to
  the ITCM and to this firmware's code region, hands over the ring's session
  in `m7_control.a53_session` and releases the core. It brings the panel up
  with the backlight off, publishes no frame before the panel runs, and
  stops this core again if it is not seen beating within 3 s or the panel is
  not up 1 s after the release, which is inside this firmware's own deadline
  for a first frame (`CONFIG_MCUI_M7_FIRST_FRAME_WAIT_MS`). It writes the
  A53's half of the boot timeline page, `CLUSTER_TL_A53_APP_FRAME1` included,
  which [`src/main.c`](src/main.c) reads. For that route this firmware has to
  be built with `CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y`;
  [`scripts/route3-payload.sh`](scripts/route3-payload.sh) refuses a build
  without it and makes the loader's payload from the two builds. Tested on
  the host against this firmware's ring code (`tests/m7_boot`); not run on a
  board. The plan for the first run is `docs/imx8mp-route3-first-run.md` at
  the repository's top (Japanese).
- **The M7 owns the vehicle state and the background**
  ([`docs/step9-vehicle-and-background.md`](docs/step9-vehicle-and-background.md)),
  and composites in place at the panel's rate
  ([`docs/step7-60fps.md`](docs/step7-60fps.md)).

The M7 owns the LCDIF on the board: [`src/lcdif_m7.c`](src/lcdif_m7.c) adopts
the running chain and flips the scan-out address at a vblank
([`docs/step4-panel-takeover.md`](docs/step4-panel-takeover.md)).
[`docs/integration.md`](docs/integration.md) is the design. The power-on boot
that carries this firmware in yakogl's direct image is described in yakogl's
`docs/notes/imx8mp-direct-boot.md`; measured on 2026-11-08: 536.6 ms from
power-on to the first M7 picture latched, and the A53 rich UI at 60 fps
without frame gaps.

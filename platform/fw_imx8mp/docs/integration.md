# Integrating the M7 safety layer with the A53 rich UI

Stand-alone, the M7 renders the safety layer, paints a stand-in frame where
the rich UI will go, composites the two and leaves the result in DDR. This
document is the design for the last step: the A53 supplies the frame, and the
M7 owns the panel. It is written down before it is built, because it commits
both sides to a memory layout and a handshake.

What exists today is marked *(done)*: the frame ring and both halves of its
protocol, both scan-out buffers, and the M7 owning the panel — that last one
runs on the board, see
[`step4-panel-takeover.md`](step4-panel-takeover.md). What is left is the A53
half: nobody publishes into the ring yet except `tools/frame_pub.c`, a stub
that does it from Linux so the M7's consumer can be exercised before the A53
image exists. The one open question this document used to carry —
who owns the LCDIF — has been decided in favour of the M7, and route 2 has now
been ruled out by measurement rather than argument; see "Compositing and the
flip".

## What changes, in one paragraph

On the AM62P, `platform/fw/src/display_slint.c` renders the safety layer into
a DSS overlay plane and the DSS blends it over the plane holding the A53's
frame; `supervisor/core/rich_ui.c` hands frames over by physical address
through the mailbox link, and the R5F answers with a vsync message naming the
frame currently on screen. On the i.MX8M Plus there is one LCDIF plane and no
blender (`../README.md` says why), so the *same three messages* survive but
the R5F's "program the second plane" step becomes "blend into the scan-out
buffer, then flip the LCDIF".

## The memory layout

`src/m7_mem.h` reserves the safety overlay, the stand-in application frame and
**both scan-out buffers**, and the carveout is **64 MiB** so that the A53's
three application buffers fit as well *(all done)*:

| address | size | what | written by | read by |
| --- | --- | --- | --- | --- |
| `0x8100_0000` | 4 KiB | status and control blocks *(done)* | M7 | Linux, A53 |
| `0x8100_1000` | 16 KiB | console ring *(done)* | M7 | Linux |
| `0x8100_5000` | 4 KiB | **frame ring** (below) *(done)* | A53 | M7 |
| `0x8100_8000` | ~4 MiB | `fb_safety`, ARGB8888 premultiplied *(done)* | M7 | M7 |
| `0x8140_8000` | ~4 MiB | `fb_app[0]`, XRGB8888 *(done)* | A53, then M7 | LCDIF |
| `0x8180_8000` | ~4 MiB | `fb_scanout[0]`, XRGB8888 *(done)* | M7 | LCDIF |
| `0x81C0_8000` | ~4 MiB | `fb_scanout[1]`, XRGB8888 *(done)* | M7 | LCDIF |
| `0x8200_8000` | ~4 MiB | `fb_app[1]`, XRGB8888 *(done)* | A53, then M7 | LCDIF |
| `0x8240_8000` | ~4 MiB | `fb_app[2]`, XRGB8888 *(done)* | A53, then M7 | LCDIF |
| `0x8100_5800` | 160 B | the M7's page: vehicle state + background descriptor *(done, step 9)* | M7 | A53 |
| `0x8300_8000` | ~4 MiB | `fb_bg`, the background picture, rendered once at boot *(done, step 9)* | M7 | A53 |

"written by A53, then M7" in the last column is the part that changed with
step 7 and is easy to miss: the M7 blends the safety layer **into** the
application buffer and points the LCDIF at that buffer, so an `fb_app` buffer
is written by both cores in turn and read by the display. It is never copied.
`fb_scanout[0..1]` are now only for the fallback picture — no application, so
the M7 paints what is underneath as well.

The first seven rows fit the old 32 MiB carveout with 64 KiB to spare, which
is why the two scan-out buffers could be built and run without re-provisioning
the board. The last two do not, so the carveout in
`dts/mcui-imx8mp_hmp_overlay.dts` is 64 MiB
(`reg = <0 0x80000000 0 0x4000000>`) and `M7_CACHEABLE_SIZE` in
`src/m7_mem.h` says the same number, which is also what sizes the MPU region.
Both addresses are still plain DDR on a 2 GB module. Growing it costs a
**reboot**: U-Boot applies the reservation from `overlays.txt` and Linux will
not resize a `no-map` region at runtime.

**The frame ring is at `0x8100_5000`, not `0x8100_2000`.** This document used
to say `0x8100_2000`, which is *inside* the 16 KiB console ring that starts at
`0x8100_1000`: the two would have overlapped the first time the A53 attached.
`0x8100_5000` is the first page past the console and still inside the 32 KiB
non-cacheable MPU window.

Nothing should hard-code any of these. The running firmware publishes every
buffer address in its status block and `scripts/dump_fb.sh` reads them from
there — the map has already moved once, when the second scan-out buffer was
added (`step4-panel-takeover.md`).

Three application buffers, for the same reason the AM62P uses three: the A53
must always have one that neither the M7 nor the display is reading. With the
M7 compositing into them that is sharper than it was — with a single buffer
the A53's GPU would draw into the very frame the M7 is blending into and the
panel is scanning — and the rule that keeps them apart is in
`include/cluster/frame_ring.h`: a buffer holding sequence S is the producer's
again once `shown` has moved **past** S. The two scan-out buffers stay for the
fallback, where the M7 owns the whole picture and still needs one the LCDIF is
not reading.

## The frame ring: what replaces the mailbox

`include/cluster/ipc.h`'s `struct cluster_frame` (`pa`, `width`, `height`,
`stride_bytes`, `format`, `seq`, `app_alive`) is the right message and does not
change. What changes is how it arrives. On the AM62P it is a mailbox doorbell
plus a shared-memory ring. Here both cores are Zephyr, both can see the same
non-cacheable DDR page, and the M7 is polling at 100 Hz anyway, so the frame
ring needs no interrupt at all:

The layout and both halves of the protocol are
[`include/cluster/frame_ring.h`](../../../include/cluster/frame_ring.h)
*(done)*. It is header-only and depends on nothing but `cluster/ipc.h`, so the
A53 side can use it from another repository by including that one file — there
is no module to link and, more to the point, no second copy of the layout to
drift.

```c
struct cluster_frame_ring {
	uint32_t magic;     /* 'FRM7' once the A53 has attached */
	uint32_t version;
	uint32_t slots;     /* 3 */
	uint32_t produced;  /* +1 once a slot is fully written */
	struct cluster_frame slot[3];   /* unchanged from ipc.h */
	uint32_t a53_alive; /* +1 every A53 tick: the heartbeat */
	uint32_t consumed;  /* the M7 writes: last seq composited */
	uint32_t shown;     /* the M7 writes: seq now scanning out */
};
```

The rules, which the header enforces so neither side has to remember them:

- **The A53** renders into the buffer for `cluster_frame_ring_next_slot()`,
  flushes it, and calls `cluster_frame_ring_publish()`, which fills the slot,
  issues a release barrier and only then increments `produced`. It must never
  write the slot a reader could still be using, which is exactly what three
  slots and one in-flight consumer guarantee — and what the native test walks
  two full turns of the ring to check.
- **The M7** calls `cluster_frame_ring_take()`, which returns the newest
  complete frame and skips the rest, because a safety display shows the most
  recent picture and never a backlog. If the producer came all the way round
  mid-copy, the slot's `seq` no longer matches the counter and the frame is
  refused rather than shown half-written.
- **`a53_alive`** replaces the mailbox heartbeat, and
  `cluster_frame_ring_alive()` applies the same 1500 ms
  (`PLAT_HEARTBEAT_TIMEOUT_MS`) the AM62P uses. When it goes false the safety
  layer stops drawing transparent and paints its own background, and the M7
  keeps flipping its own frames. That is the point of the split, and on this
  SoC it is stronger than on the AM62P: the M7 owns the LCDIF, so a dead A53
  cannot take the panel down with it.

The A53's side is four calls:

```c
static volatile struct cluster_frame_ring *ring = (void *)0x81005000;

cluster_frame_ring_init(ring);                      /* once */

/* every rendered frame */
unsigned int slot = cluster_frame_ring_next_slot(ring);
render_into(fb_app[slot]);
sys_cache_data_flush_range(fb_app[slot], FB_BYTES);
struct cluster_frame f = { .pa = fb_app_pa[slot], .width = 1280, .height = 800,
			  .stride_bytes = 1280 * 4, .format = 0x7, .app_alive = 1 };
cluster_frame_ring_publish(ring, &f);

/* from periodic work, not the render loop: it must beat with no frame to show */
cluster_frame_ring_heartbeat(ring);
```

`cluster_frame_ring_shown()` is what the A53 reads instead of the AM62P's
`struct cluster_vsync`, so its triple buffering keeps working unchanged.

## Compositing and the flip

Per render tick on the M7:

1. Read `produced`; pick the newest complete slot. If `magic` is unset or
   `a53_alive` has not moved for 1500 ms, treat it as no application
   *(done — `src/app_frame.c`)*.
2. If that slot's sequence is the one already composited, **do nothing**: the
   layer is blended into the A53's buffer, so blending twice would compound
   its half-transparent pixels, and the panel is already scanning that
   composite *(done — `src/main.c`)*.
3. Render the safety layer into `fb_safety` with `app_alive` from the slot,
   repainting only what Slint says changed, and fold the rectangles it reports
   into the coverage map *(done — `display_m7_render()`)*.
4. `compose_covered()` the layer straight into the A53's buffer: only the
   runs the map says are covered, invalidating each run before reading it and
   flushing it after writing it. Nothing is copied and the rest of the buffer
   is never brought into the M7's cache *(done — `src/compose.c`)*.
5. `lcdif_m7_set_fb(that buffer)`, which blocks until the LCDIF latches the
   address at a vblank — and is therefore also what paces the loop
   *(done — `src/lcdif_m7.c`, called from `panel_show()`)*.
6. `cluster_frame_ring_set_shown()` with that sequence, and only now: it is
   what releases the buffer the panel has just moved off *(done)*.

Without a usable application frame the older path runs instead: paint the
stand-in (or black), composite into the free `fb_scanout` buffer, flush it
whole, flip and swap. That one pays for the screen rather than for the layer,
so it is paced by `CONFIG_MCUI_M7_RENDER_HZ` at 10 Hz rather than by the
panel. `M7_CONTROL->inplace = 0` forces it, which is how the two are measured
against each other on one image (`step7-60fps.md`).

Step 6 was the only new driver work, and it was not new code: the A53 LCDIF
driver of yakogl (`driver/src/display/imx8mp_lcdif.c`,
`imx8mp_display.c`, https://github.com/signal-slot/yakogl) already adopts a running LCDIF and flips the scan-out
address with `imx8mp_display_set_fb()`. `src/lcdif_m7.c` is that file's flip
and backlight paths with two differences: no MMU mapping (the M7 has an MPU
and the SoC's static table already covers `0x32e8_0000` as Device memory, so
`DEVICE_MMIO` becomes a plain pointer), and the adopt path only — the M7 must
never cold-start the chain, because the clocks and the MEDIAMIX power domain
belong to whoever brought the panel up.

**Who owns the LCDIF is decided: the M7 does.** While Torizon is running,
Linux's DRM owns it, so flipping the scan-out address from the M7 writes a
register Linux believes it owns. Three arrangements were on the table:

1. **Linux hands the panel over.** Unbind the DRM driver
   (`echo 32e80000.lcd-controller > /sys/bus/platform/drivers/imx-lcdifv3/unbind`;
   the bound driver on this board is `imx-lcdifv3`, not `imx-lcdif`) before
   starting the M7 firmware. Reversible by rebinding — but the unbind runs
   `drm_atomic_helper_shutdown()`, the full disable path, so it leaves the M7
   nothing to adopt. Quieting Linux's DRM *client* instead keeps the chain up.
2. **The M7 adopts a live chain that Linux is still flipping.** The scan-out
   address register is double-buffered and latched at vsync, so each flip is
   atomic and does not tear — but two writers would fight. **Measured and ruled
   out:** the demo container page-flips continuously between three CMA buffers,
   so the panel would show one frame of each side in turn. Not even a
   diagnostic. See `step4-panel-takeover.md`.
3. **Neither Linux nor the A53 owns it: the M7 does, from the first
   instruction.** Torizon starts the M7 through remoteproc, the M7 adopts the
   running chain, and only then is the A53 kexec'd into its Zephyr image. The
   A53 image never touches the LCDIF at all — it renders into `fb_app` and
   bumps `produced`, nothing more.

**Route 3 is the one to build**, and it is what
`CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y` builds. It matches the AM62P design,
where the R5F owns the whole DSS and the A53 only hands over frames, and it is
the only one where an A53 crash provably cannot blank the panel. Whichever
route is used, Linux's DRM client has to stop flipping first; step 4 of the
boot order below is where that happens.

## Boot order

Route 3 in full, from a cold Torizon boot:

1. U-Boot's `cm_boot` runs `bootaux` on `/boot/m7fw.bin`, which primes the M7
   subsystem — clocks, MU, SRC, ATF. Without it the remoteproc kick to the M7
   fails with `-62` *(already provisioned)*.
2. Linux boots with `clk-imx8mp.mcore_booted=1` so its clock driver leaves the
   M7's clocks alone *(already provisioned)*.
3. `scripts/start.sh` loads the M7 firmware through remoteproc *(done)*.
   The M7 comes up, renders the safety layer, and — with no A53 frame and no
   heartbeat — shows the "application is gone" picture. That is the correct
   state, not a failure.
4. Linux's DRM client stops flipping — `docker pause` on the demo container is
   enough, and unlike unbinding the driver it leaves the LCDIF, the DSIM, the
   bridge and the backlight running — and the M7 adopts the LCDIF and starts
   flipping between its own two scan-out buffers *(done, and run on the board:
   `step4-panel-takeover.md`)*.
5. The A53 is kexec'd into its Zephyr image. It attaches to the frame ring,
   starts rendering with the Vivante GPU, and the safety layer turns
   transparent on the first frame that carries `app_alive = 1`. The M7's side
   of this is done — `src/app_frame.c`, `tests/app_frame` and the status
   block's `ring_*` fields — and `tools/frame_pub.c` publishes from Linux so
   it can be exercised before the A53 image exists.
   [`step5-frame-ring.md`](step5-frame-ring.md) is the runbook.
6. Steps 3 and 4 happen by themselves, at every boot, through the
   `mcui-route3.service` unit — because step 5's A53 image ends in a PSCI
   SYSTEM_RESET, which resets the SoC and takes the M7 down with it, so every
   run begins from a cold boot with no M7. One command installs it,
   `scripts/install_route3.sh`, and
   [`step6-a53-producer.md`](step6-a53-producer.md) is the runbook.

Step 5 can be repeated — that is what the recovery story is. Every time the
A53 goes away, `a53_alive` stops, the M7 notices within 1500 ms, and the panel
keeps a correct picture with no gap. Note which way round the M7 decides that:
the heartbeat outranks the frame, because a crashed A53 leaves a last frame in
the ring that is valid in every respect, and showing it for ever under a live
safety layer is exactly the failure this design exists to prevent.

## What has to be agreed with the A53 side

- **~~The panel is 1280x800; the shared design is 1024x600.~~ Settled: the
  design is the panel.** `include/cluster/ui_layout.h` is now written once, for
  the 1024x600 reference design, and every coordinate in it goes through
  `UI_PX()` / `UI_PY()` to reach the panel it is built for. There is one set of
  numbers, so the two panels cannot drift apart. `scripts/gen_layout_slint.py`
  compiles that header and emits `ui/<panel>/cluster-layout.slint`, the Slint
  global that BOTH designs import — `../fw/ui/safety.slint` here and the A53's
  rich design (`examples/slint/ui/cluster.slint` in the yakogl repository on
  the i.MX8MP, `supervisor/rich_ui/ui/` of this repository on the AM62P) —
  so the two sides are agreed by construction rather than by this document.
  The safety layer is no longer centred: `SAFETY_X`/`SAFETY_Y` are 0 and its
  window is the whole framebuffer (`src/display_m7.c`).
  `tests/ui_layers/run.sh` renders both layers on the host and fails if a pixel
  the rich design leaves for the safe core is not drawn by it.
  See `step8-1280x800.md`.
- **Format.** `fb_app` is XRGB8888 with the top byte ignored, the same word
  layout the LCDIF scans out and the same one `struct cluster_frame` already
  calls format `0x7`.
- **Who flushes.** The A53 flushes `fb_app` before bumping `produced`; the M7
  invalidates before reading. Neither may rely on the other's cache state.

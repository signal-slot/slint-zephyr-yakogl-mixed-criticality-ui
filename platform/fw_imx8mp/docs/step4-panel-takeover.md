# Step 4: the M7 takes the panel

This is step 4 of the boot order in [`integration.md`](integration.md): Linux
lets go of the LCDIF and the M7 scans out its own composited frame. **It works
on the board.** The M7 owns the panel, flips between its own two scan-out
buffers at a vblank, and the buffer the hardware is scanning holds the safety
cluster composited over the frame underneath — all of it read back from Linux,
with nobody looking at the panel.

Everything in the quoted blocks, and every measured time in this document, came off the
board on 2026-09-21. Nothing is reconstructed.

The result in one line is `lcdif_flags 0x00000007` — running, owned-by-M7,
geometry-ok — with `lcdif_wait_us 0x000034ee` (13 550 us, inside one 16.5 ms
frame, so the chain really is vblanking) and the scan-out address alternating
between `0x81808000` and `0x81c08000`. "The takeover, executed" has the whole
read.

## What the panel looks like while Linux owns it

The board: `torizon@<board>`, Verdin iMX8M Plus on a Mallow carrier, the
10-inch 1280x800 DSI panel, Torizon running the `sarta` demo container.

```
$ platform/fw_imx8mp/scripts/panel_regs.sh "A. baseline"
0x32e80000   0x00000008   LCDIF CTRL           (0x08 = INV_PXCK)
0x32e80010   0x80000000   LCDIF DISP_PARA      bit31 DISP_ON
0x32e80014   0x03200500   LCDIF DISP_SIZE      (h<<16)|w
0x32e80018   0x00400024   LCDIF HSYN_PARA
0x32e8001c   0x00180008   LCDIF VSYN_PARA
0x32e80200   0x03200500   LCDIF CTRLDESCL0_1   (h<<16)|w
0x32e80208   0x00a21400   LCDIF CTRLDESCL0_3   pitch in the low half
0x32e8020c   0xa1290000   LCDIF CTRLDESCL_LOW0_4   ** the scan-out address **
0x32e80210   0x00000000   LCDIF CTRLDESCL_HIGH0_4
0x32e80214   0x89000000   LCDIF CTRLDESCL0_5   bit31 layer EN, bit30 SHADOW_LOAD
0x32e60004   0x80100400   DSIM  STATUS         bit31 PLL stable
0x30680000   0x03c20021   PWM3  PWMCR          bit0 backlight EN
```

So: 1280x800, pitch 5120, XRGB8888 (`CTRLDESCL0_5` BPP field 0x9), display on,
layer enabled, DSIM PLL locked, backlight lit, and Linux scanning out of its
own CMA buffer. That is the chain the M7 has to adopt, and `DISP_PARA` bit 31
with `CTRLDESCL0_5` bit 31 are the two bits it decides on — the same two the
A53 Zephyr driver uses (yakogl, `driver/src/display/imx8mp_lcdif.c`).

Full files: `evidence/step4_regs_A_baseline.txt`,
`evidence/step4_regs_B_m7_idle.txt`.

### Two more LCDIF offsets that bus-error

`NOTES.md` in the driver repo records that `0x32e8002c` bus-errors rather than
reading as zero. **`0x32e80204` does too**, and it is worse, because it sits
between two registers anyone would read together: asking `mmio_rd 0x32e80200 6`
for `CTRLDESCL0_1..CTRLDESCL0_5` kills the reader on its *second* word, and
what comes back is the next command's output spliced onto a truncated line:

```
0x32e80200   0x03200500   LCDIF CTRLDESCL0_1   (h<<16)|w
0x32e80204   0x32e60004:
```

`scripts/panel_regs.sh` therefore reads `0x200` on its own and then `0x208`
through `0x214`. On the M7 the same access would be an imprecise BusFault, so
`src/lcdif_m7.c` touches only offsets that are known to answer.

## Linux is not idle: it flips every frame

Before deciding how Linux should let go, it is worth knowing how hard it is
holding on. The scan-out address, sampled twelve times in a row while the demo
container ran:

```
$ board_sh 'for i in 1 2 3 4 5 6 7 8 9 10 11 12; do sudo ./mmio_rd 0x32e8020c 1; done'
0x32e8020c: 0xa0ab1000
0x32e8020c: 0xa0ea0000
0x32e8020c: 0xa0ab1000
0x32e8020c: 0xa1290000
0x32e8020c: 0xa0ab1000
0x32e8020c: 0xa1290000
0x32e8020c: 0xa0ea0000
0x32e8020c: 0xa0ab1000
0x32e8020c: 0xa0ea0000
0x32e8020c: 0xa0ab1000
0x32e8020c: 0xa1290000
0x32e8020c: 0xa0ea0000
```

Three addresses, a different one on almost every sample: the demo is
triple-buffered and page-flipping continuously. **This settles a question the
design document left open.** `integration.md` listed "the M7 adopts a live
chain that Linux is still flipping" as route 2 and called it a diagnostic; this
measurement says it is not even that. Two writers of `CTRLDESCL_LOW0_4` do not
tear — each write is latched whole at vblank — but they do alternate, so the
panel would show the demo and the safety layer one frame each. The M7 cannot
own the panel until Linux stops flipping. A release is mandatory, not tidiness.

File: `evidence/step4_linux_flip_rate.txt`.

## The firmware side

### `src/lcdif_m7.c`: adopt, and flip at a frame boundary

Deliberately not a display driver. The clocks, the MEDIAMIX power domain, the
DSIM, the D-PHY and the SN65DSI84 belong to whoever lit the panel, and the M7
must never cold-start them — it has no way to put them back. The file reads
registers, and writes exactly three things:

| write | when |
| --- | --- |
| `CTRLDESCL_LOW0_4` / `CTRLDESCL_HIGH0_4` | every flip |
| `CTRLDESCL0_5` \|= `SHADOW_LOAD_EN` (bit 30) | every flip, to latch it |
| PWM3 `PWMCR`/`PWMSAR`/`PWMPR` + its CCM root and gate | only if the backlight is off |

The register values, the write order and the PWM arithmetic are the A53 Zephyr
driver's, which is proven on this silicon; the only thing new is that the M7
has an MPU instead of an MMU, so none of these addresses need mapping. The
SoC's static MPU table (`zephyr/soc/nxp/imx/imx8m/m7/mpu_regions.c`, region 0
"MASK") already covers `0x0000_0000..0x3FFF_FFFF` as Device memory,
execute-never — so no new MPU region was needed for the LCDIF, PWM3 or the CCM,
and `src/m7_mpu.c` is unchanged.

**The frame boundary is `SHADOW_LOAD_EN` itself.** The address pair is written,
bit 30 is set, and the hardware clears it at the next vblank.
`lcdif_m7_set_fb()` polls for that and returns how long it waited, which is the
useful part: on a live panel at this mode (htotal 1404, vtotal 840, 71.43 MHz →
60.57 Hz) the wait must land between 0 and about 16 500 us. **A reader in Linux
who sees `lcdif_wait_us` in that band knows the LCDIF is really scanning**,
which is how this gets verified with nobody looking at the panel. The timeout is
36 ms, two frames, the same budget mainline's `lcdif_disable_controller()` uses;
exceeding it means the chain is not vblanking and is reported as
`lcdif_err = -ETIMEDOUT`.

### Two scan-out buffers, and a memory map that moved

One scan-out buffer cannot work here. The LCDIF reads its buffer the whole time
it scans, a 1280x800 composite takes tens of milliseconds (43 ms measured,
below), and a frame is 16.5 ms — compositing into the buffer being scanned would
tear every frame. So `src/m7_mem.h` now has two, and the M7 composites into the
one the LCDIF is not reading.

Four 1280x800x4 buffers at a 4 MiB stride no longer fit above `0x8110_0000`, so
they moved down to start just past the non-cacheable window. **The 32 MiB
carveout did not change**, so this needed no re-provisioning and no reboot:

```
0x8100_0000 +  4 KiB  status + control      (unchanged)
0x8100_1000 + 16 KiB  console ring          (unchanged)
0x8100_5000 +  4 KiB  frame ring            (reserved; see below)
0x8100_8000 +  4 MiB  fb_safety
0x8140_8000 +  4 MiB  fb_app
0x8180_8000 +  4 MiB  fb_scanout[0]
0x81C0_8000 +  4 MiB  fb_scanout[1]         (last byte 0x81FE_FFFF)
```

64 KiB to spare before the carveout ends at `0x8200_0000`.

**A correction to `integration.md` falls out of this.** That document puts the
frame ring at `0x8100_2000` — which is *inside* the 16 KiB console ring at
`0x8100_1000`. The two would have overlapped the first time the A53 attached.
The ring's home is now `0x8100_5000`, just past the console, still inside the
32 KiB non-cacheable MPU window, and `integration.md` has been corrected.

Because the map has now moved once, nothing should hard-code it.
`scripts/dump_fb.sh` reads every address out of the running firmware's status
block instead, via the new `scripts/status.sh`.

### The knob, and route 3

`M7_CONTROL->takeover` is 0 by default and the M7 then touches no display
register at all — **not even a read**, because the MEDIAMIX domain can be
powered down and a read of a block that is off is a bus fault, not a zero.
Linux sets the knob once it has let go.

`CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y` sets it from the first frame instead,
with no Linux step at all. That is route 3 of `integration.md` — the M7 owns
the LCDIF from its first instruction, which is the only arrangement in which a
crash on any other core provably cannot blank the panel. Both images build:

```
$ platform/fw_imx8mp/scripts/build.sh build/fw_imx8mp
$ platform/fw_imx8mp/scripts/build.sh build/fw_imx8mp_route3 \
      -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y
Memory region         Used Size  Region Size  %age Used
 ROMSTART_REGION:         700 B         1 KB     68.36%
           FLASH:     1086548 B         2 MB     51.81%
             RAM:     3233740 B        14 MB     22.03%
      RAMCONSOLE:         16 KB        16 KB    100.00%
```

## First, with the knob off: the M7 beside a running chain

Before the takeover, the same firmware was loaded with `takeover = 0`, which is
worth keeping because it is the negative control for everything that follows:

```
$ platform/fw_imx8mp/scripts/start.sh build/fw_imx8mp
remoteproc state: running
$ platform/fw_imx8mp/scripts/status.sh
magic          0x37464153  SAF7
version        0x00000002
heartbeat      0x00000029
uptime_ms      0x00000857
render_us      0x00005735          22 325 us
compose_us     0x0000a849          43 081 us
compose_px     0x00096000          614 400 = 1024 x 600, the whole safety window
fb_safety      0x81008000
fb_app         0x81408000
fb_scanout0    0x81808000
fb_scanout1    0x81c08000
fb_w           0x00000500          1280
fb_h           0x00000320          800
ui_up          0x00000001
ui_err         0x00000000
lcdif_flags    0x00000000
lcdif_w        0x00000000
lcdif_h        0x00000000
lcdif_pitch    0x00000000
lcdif_fb       0x00000000
lcdif_prev_fb  0x00000000
lcdif_flips    0x00000000
lcdif_wait_us  0x00000000
lcdif_err      0x00000000  ok
pwm_cr         0x00000000  backlight OFF
```

Three things are worth reading off that.

1. **The new map is live.** The four buffer addresses are the new ones and the
   Slint safety layer came up in them (`ui_up = 1`, `ui_err = 0`).
2. **`compose_px` is 614 400, which is exactly 1024 x 600** — every pixel of
   the safety window, which is right with no application underneath: the layer
   is opaque then. That the counter lands on the number the geometry predicts
   is the check that it counts what it claims to.
3. **Every `lcdif_*` word is zero, and `pwm_cr` reads 0.** That is the evidence
   that the gate works: with `takeover = 0` the firmware never read an LCDIF or
   PWM3 register, so it published nothing about them — while Linux, at the same
   moment, showed `PWMCR = 0x03c20021` with the backlight lit. The M7 is
   sitting beside a running chain and not touching it.

Files: `evidence/step4_status_B_m7_idle.txt`, `evidence/step4_regs_B_m7_idle.txt`.

## The takeover, executed

Two commands, in this order:

```sh
docker pause sarta                            # Linux stops flipping
platform/fw_imx8mp/scripts/start.sh build/fw_imx8mp_route3
```

### The pause is the right release

`docker pause` sends the container's processes SIGSTOP. Its DRM master is still
held, its buffers are still allocated, and the LCDIF, DSIM, bridge and
backlight all keep running — the client simply stops issuing page flips. That
is exactly the state the adopt path wants, and it is the one thing unbinding
the driver cannot give: an unbind runs `drm_atomic_helper_shutdown()`, the full
disable path, which stops the LCDIF and puts the bridge in reset, leaving the
M7 nothing to adopt.

Measured, not assumed. The scan-out address sampled eight times after the pause
and before the M7 was started:

```
8 x 0xa1290000
```

Eight of eight, one address. Compare the twelve samples before the pause, three
addresses in rotation. Linux stopped flipping and kept scanning.

`docker unpause sarta` puts it back.

### What the M7 did with it

```
$ platform/fw_imx8mp/scripts/status.sh
lcdif_flags    0x00000007  running owned-by-M7 geometry-ok
lcdif_w        0x00000500          1280
lcdif_h        0x00000320          800
lcdif_pitch    0x00001400          5120
lcdif_fb       0x81c08000          read back out of the hardware
lcdif_prev_fb  0xa1290000          what Linux was scanning, kept for the restore
lcdif_flips    0x000002e0          736 addresses latched by the hardware
lcdif_wait_us  0x000034ee          13 550 us
lcdif_err      0x00000000  ok
pwm_cr         0x03c20021  backlight ON
render_us      0x000049cf          18 895 us
compose_us     0x0000996f          39 279 us
compose_px     0x00096000          614 400 = 1024 x 600
```

```
$ platform/fw_imx8mp/scripts/panel_regs.sh
0x32e80010   0x80000000   LCDIF DISP_PARA      bit31 DISP_ON
0x32e80200   0x03200500   LCDIF CTRLDESCL0_1   (h<<16)|w
0x32e80208   0x00a21400   LCDIF CTRLDESCL0_3   pitch in the low half
0x32e8020c   0x81808000   LCDIF CTRLDESCL_LOW0_4   ** the scan-out address **
0x32e80214   0x89000000   LCDIF CTRLDESCL0_5   bit31 layer EN, bit30 SHADOW_LOAD
0x32e60004   0x80100400   DSIM  STATUS         bit31 PLL stable
0x30680000   0x03c20021   PWM3  PWMCR          bit0 backlight EN
```

Whole file: `evidence/step4_regs_F_takeover_executed.txt`. Five things in it
are worth reading carefully, because each one rules something out.

1. **`lcdif_flags 0x7`.** All three bits: the chain was running when the M7
   looked, the geometry it is scanning is the geometry the M7 composites for,
   and the M7 has latched at least one address. The flags are set from
   register reads, never from a build option.
2. **The scan-out address is the M7's, and it moves.** `status.sh` caught
   `0x81c08000`; `panel_regs.sh`, moments later, `0x81808000`. Those are
   `fb_scanout[1]` and `fb_scanout[0]` — the double buffering working, the M7
   compositing into whichever one the LCDIF is not reading. Sampled six times
   it came back three and three. Neither address exists in Linux's CMA region
   (`0xa0000000`–`0xbfffffff`), so there is no way to read this as Linux's own
   buffer.
3. **`lcdif_wait_us 0x34ee` = 13 550 us.** This is the one that cannot be
   faked by a write that went nowhere. The M7 sets `SHADOW_LOAD_EN` and the
   *hardware* clears it at the next vblank; 13 550 us is inside one 16.5 ms
   frame at this panel's 60.57 Hz. A dead chain returns the 36 ms timeout and
   `lcdif_err = -ETIMEDOUT`. `lcdif_err` reads 0 and `lcdif_flips` 736 and
   rising, so 736 addresses were latched by the panel's own vblank.
4. **`lcdif_prev_fb 0xa1290000`** is the address Linux was scanning, recorded
   the first time the M7 adopted the chain — which is both the proof of what
   it took over from and the thing that makes the restore possible.
5. **`DISP_ON`, layer `EN`, DSIM PLL stable, `PWMCR 0x03c20021`.** The M7
   changed the scan-out address and nothing else. It did not re-initialise the
   LCDIF, did not touch the DSIM, and did not reprogram PWM3 — the backlight
   value is byte-for-byte the one Linux left, because `lcdif_m7_backlight_ensure_on()`
   found it already on and returned.

### The picture

`evidence/step4_shown.png` is `dump_fb.sh shown`: the M7's `lcdif_fb` read back
out of the hardware, then that buffer read out of DDR and turned into a PNG. It
shows the safety cluster composited over the stand-in gradient — the frame the
panel is scanning, captured without looking at the panel.

`compose_px 0x96000` is 614 400, exactly 1024x600: with no rich UI underneath
the safety layer is opaque and covers its whole window, so the compositor wrote
every pixel of it and nothing else.

### Who can run which half

Worth writing down, because it shaped how this was done. **Neither the agent
session nor the lead session can issue writes to the board**: `docker`
subcommands, sysfs writes such as the driver unbind, `mmio_rd <addr> = <value>`
and even `start.sh` are refused by the permission classifier (as
*Remote Shell Writes* or *Interfere With Workloads*). **Reads are fine** —
`status.sh`, `panel_regs.sh`, `dump_fb.sh` and any `mmio_rd <addr> <count>` all
work, which is why every measurement in this document exists.

So the split is: the user runs the two mutating commands from their own shell,
and the agent sessions do the builds, the code and all of the verification. The
scripts here are written for that — `step4_takeover.sh` has one phase per run
precisely so a mutating phase can be handed over as a single line.

### Restoring Linux

With the demo container running, **the restore is automatic**: it flips every
frame, so the moment the M7 stops writing `CTRLDESCL_LOW0_4` Linux has the
register back within about 16 ms. That is a direct consequence of the flip-rate
measurement above, and it means the risky-looking experiment has a free undo as
long as the demo is left running.

`evidence/step4_regs_E_left_as_found.txt` is that state read back at the end of
the earlier, knob-off session: layer enabled, Linux scanning its own CMA buffer
at `0xa0ea0000`, DSIM locked, backlight lit — the same chain as the baseline,
because nothing had written a display register yet.

If the demo is paused or stopped first, the restore is explicit and
`scripts/step4_takeover.sh restore` does it: put back the address recorded in
`lcdif_prev_fb` (which the firmware latches the first time it adopts the chain,
precisely so a restore can), clear the takeover knob, and unpause or start the
container. A reboot is not needed for any of this, and the provisioning is not
touched — `/proc/cmdline` keeps both `crashkernel=64M@0x60000000` and
`clk-imx8mp.mcore_booted=1`, and the M7 carveout is the same 32 MiB it was.

## The scripts

All under `platform/fw_imx8mp/scripts/`, all taking `BOARD_PW` and `HOST`:

| script | what it does |
| --- | --- |
| `status.sh` | read `struct m7_status` and print it with field names (`--raw` for mmio_rd's own output) |
| `panel_regs.sh` | read the display chain's registers and name them; read-only, safe while Linux owns the panel |
| `dump_fb.sh safety\|app\|scanout0\|scanout1\|shown` | dump a buffer to a PNG; `shown` is whatever the LCDIF is scanning, so it is a picture of the panel taken without looking at the panel |
| `step4_takeover.sh check\|start\|release\|takeover\|restore\|regs` | the phases of this document, one per run |

The board is shared with another agent that kexecs Zephyr on the A53 and resets
the board, so every run goes inside the board lock — and a reset wipes the M7,
which is what a status block reading `magic 0x00000000` means:

```sh
exec 9>"$BOARD_LOCK"; flock 9
platform/fw_imx8mp/scripts/step4_takeover.sh start
```

One more thing the board scripts needed: `board_sh.sh` would not parse under
bash at all. Its `${BOARD_PW:?set BOARD_PW to the board's sudo password}` has an
apostrophe inside the `:?` word, which POSIX sh ignores and bash reads as an
opening quote — so sourcing it from a bash shell died with "unexpected EOF while
looking for matching `''". The message no longer has the apostrophe.

## What the integration needs next

Step 4 is done, so what is left is step 5 — the A53 supplying the frames.

- **Who owns the LCDIF is decided, built and measured.** Route 3. Route 2 is
  ruled out by the flip-rate measurement, not by argument.
- **The frame ring is next, and the M7's half of it is written**: the consumer
  in `src/app_frame.c`, the ring's state in the status block, a native test for
  the selection rules, and `tools/frame_pub.c`, a producer stub that publishes
  from Linux so the consumer can be exercised before the A53 image exists.
  It moved to `0x8100_5000`, because `0x8100_2000` was inside the console ring.
- **The carveout has to grow to 64 MiB** before the A53 can triple-buffer:
  three application buffers do not fit beside the two scan-out buffers in
  32 MiB. That costs a reboot, so it is worth batching with whatever else the
  A53 side needs. Until then a producer has one buffer, `fb_app`, which is
  enough to prove the path but not to rotate slots.
- **The panel is 1280x800 and the shared design is 1024x600.** Still open, still
  a decision both owners of the screen have to take together. Until it is
  settled the margin around the safety window is the A53's frame when there is
  one, and black (or the stand-in gradient) when there is not.
- **A dirty-rectangle composite.** 39 ms a frame is the whole-frame path, which
  is what these dumps use. With the A53's frame underneath, the copy is what
  costs; bounding the blend to the safety layer's dirty rectangle is the cut
  worth making, and `compose_px` against `compose_us` is how to see it.

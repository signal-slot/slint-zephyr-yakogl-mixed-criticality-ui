# Step 5: the M7 takes frames from the frame ring

Step 4 gave the M7 the panel ([`step4-panel-takeover.md`](step4-panel-takeover.md)).
This is the other half of [`integration.md`](integration.md): somebody hands it
a picture to put under the safety layer.

**Status: written, built and unit-tested; not yet run on the board.** The
producer it is designed for — a Zephyr image on the A53 — does not exist yet,
so `tools/frame_pub.c` stands in for it from Linux. The board run needs
commands the agent sessions cannot issue (see "Who can run which half").

## What the M7 does now, per render tick

1. `app_frame_select()` looks at the ring at `0x8100_5000` and returns a
   verdict.
2. With a frame: invalidate the A53's buffer, render the safety layer with the
   frame's own `app_alive`, composite the layer over that buffer into the free
   scan-out buffer, flush, flip, and report `consumed` then `shown` back into
   the ring.
3. Without one: paint the stand-in (or black) under the safety layer, which is
   then opaque over its own 1024x600 window, and flip that.

The switch between the two is the whole feature, and it has to be right in both
directions: a rich UI that is running must not be hidden, and a rich UI that
has died must not be left on screen.

## What the consumer refuses, and why

`src/app_frame.c` is the M7's judgement about a producer it does not trust. The
A53 may have crashed halfway through writing the ring, may be publishing a
descriptor left over from before it crashed, or may simply have got its
geometry wrong. The rules:

| verdict | when | what the panel shows |
| --- | --- | --- |
| `no ring` | no producer has ever attached | the safety layer over the stand-in |
| `no frame` | attached, nothing published yet | the same |
| `A53 gone` | attached, heartbeat stopped for 1500 ms | the same — **the frame is still there and still valid; it is not used** |
| `torn` | the slot changed under us | the previous picture, for one tick |
| `bad geometry` | not 1280x800 XRGB8888 at stride 5120 | the stand-in |
| `bad address` | outside the memory an application may name | the stand-in |
| `ok` | use it | the safety layer over the A53's frame |

Two of those are worth spelling out.

**The heartbeat outranks a perfectly good frame.** A crashed A53 leaves its
last frame in the ring looking valid in every respect. Checking the frame and
not the heartbeat would leave that frame on the panel for ever, under a live
safety layer — a frozen application that looks exactly like a running one,
which is the picture this whole split exists to prevent.

**`bad address` is the rule that keeps a crash from becoming a worse crash.**
An application frame may live only between `fb_app` and the end of the
carveout, and not overlapping either scan-out buffer. The lower bound keeps the
A53 out of the M7's code, stacks, heap, status block, console ring, the frame
ring itself and the safety overlay. The hole in the middle is the sharp one: if
the A53 could name a scan-out buffer, the M7 would blend a frame on top of
itself and hand the result back to the panel, and every frame after that would
compound it.

Today that window is exactly `fb_app`'s 4 MiB, because that is all a 32 MiB
carveout has left. `tests/app_frame` asserts that as a fact about the map, so
growing the carveout is a deliberate act and not something discovered on a
board.

## The unit test

`tests/app_frame`, on `native_sim`, 16 cases:

```
$ west twister -T tests -s mcui.app_frame -p native_sim
1 of 1 executed test configurations passed (100.00%)
16 of 16 executed test cases passed (100.00%)
```

It compiles `platform/fw_imx8mp/src/app_frame.c` straight out of the firmware
rather than copying it — that file was written with no Zephyr, no MMIO and no
cache maintenance in it for exactly this reason, and a test of a copy tests the
copy.

It exists because this code is mostly rejection rules, and rejection rules are
what a board never exercises: a healthy A53 never trips one. So the test walks
the boundaries — one word below `fb_app`, the last frame that fits below the
first scan-out buffer, a frame straddling the start of it, a `height * stride`
that would wrap 32 bits, a torn slot forged by hand, seven frames published
against one consumer tick, and the heartbeat at 1499 ms and at 1500 ms.

`tests/frame_ring` (8 cases) still covers the protocol the two cores share. The
two suites split along the same line as the code does: the shared header's
promises there, the consumer's judgement here.

## Running it on the board

`tools/frame_pub.c` publishes through the **same header** the A53 will use —
not a simulation of the protocol, the protocol, compiled for another core. If
the two sides ever disagree about the layout they will disagree here first, on
a board, with something to point at.

```sh
# host: cross-build (static aarch64) and copy to the board
platform/fw_imx8mp/scripts/build_frame_pub.sh

# board: the M7 must be running first, with the panel
platform/fw_imx8mp/scripts/start.sh build/fw_imx8mp_route3
sudo ./frame_pub -n 200            # 10 fps, app_alive 1

# host, read-only, while it runs
platform/fw_imx8mp/scripts/status.sh
platform/fw_imx8mp/scripts/dump_fb.sh shown out/shown.png
```

`frame_pub` refuses to write anything until it has read the firmware's status
block and confirmed the map: `magic` is `SAF7`, the status version is 3 or
later, and `ring_addr` and `fb_app` are the addresses this build was compiled
for. The map has moved once already, and publishing into the wrong page would
mean writing over the M7's console, or its stack.

Its test pattern is deliberately unlike the M7's own stand-in gradient — wide
colour bands that step one band per frame, plus a 64x64 marker at (16,16),
outside the centred 1024x600 safety window. So a dump of the scanned buffer
says which side painted it without anyone counting pixels.

### What to look for

In `status.sh`:

```
ring_addr      0x81005000
ring_flags     0x00000007  attached A53-alive frame
ring_verdict   0x00000006  ok
ring_produced  <rising>
ring_seq       <rising, tracking ring_produced>
ring_pa        0x81408000
ring_taken     <rising>
ring_rejected  0x00000000
ring_shown     <one or two behind ring_seq>
```

`ring_shown` lagging `ring_seq` by a frame is correct, not a fault: the M7
reports a frame as shown only after the LCDIF has *latched* it at a vblank,
because that number is what paces the A53's own triple buffering. Saying it a
frame early would invite the A53 to draw over what the panel is scanning.

And in `dump_fb.sh shown`: the safety cluster over the colour bands, with the
marker block visible in the corner.

### The four negative runs, which are the point

| command | expected |
| --- | --- |
| `sudo ./frame_pub -b` | heartbeat only: `ring_verdict` = `no-frame`, the M7 keeps its own picture |
| `sudo ./frame_pub -B` | beats once, then stops: `ok` for 1500 ms, then `A53-gone`, and the stand-in comes back |
| `sudo ./frame_pub -x 0x81808000` | names a scan-out buffer: `bad-address`, `ring_rejected` rising, `ring_taken` at 0 |
| `sudo ./frame_pub -a 0` | frames with `app_alive = 0`: taken, but the safety layer paints its own background over its window |

The `-B` run is the one worth watching most: it is an A53 crash, and what it
must produce is the safety layer taking the screen back within 1500 ms, with no
gap and no frozen application left behind.

### Who can run which half

The same arrangement as step 4, and for the same reason: the agent sessions
cannot issue board writes — `start.sh`, `scp`, `docker` and
`mmio_rd <addr> = <value>` are all refused by the permission classifier — while
every read works. So the user runs `build_frame_pub.sh` (it scp's) and the
`frame_pub` invocations, and the agent sessions do the builds, the code and all
of the verification. `build_frame_pub.sh --no-copy` builds without touching the
board, which is what was done here:

```
$ platform/fw_imx8mp/scripts/build_frame_pub.sh --no-copy
### aarch64-linux-gnu-gcc -> build/frame_pub
build/frame_pub: ELF 64-bit LSB executable, ARM aarch64, version 1 (SYSV),
statically linked, for GNU/Linux 3.7.0
```

Static on purpose: Torizon OS is a minimal image, and a stand-in tool must not
depend on whatever libc happens to be in it.

## What is left

- **The A53 image.** `frame_pub` is a stand-in with one buffer, so it cannot
  rotate slots. Rotation is covered by the native test, which walks the ring
  twice; the board run only proves the path.
- **The carveout grows to 64 MiB.** Three application buffers do not fit beside
  two scan-out buffers in 32 MiB — `tests/app_frame` asserts it. That costs a
  reboot, so it is worth batching with whatever else the A53 side needs.
- **`standin` becomes 0 in a shipped system.** It defaults to 1, the moving
  gradient, because that is what makes the stand-alone demo legible and what
  the evidence dumps compare against. A real system wants black: when the A53
  is gone, the screen around the safety window must not keep showing something
  that looks like a running application.
- **1280x800 against a 1024x600 design.** Unchanged from
  [`integration.md`](integration.md), and still a decision both owners of the
  screen have to take together.

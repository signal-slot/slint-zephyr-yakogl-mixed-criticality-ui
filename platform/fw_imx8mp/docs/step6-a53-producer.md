# Step 6: the A53 publishes, and the board gets there by itself at every boot

Step 4 gave the M7 the panel ([`step4-panel-takeover.md`](step4-panel-takeover.md)).
Step 5 taught it to take frames from the ring, with `tools/frame_pub.c`
standing in for the producer ([`step5-frame-ring.md`](step5-frame-ring.md)).
This is the last piece of [`integration.md`](integration.md)'s boot order: the
real producer, a Zephyr image on the A53 that renders the rich cluster on the
Vivante GPU, and the boot orchestration that has to exist before it can run at
all.

## The one command

```sh
cd <this repository>
BOARD_PW=<sudo password> platform/fw_imx8mp/scripts/install_route3.sh
```

That is the whole privileged part. Add `--dry-run` first to see every remote
command without running any of them.

Everything after it — build the A53 image, kexec it, time the return, read the
M7's status block — needs no rights on the board, which is the point: the
recurring test loop has to be something the working sessions can run, and board
writes are refused to them.

| | |
| --- | --- |
| `install_route3.sh` | install, or re-install after a firmware rebuild |
| `install_route3.sh --check` | read the board back; changes nothing |
| `install_route3.sh --dry-run` | print every remote command; changes nothing |
| `install_route3.sh --uninstall` | remove the unit, stop the M7, give Linux the panel and the demo back |

## Why this has to happen at every boot

The A53 run ends in a **PSCI SYSTEM_RESET**. That resets the SoC, and the
Cortex-M7 goes down with it — the M7 is a core of the same chip, not a separate
device, and nothing in the reset path is selective. So every run starts from a
cold Torizon boot with no M7 running, and the M7 has to be back, with the
panel, before the next kexec.

A one-time setup script therefore cannot work. What is installed instead is a
systemd unit, `mcui-route3.service`, that runs `route3_boot.sh` at every
boot. That also keeps the loop inside what the working sessions may do: they
kexec and they read, and they never need a privileged write.

## What the boot script does, and why in that order

`scripts/route3_boot.sh`, four steps:

1. **Wait until Linux is really scanning out.** DISP_PARA bit 31 set *and* a
   scan-out address that is DDR and is not inside the M7's carveout. The M7
   **adopts** a running LCDIF; it has no code to bring the panel, the DSIM, the
   bridge and the backlight up from cold. Starting it against a dark chain
   would leave a dark panel with no way to tell why.
2. **`docker pause` the demo container.** Never `docker stop`. Pausing stops
   the DRM client flipping while leaving the chain running and the DRM master
   held; stopping runs the full DRM disable path and takes down exactly the
   chain step 1 waited for.
3. **Start the M7 through remoteproc.** `stop` first, because U-Boot's
   `bootaux` prime leaves the M7 running the prime firmware, which `imx_rproc`
   reports as `detached` rather than `offline` and will not start from. The
   image is built with `CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y`, so it adopts the
   live LCDIF by itself and needs no further write.
4. **Read back and say so.** `SAF7` at `0x8100_0000`, and the `OWNED` bit in
   `lcdif_flags`. One `READY` or `FAILED` line, with the state that produced
   it, into `/home/torizon/mcui/route3_boot.log` — a plain file, mode 644,
   because the sessions that read it over ssh cannot read the journal.

Re-running it when the M7 already owns the panel changes nothing and says so.

### The failure that had to be designed for

If step 2 pauses the demo and step 3 then fails, that pause was the last thing
anyone did to the panel: it stays frozen on the demo's final frame, with
nothing driving it, until the next reset. So a failure after the pause gives
the demo back — **but only when the M7 never came up at all.**

That qualification is the whole of it. An M7 that is running and has merely not
flipped yet may flip at any moment, and unpausing into that puts Linux's DRM
client and the M7 on the same scan-out address, which is the arrangement
`integration.md` measured and ruled out. A frozen panel with one writer can be
recovered. Two writers is the failure this split exists to prevent.

## How it was checked without touching the board

`route3_boot.sh` runs on the board, as root, at boot — and the sessions that
wrote it may not put a file on the board, so there was no way to try it there
before the user installs it. It was tried here instead:

```
$ tests/route3_boot/run.sh
route3_boot.sh, under /bin/sh
1. the ordinary boot
...
38 passed, 0 failed
```

A fake `mmio_rd`, a fake `docker` and a fake remoteproc directory, over ten
scenarios: the ordinary boot, a demo that starts scanning out late, one that
never does, a container already paused, no container at all, an M7 that never
comes up, remoteproc refusing the start, an M7 that runs without flipping, a
re-run once it owns the panel, and a board with no `mmio_rd`.

The stubs model the board's **ordering**, not just its interfaces: the fake
status block answers `SAF7` only once `start` has been written to the fake
remoteproc state, and reports the M7's own scan-out address once it owns the
panel. A fake that answered on signature alone would let the one real mistake
through.

Because a suite that passes first time is worth doubting, it was checked
against three mutants of the script: `pause` turned into `stop`, the
already-owns-the-panel early exit removed, and the firmware left unnamed. Each
is caught by the assertion meant to catch it, and by no others.

`install_route3.sh` runs that suite itself before it touches the board, and
refuses a firmware built without `CONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y` — an
image that starts and never takes the panel would otherwise be discovered
minutes later, as a number, with nothing to point at.

shellcheck is not installed on this host, so `sh -n` and the stub run stand in
for it.

### And read back off the real board

Read on 2026-09-21 at 22:47, before anything was installed:

```
0x32e80010: 0x80000000      DISP_PARA, bit 31 set: the panel is on
0x32e8020c: 0xa0ab1000      the scan-out address
0x81000000: 0x00000000      no SAF7: the M7 is not running
0x8100004c: 0x00000000      lcdif_flags: nothing owns the panel but Linux
```

`0xa0ab1000` is in DDR, inside CMA (`CmaTotal: 524288 kB`), and outside the M7
carveout at `0x8000_0000`–`0x8200_0000` — which is exactly the condition step 1
tests, now confirmed against a real value rather than a guessed range.

`/bin/sh` on this board is bash, so the script's `$(( 0x80000000 ))` self-check
passes. Its awk is GNU 5.3.0, so `strtonum` would in fact have worked; the
script avoids awk for arithmetic anyway, since that costs nothing and a busybox
image would have broken it silently.

## Reading a run

Nobody can look at the panel, and Linux is gone from the kexec until the reset
at the end, so the only thing that comes back from a run is **how long the
board takes to return**. `samples/zephyr/gc_slint/README.md`, "Reading a
route-3 run", has the code table. Two things are worth repeating here.

**The table is the design, not necessarily the behaviour.** Every code relied
on below was checked against `main.c` rather than the table — and the first one
checked was wrong. `README.md` said a board with no M7 returns hold code 18,
the attach band's "no M7 firmware". It did not: `main.c` returned
`fail(3, ...)` from the setup path and never reached the encoder, so all seven
attach reasons came home as the same GL-space code 3, meaning only "setup
stopped at step 3". Fixed in the driver repository at `7b1189e`, and the
README's claim is true for the first time.

**A hold cannot be read without the boot constant.** The return time is

```
kernel started N s after the jump  =  the Zephyr run + the coded hold + BASE
```

where `BASE` is how long the SoC takes to get from the reset back to a running
kernel. It is a board constant, and it cannot be derived from a single run: the
codes step 6 s apart, so any `BASE` shifted by a multiple of 6 gives a
different, equally well-formed reading.

So it is measured once, from a run whose code is known in advance. A board with
no M7 running is exactly that run — attach must fail with "no firmware", code
18, hold `85 + 6*18 = 193` s:

```sh
<driver repo>/build/run_gc_slint_ring.sh --calibrate
```

It refuses to save a `BASE` outside 0..90 s, and prints what the run could have
been instead, so a calibration against a wrong expectation fails loudly rather
than poisoning every later reading.

After that, every run is a subtraction, and the runner does it:

```sh
<driver repo>/build/run_gc_slint_ring.sh
```

It also refuses to jump at all unless the M7 is up and owns the panel, since
otherwise the run spends three minutes coming back only to say so.

The image is about 99 MiB, which does not fit the `crashkernel=64M@0x60000000`
reservation, so it cannot use the loader's `--crash` route, and roughly one run
in three does not jump. Rerun it; that is not a fault.

### The M7's status block cannot be read after a run

It is worth being explicit, because it is the obvious thing to reach for and it
does not work. The run ends in a SoC reset, so by the time Linux is back the M7
has been down and restarted by the boot unit, and `ring_seq`, `ring_shown` and
`ring_verdict` belong to the new instance. They say nothing about the run.

`status.sh` is still the right tool *while* a producer is running from Linux
(`step5-frame-ring.md`), and for checking the board's state before a kexec. It
is not evidence about a kexec run. The encoded hold is the only evidence such a
run leaves behind, which is why the encoding was worth fixing.

## The frame rate, and why it is a second run

A run carries home exactly one number, so the rate and the M7's verdict cannot
both come back from one kexec. `CONFIG_GC_SLINT_RING_REPORT_FPS=y`
(`prj_fps.conf`, or `run_gc_slint_ring.sh --fps`) makes a **passing** run
report frames published per second instead.

It gets a code space of its own: `78 + 6 * (fps - 20)` seconds, one code per
fps from 20 to 60, so 78 s means "20 or fewer" and 318 s means "60 or more".
78 is 0 mod 6, where the verdict base 85 is 1 and the failure base 70 is 4, so
with a 6 s step an fps report can never be read as either of the others. The
AM62P managed 58, which is 306 s.

Measured from the first publish to the last, not over the whole run: the run
includes bringing the GPU up and building the Slint component, seconds in which
nothing is rendered, and averaging those in would understate the rate the panel
actually sees. `prj_fps.conf` also pushes the failover past the end of the run,
so every frame in the window was published the same way.

A run that does **not** pass still reports the verdict. "We rendered 60 frames
a second and the M7 showed none of them" is not a frame rate; it is a failure
with a number attached, and reporting the number would hide it.

**What the number can and cannot answer.** The producer waits for `shown`
before reusing a buffer, and `shown` advances only when the LCDIF latches a
flip — so our publish rate is capped by the panel. The report therefore
measures `min(render rate, panel rate)`. Below the panel's rate it is the
A53's own speed, which is the interesting number; at or above it, it saturates
at the panel and reads "60 or more". So it answers "does the A53 keep up with
60?" and not "how fast could the A53 go?".

The wait counters are what separate those two regimes, which is the other
reason they are reported. Panel-limited looks like many waits, none timing
out: the core is ready early and spends the difference waiting for a buffer.
Render-limited looks like few waits: the buffer is always free by the time we
want it. A run that reports 60 with almost no waiting is faster than the panel
by some margin this channel cannot see; a run that reports 60 having waited on
most frames is keeping up and no more.

**And it is the panel's rate, not half of it.** The M7 does at most one
composite per published frame and flips only when the A53 publishes, so the
rate this number reports is the rate the screen runs at: publish at 60 and the
panel is at 60, publish at 10 and the safety layer advances at 10 too. Past
`CLUSTER_FRAME_RING_TIMEOUT_MS` the ring declares the A53 gone and the M7 takes
the whole screen back at its own rate. So there is no second measurement to
take on the M7's side, and no question of the two disagreeing.

## The release rule

The M7 composites its safety layer **into** the newest complete frame and flips
that buffer — the safety pixels never pass through the A53, which is the
freedom from interference the whole split is for. The cost lands on the
producer: a published buffer is not ours again the moment the M7 has read it,
because it goes on scanning out until a later frame replaces it on the panel.

So the buffer holding sequence *S* is free when, and only when, `shown` has
moved **past** *S*. `mcui_ring_a53_next_buffer()` now waits for that, bounded
at 200 ms — it runs inside the render loop and the watchdog supervisor is
watching that loop, so it gives up, counts it, and takes the buffer anyway. A
torn frame is a worse picture; a hung render loop is a dead one.
`mcui_ring_a53_waits()` reports how often it waited, for how long, and how
many waits timed out.

`tests/frame_ring` states the rule from both ends, and states why the ring
geometry alone cannot replace it: three slots are enough only while the
consumer keeps up, and a consumer that falls behind walks the producer straight
onto the buffer being scanned out. The test drives a panel two frames behind
and asserts that a producer ignoring `shown` does collide.

**With one buffer the rule cannot be honoured at all** — the single buffer is
always the one in use — so the wait is skipped there. That is why one buffer is
not the configuration to ship, and why the carveout had to grow. It has:
`CONFIG_GC_COMMON_MCUI_RING_BUFFERS=3` is now the setting, and with the M7
blending in place, one buffer is not merely weaker but wrong — the GPU would be
drawing into the frame the M7 is blending into and the panel is scanning.

There is deliberately only **one** release rule. An earlier M7-side design
carried a `held` bitmask as well; it was dropped because "`shown` has moved past
*S*" already covers both the buffer being composited and the one the LCDIF is
still scanning, "past" being strict. Two rules for one thing is how two cores
come to disagree. And because the M7 sets `shown` only when a flip actually
latches, the producer waits on the hardware rather than on an intention.

One more obligation the in-place composite creates:
`cluster_frame_ring_consumer_writes()` returns true, and a published buffer comes
back with the safety layer blended into it. So a producer must never treat a
buffer as still holding what it last drew there — no partial redraw, ever, for
this ring. `gc_slint` draws every frame in full, and must keep doing so.

And the wait cannot be allowed to become a deadlock. `shown` only moves when a
flip latches, so a flip that silently does not latch would leave the producer
waiting for a sequence that never arrives. Two things stop that: the M7 retries
a flip that did not latch, and the producer's own wait is bounded at 200 ms and
takes the buffer anyway, counting it. Neither alone would be enough — the retry
fixes the cause, the bound survives the case nobody thought of.

### The two cores have to be built together

`CLUSTER_FRAME_RING_VERSION` is 2 as of the `consumer_writes` field, and it is
bumped whenever the layout grows, so a mismatched pair refuses rather than
misreading each other. That is worth having, but it is a poor first line of
defence: "refuses" arrives as a hold code several minutes into a board run,
which is an expensive way to discover that one file was older than another. And
`m7_mem.h` carries no version at all — the addresses in it can move with
nothing to catch it.

So `install_route3.sh` compares build dates before it copies anything, and
refuses when either header is newer than the M7 ELF. The version is the second
line, not the first.

## Growing the carveout to 64 MiB, exactly

Three application buffers need 64 MiB. `s_fb_offset` in `mcui_ring_a53.c`
puts them at `0x8140_8000`, `0x8200_8000` and `0x8240_8000`, and the last two
are above the current carveout's end at `0x8200_0000`. Today the M7 refuses
them — verdict `bad address`, run code 25 — which is the failure behaving
correctly rather than a surprise.

**Done, in both repositories** (this repository `ae00dc2`, driver `d312553`). Recorded
here because the board still carries the other half of it, and because the
edits are the map of what has to move together.

Four edits, a rebuild, and a reboot:

1. **The Linux reservation**, `platform/fw_imx8mp/dts/mcui-imx8mp_hmp_overlay.dts`:

   ```diff
    			m7_reserved: m7@80000000 {
    				no-map;
   -				reg = <0 0x80000000 0 0x2000000>;
   +				reg = <0 0x80000000 0 0x4000000>;
    			};
   ```

2. **The M7's own window**, `platform/fw_imx8mp/src/m7_mem.h`:

   ```diff
   -#define M7_CACHEABLE_SIZE 0x02000000u /* 32 MiB: the whole carveout */
   +#define M7_CACHEABLE_SIZE 0x04000000u /* 64 MiB: the whole carveout */
   ```

   That one constant is enough on the M7 side. It moves `APP_REGION_END` in
   `src/app_frame.c`, whose rule already admits buffers above the scan-out
   pair, and it sizes the MPU region in `src/m7_mpu.c`. 64 MiB at
   `0x8000_0000` is power-of-two sized and aligned, which the ARMv7-M MPU
   requires.

3. **The test that pins the old map**, `tests/app_frame/src/main.c` around the
   "a fact about the map" assertion: it currently asserts the carveout ends
   64 KiB past the second scan-out buffer. It exists so that growing the
   carveout is a deliberate act, so update it in the same commit — that is the
   assertion doing its job, not an obstacle.

4. **The producer's buffer count**, `samples/zephyr/gc_slint/prj_ring.conf` in
   the driver repository:

   ```diff
   -CONFIG_GC_COMMON_MCUI_RING_BUFFERS=1
   +CONFIG_GC_COMMON_MCUI_RING_BUFFERS=3
   ```

Then one command, because the overlay and the reboot are both privileged and
four commands would defeat the point of having an installer at all:

```sh
platform/fw_imx8mp/scripts/build.sh <build dir> \
    -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y     # rebuilds the .dtbo too
BOARD_PW=... platform/fw_imx8mp/scripts/install_route3.sh --provision <build dir>
```

`--provision` runs `provision.sh`, reboots, waits for the board, installs, and
then prints the reservation the board actually made — not the one it was asked
for, which is a different question and the only one that matters afterwards.

The reboot is not optional: U-Boot applies the reservation from `overlays.txt`,
and Linux will not resize a `no-map` region at runtime.

Two orderings are enforced rather than remembered. The firmware staleness check
runs *before* the provisioning, so a board is never rebooted in order to install
a firmware already known to be mismatched. And `run_gc_slint_ring.sh` reads
`/proc/device-tree/reserved-memory/m7@80000000/reg` and refuses to jump when the
reservation is under 64 MiB — checking the board rather than our own Kconfig,
because the two can disagree and that disagreement is exactly the bug.

## The board run, 2026-09-22

**The demo ran.** The A53 was kexec'd into the route-3 image against the
installed M7, attached to the ring, published from three buffers inside the
64 MiB carveout, and the board came back. Everything the run needed was
verified from the board before it jumped, not assumed:

```
M7: magic=0x37464153 lcdif_flags=0x00000007
M7 reservation: 67108864 bytes (0x4000000)
kernel started 131 s after the jump
```

`lcdif_flags 0x7` is RUNNING | OWNED | GEOM_OK, so the M7 held the panel; the
reservation is the 64 MiB that `--provision` installed, so `BUFFERS=3` really
did publish into memory reserved for the M7.

**And the run reports nothing, because both channels out of it are dead.**
That is the result of the night, and it is worth stating before any number,
because several plausible-looking numbers came out of these channels and none
of them meant anything.

### The hold does not reach the return time

The return time is supposed to be `RUN_SECONDS + the coded hold + the boot`.
It is not. Three runs, three different intended holds, one identical return:

| run | run length | intended hold | returned |
| --- | --- | --- | --- |
| fps | 30 s | whatever it encoded | **131 s** |
| baseline, forced code 0 | 10 s | 78 s | **131 s** |
| baseline, forced code 20 | 10 s | **198 s** | **131 s** |

The intended hold was varied by 120 seconds and the return time did not move
at all. So the hold is not what the return time is measuring: something fixed
resets the board about 131 s after the jump whatever the image intends, and
the channel carries no information.

This is specific to the route-3 build. The `gc_gl_test` images return between
170 and 260 s and their times vary with their codes, so the mechanism works
for them.

It also explains the one reading that made no sense. Decoding the fps run gave
a 58 s hold, and **every coded path holds at least 70 s** — so 58 was never a
code at all. A number below the floor of its own encoding is the shape this
failure makes, and it is worth recognising rather than explaining away.

Only a run whose code is fixed *by construction* could have exposed this. A
calibration that provokes a failure and predicts its code would have produced
a plausible boot constant from a run whose hold was equally unreachable, and
every later reading would have been decoded against a fiction.

### The M7's counters do not survive either

The other obvious channel is the M7's own status block: `ring_produced` is a
direct frame count, with no encoding and no quantisation. It does not work,
because the M7 does not survive the reset that ends the run. Read immediately
after a return:

```
linux uptime   25.11 s
M7 uptime_ms   0x33ea = 13.3 s        <- shorter than Linux's
heartbeat      0x06c8
ring_produced  0   ring_beats 0   ring_taken 0   ring_flags 0
```

The M7's uptime is *shorter* than Linux's, so it started after Linux booted:
the reset took it down and the boot unit brought up a fresh instance with
zeroed counters. The sample's reset is a PMIC power cycle and nothing in DDR
or in a register survives it.

Note what does **not** prove survival, since it looks convincing: `SAF7` and
`lcdif_flags 0x7` a few seconds into a boot. `route3_boot.sh` waits only for a
DDR scan-out address outside the carveout before starting the M7, and the
kernel's own framebuffer satisfies that within seconds — so a restarted M7
reaches that state quickly. Only a counter a restart cannot fake settles it.

### What the constant 131 s actually is

Measured 2026-09-22, and it closes the question the three identical returns
opened. A probe at the very top of `main()`, holding 358 s by construction,
returned **362 s**. So:

* **The image runs.** `main()` is entered, the hold works, the reset at the
  end of it works. Every earlier probe was measuring real code, not a dead
  image.
* **The boot overhead is about 4 s, not 43.** Stage 8 fires immediately, so
  `362 - 358` is the whole of the Zephyr boot plus the reset-to-kernel time.
  The 43 s "boot constant" derived earlier came from a run whose hold never
  reached the return time and should not be used for anything.
* **131 s is the watchdog.** `131 - 4 = 127`, against the ~128 s timeout of
  the watchdog Linux leaves armed — the one `main.c` calls "the watchdog's
  two minutes". So a wedged run is not reporting anything at 131 s; it is
  being reset by a watchdog nothing is feeding.

That last point retires the idea that the channel is "broken". The channel
works; a run that reaches its hold reports through it perfectly well. What
happens on a wedged run is that the image never reaches a hold at all.

The corollary matters for reading any earlier number: with the real constant,
the fps run's hold was about 97 s rather than 58 s — still not a code in any
space, and now for the right reason. It wedged; it did not encode.

### What stage 8 does and does not prove

The bullet above says "the image runs", and that is stronger than the
evidence. `CONFIG_GC_SAMPLE_HOLD_BUSY_WAIT=y` — which the probes are built
with, deliberately — makes `gc_sample_finish()`'s hold spin on the cycle
counter and service the watchdog without the tick and without the scheduler.
That is the whole point of the flag. But it means a 358 s hold completing
says nothing about whether the system tick was ever alive.

So stage 8 proves exactly this much: **`main()` was entered, and the
busy-wait hold and the reset both work.** It is compatible with a tick that
was dead from the first instruction. Any reading of stage 8 as "the system
was healthy at `main()`" is unsupported, and this document made that reading.

### The supervisor was dead before 40 s

This one is arithmetic on the shipped constants, not a measurement, and it
rules out a whole family of explanations.

`supervisor()` feeds the watchdog in a loop and keeps feeding it until
`deadline_ms = (GC_SLINT_RUN_SECONDS + GC_SLINT_GRACE_SECONDS) * 1000`. In
the route-3 build that is `30 + 10 = 40 s`. Past the deadline it does not go
quiet — it reports: 30 s of STUCK marker, then `70 + 6 * code` with
`code >= 1`. So the **earliest** return a live supervisor can produce is

    4 (boot) + 40 (deadline) + 30 (marker) + 70 + 6*1  =  150 s

and every real stall code is longer. We measure **131 s**, which is below
that floor. A live supervisor cannot return the board that fast by any path.

Therefore the run is not "merely slow", it did not hit its deadline, and it
did not report a stall. The supervisor stopped running before 40 s, and the
watchdog nothing was feeding reset the board at ~128 s. The supervisor sleeps
with `k_sleep(K_MSEC(SUPERVISOR_TICK_MS))` between feeds, so a dead tick
stops it exactly this way — as does a fault that leaves interrupts masked.

### Telling those two apart needs no firmware and no reinstall

`CONFIG_GC_SAMPLE_FAULT_RECORD=y` writes reason, ESR, FAR, ELR, the stage and
the uptime into 0x81006000 as the first statement of the fatal handler,
before any printing. That page is plain DDR inside a `no-map` reservation:
the M7 never touches it, and the SoC reset does not clear it. **Linux reads
it with `mmio_rd`**, which is how `route3_boot.sh` already dumps it, so
nothing about this channel depends on which M7 firmware is installed.

The two hypotheses give opposite answers on one run:

| What the page holds after a 131 s run | What it means |
|---|---|
| magic `0x46333541`, with ESR/FAR/ELR | it faulted; the handler could not report because reporting is what faults |
| all zero | nothing faulted — the tick genuinely stopped |

The record must be zeroed before the jump, or a whole record from an earlier
run is indistinguishable from this run's: writing the magic last protects
against a *torn* record, not a *stale* one.

### The wedge is inside gc_render_init

Measured twice, 2026-09-22, and this is the first result that points at
specific code.

The stage numbers are **not** execution order — they were handed out in the
order the search wanted them. In the order the program runs them:

| probe | where | return | verdict |
|---|---|---|---|
| 8 | `main()` entered, before anything | 362 s | reached |
| 1 | GL and the GPU are up | 131 s, 132 s | **not reached** |
| 2 | about to map the carveout and attach | — | — |
| 4 | carveout mapped, nothing written yet | — | — |
| 3 | ring attached, buffers mapped | — | — |
| 5 | first fence returned | — | — |
| 6 | first frame published | — | — |
| 7 | the render loop finished | 132 s | not reached |

Probe 1 fires immediately after `gc_render_init()` returns and strictly
before `mcui_ring_a53_attach()`. So the run dies in

    device_is_ready(gpu)  /  gc_alive(gpu)  /  gc_render_init(gpu)

and **everything about route 3 is downstream of it**: the carveout mapping,
the 12 MiB memset, the attach, the three buffers, the publish. None of them
can be the cause, because none of them has run yet. The ring build fails
before it touches the ring.

Probes 1 and 8 need no live M7 and no matching firmware, since both run
before anything is attached; the rest do.

**A decoder bug hid this for one run.** The stage decoder asked

    if (( N > want - 20 )); then  echo "REACHED"

which tests whether the return *exceeds* the expected hold rather than
whether it is *near* it. Any probe whose hold is shorter than the 131 s wedge
therefore reads every wedge as a success — stage 1 holds 106 s, so 131 s
cleared the threshold and printed "REACHED stage 1" directly underneath its
own sentence saying a wedge returns 131 s. That is stages 1 and 2, the two
earliest and most useful probes. It now compares against both candidates and
takes the nearer, and warns when they are too close to separate: stage 2's
146 s is only 15 s from the wedge, so that probe cannot be read at all as
built. Stages 7 and 8 decode identically either way, so their earlier
conclusions stand.

### The fault-record channel is not yet proven

Both runs came back with a completely empty page, and that is *not* evidence
that the run failed to fault. `k_mem_map_phys_bare()` returns void and calls
`k_panic()` if it cannot map, and `fault_record_map()` runs at `POST_KERNEL`
priority 0 — before `main()`. So a build with the recorder enabled has one
more way to die than a build without it, and it dies before it can say so.

Until a run comes back with the channel marker in it, no reading of that page
means anything. The marker exists for exactly this reason and was added after
the first empty page was nearly reported as "it hung rather than faulted".

### So the A53 side is unmeasured

Not slow — unmeasured. During a route-3 run Linux is gone, the panel belongs
to the M7, the hold is unreachable and the shared memory is wiped by the
reset. There is currently no way to get a number out of the A53 in route 3,
and any figure quoted from one of these runs should be treated as void.

What *is* measured is the other side, and it is not the constraint: the M7's
per-frame work on the in-place path is 6 072 us against a 16 510 us panel
period, and `frame_pub` — a worse producer than gc_slint, painting 4 MiB of
uncached DDR every frame — sustained 57.76 fps through it. That says the
consumer is ready for a producer that can keep up. It says nothing about
whether gc_slint can.

### What to do next

1. **Measure the A53's render rate in the non-ring build**, which drives the
   panel itself, has a panel console, and whose hold works. It does not
   exercise the ring, but it answers the question 60 fps actually turns on:
   can the Vivante draw this cluster at 60? If it cannot, no ring work helps.
2. **Find why the ring build's hold is unreachable.** A constant return with a
   variable intended hold points at a fixed-time reset before
   `gc_sample_finish()` is ever reached; the watchdog Linux leaves armed is the
   obvious candidate.

## What is left

- **The board proof.** The run itself against an installed route 3, and the
  return time it comes back with. It needs the installer to have been run once,
  which is the user's action, and it is the only thing in this document not yet
  measured.
- **The carveout grows to 64 MiB.** One application buffer is all the 32 MiB
  carveout holds, so the GPU draws into the buffer the M7 may be reading.
  Three needs the Linux overlay, the M7's MPU window and `src/m7_mem.h` changed
  together, and a reboot.
- **`senko-m7.service` is enabled on this board**, from other work. It is
  inactive, but if it ever activates it will contend with
  `mcui-route3.service` for `remoteproc0`, and whichever loses leaves the
  panel in an undefined state. Not ours to disable.
- **1280x800 against a 1024x600 design.** Unchanged from
  [`integration.md`](integration.md), and still a decision both owners of the
  screen have to take together.

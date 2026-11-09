# Step 9: the vehicle state and the background come from the M7

Decided with the user on 2026-10-03, for route 3 (the M7 owns the panel and
the A53 publishes frames through the ring):

1. **The vehicle values live on the MCU.** The M7 computes the vehicle state
   (today `lib/platform_core`'s model on the built-in drive cycle) and draws
   the speed, gear, READY, fuel and telltales from it. It publishes the same
   values for the A53, and the A53 renders its gauges from them. It no longer
   runs a model of its own. The A53's needle and the M7's digits are then one
   measurement.
2. **The background comes from the M7, as a picture rendered once.** At boot
   the M7 renders the cluster's background into a buffer of its own and never
   touches it again. The A53 copies it into a texture once and draws it as the
   first thing in every frame. On the panel, bottom to top: the M7's
   background, the A53's UI, the M7's safety layer (still blended last,
   partially, as in step 7).

Why a picture and not a per-frame draw: on 2026-10-01 the full-screen gradient
cost the A53's GPU ~22 ms a frame, half of its frame. The M7's own
full-screen composite costs 38 ms. A copy of a finished picture is the
affordable option on both cores.

## The protocol: ring version 3 and the M7's page

`include/cluster/frame_ring.h` is still the one header both cores compile.
`CLUSTER_FRAME_RING_VERSION` is now **3**. The ring's layout did not change.
The version did, because a version-2 producer runs its own vehicle model and
expects no background, and its frames under this firmware would put two
speeds on one panel.

The M7 publishes `struct cluster_m7_page` in the ring's own 4 KiB page,
`CLUSTER_M7_PAGE_OFFSET` = 0x800 bytes past the ring (0x8100_5800). Both cores
already map that page non-cacheable, so nothing new is carved out. Each half
of the page has one writer: the A53 writes the ring, the M7 writes the page.
Every field is a 32-bit word, so the layout is the same on the 32-bit M7 and
the 64-bit A53. Static asserts and `tests/frame_ring` pin it.

| offset in the page | words | field |
| --- | --- | --- |
| 0x00 | 1 | `magic` 'M7PG' = 0x4750_374D, written last by `cluster_m7_page_init()` |
| 0x04 | 1 | `version` = 1 |
| 0x08 | 1 | `size` = 160 |
| 0x0C | 1 | `ring_version`: the ring version this M7 accepts (3) |
| 0x10 | 4 | reserved |
| 0x20 | 16 | `bg`: `struct cluster_background` |
| 0x60 | 16 | `vehicle`: `struct cluster_vehicle_state` |

`struct cluster_background`: `state` (0 none, 1 rendering, 2 ready, 3 failed;
written last), `gen`, `pa_lo`/`pa_hi`, `width`, `height`, `stride_bytes`,
`format` (0x7 XRGB8888, B, G, R, X in memory), `bytes`, `render_us`,
`checksum` (the sum of every 32-bit word of the picture, mod 2^32), and 5
reserved words.

`struct cluster_vehicle_state`: `gen` (a sequence lock: odd while the M7
writes, +2 per publish, 0 = never published), `time_ms` (the M7's uptime),
`speed_kmh_x10`, `engine_rpm`, `gear` (-1 R, 0 N, 1.. D*n*), `fuel_ml`,
`fuel_tank_ml`, `odometer_m`, `trip_m` (since refuel), `valid`
(`CLUSTER_VEHICLE_VALID_*`, one bit per value), `lamps` (indicator switch
left/right, flasher phase, low beam, engine running, ignition), `warnings`
(`CLUSTER_WARN_*`), `source` (1 demo drive cycle, 2 the model fed by real
inputs), and 3 reserved words.

Two details of the vehicle state are deliberate:

- **The indicator is two facts**: which way the driver signalled, and whether
  the flasher is lit now. If the page sent their product, the A53 would need
  a flasher of its own, which would drift against the M7's.
- **The sequence lock**: the M7 does not wait for anybody. A reader that copies
  between two identical even `gen` values has one whole update. On a race it
  gets `false` and keeps what it had (`cluster_vehicle_read()`).

### Who refuses whom

- **An old A53** (ring version 2) is refused by the M7 with a new verdict,
  `APP_FRAME_OLD_PRODUCER` = 8. It is appended after `APP_FRAME_OK` (7) so OK
  keeps its number: producers elsewhere compare against 7. Before, any
  version mismatch read as "no ring".
- **An old M7** has no page. The A53 producer (yakogl gc_slint) checks the
  page at attach and refuses with a result of its own. The old M7 would also
  refuse the version-3 ring as "no ring", which is the slower way to learn it.

## The M7 side

- `status_init()` initialises the page (`cluster_m7_page_init()`), so a page
  left by a previous boot is never believed.
- `background_publish()`, once, after the safety layer is up: renders
  `ui/safety.slint` with the new `background-only` property set, into
  `M7_FB_BG_ADDR` = 0x8300_8000. That is the cluster's background gradient
  (`Layout.bg-top` to `Layout.bg-bottom`) and nothing else. It cleans the
  picture to DDR, sums it and describes it. It is drawn as 800 solid 1-pixel
  rows, not as a gradient brush, because of two things found on the board:
  - The software renderer fills a *window* background with the brush's first
    colour only, so the gradient comes out flat.
  - A Rectangle's `@linear-gradient` makes the M7 take a usage fault
    ("division by zero"). In `draw_linear_gradient` the division
    `(255 * size_x) / start` is guarded by `start == 0` (a vertical
    gradient), but the compiler hoists the SDIV above the guard. That is
    harmless where SDIV by zero returns 0. Zephyr turns on
    `SCB->CCR.DIV_0_TRP`, so on the M7 it traps. This is worth an upstream
    report (Slint, or the Rust/LLVM target for thumbv7em with the trap
    enabled).

  Rendering it costs 23.9 ms, once.
  `src/app_frame.c` refuses any frame that overlaps it: the M7 blends into
  every frame it takes, and this picture must stay as rendered.
- `vehicle_publish()`, once per model snapshot (`PLAT_SNAPSHOT_PERIOD_MS`,
  20 Hz): the same snapshot `display_slint.c` draws the safety layer from.
- Status block version 10 appends `page_addr`, `bg_addr`, `bg_state`,
  `bg_render_us`, `bg_checksum` and `vehicle_gen`; `scripts/status.sh` names
  all 67 words.

### Where real vehicle data enters later

Nothing in this step invents a bus. `demo_inputs()` feeds `plat_set_inputs()`
today, and the model turns inputs into the snapshot. A real source (CAN or
anything else) would replace `demo_inputs()` as the caller of
`plat_set_inputs()`, or feed the snapshot's sensors directly.
`vehicle_publish()` only forwards what the model concluded. It does not change
when the source changes, except for the `source` word.

## The A53 side (yakogl)

The producer checks the page at attach. It waits up to 3 s for the background
and checks its description against its own map (inside the carveout, page
aligned, clear of its own buffers and of the non-cacheable window). It
re-counts the checksum over the pixels and copies the picture into a GL
texture once. It draws the texture as a full-screen quad from Slint's
BeforeRendering notifier, after the renderer's clear and before the first
item. Every frame, it reads the vehicle state and renders from it.

## The M7's main stack: 64 KiB overflowed

The first route-3 runs with this firmware failed in the failover check (A53
hold code 26). The M7 stopped dead 2-15 s after the A53's first frame: no
fault recorded, the verdict frozen at "ok", `shown` frozen, and the status
magic still `SAF7`. DDR does not survive the reset that ends a run, so the
A53 now carries the M7's last self-report home in its SNVS record (yakogl
gc_slint, codes 23-27). A 100 ms timer on the M7 samples the interrupted
PC (status words 70 and 71, `sample_ticks` and `sample_pc`). It showed the
sampler itself stopping, with the last PC in the idle thread's WFI: the whole
core had stopped, system timer included. Bisection on the board:

| M7 image | what differs | result |
| --- | --- | --- |
| b87c5576 + the 2026-10-01 A53 | the known-good pair | PASS |
| C background instead of Slint | no Slint background render | hang |
| original `safety.slint` | no background-only property | hang |
| no `vehicle_publish()` | function absent | no hang |
| `vehicle_publish()` linked, never called | function inlined into `main()` | **hang** |
| everything, `CONFIG_MAIN_STACK_SIZE` 128 KiB + `INIT_STACKS` | | **PASS** |

The function did not have to run; it only had to be inlined into `main()`.
Its locals then grew main's frame. With `INIT_STACKS` the main thread
already uses ~51 KiB of 64 KiB on the stand-in path (`stack_free` 80 384 of
131 072 at boot). On the in-place path at the A53's frame rate it went past
64 KiB, silently, because `CONFIG_HW_STACK_PROTECTION` cannot be used here
(prj.conf says why). `prj.conf` now has 128 KiB and `INIT_STACKS=y`, so
`status.stack_free` is readable again. The earlier note that a 128 KiB build
"never reached its banner" (2026-09-22) does not reproduce: both settings
boot.

## Results (Verdin iMX8M Plus, 2026-10-03; the board clock read 2026-10-01)

M7 image **0xcfc7c618** (`mcui_m7_cfc7c618.elf`, ELF sha256
e4fb4e85eb58e83f...), A53 producer from yakogl.
At boot the M7 published the background (23.9 ms, checksum 0xdce9a000) and a
vehicle state moving at 20 Hz (for example 12.7 km/h, 2197 rpm, gear 1, lamps
0x3d = left indicator lit, low beam, READY, ignition).

| run | record (SNVS) | reading |
| --- | --- | --- |
| verdict | `594b021b 00050d01 000f0401 00073000` | PASS, 1000..2999 frames shown, 1025 published; the vehicle state was read and moved; the background was accepted; 7 release waits timed out in the failover window |
| frame rate | `594b021b 00110d01 000f0435 00003000` | 37 fps (45 before the background blit) |
| PERF page 0 | `594b0c00 03b40afc 0a7c068f 00010404` | A53 frame 28.1 ms: CPU 9.5, GPU busy 26.8 (22.0 without the background) |
| PERF page 7 | `594b0c07 01070174 0acb0299 00f60f24` | M7: render 3.7 ms, composite 2.6 ms (24 600 px), work 6.7 ms, flip to flip 27.6 ms, 38.8 fps latched |

The full-screen copy of the picture costs the A53's GPU ~4.8 ms a frame. The
gradient it replaces cost ~22 ms. The M7's share does not change: the
composite is still partial.


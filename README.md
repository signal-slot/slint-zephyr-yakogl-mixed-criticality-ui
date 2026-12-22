# slint-zephyr-yakogl-mixed-criticality-ui

A mixed-criticality UI demo on Zephyr. One panel shows two layers drawn by two
different cores of the same SoC:

- the **safety layer** (speed, gear, fuel, telltales; the vital values in the
  medical scene), drawn with Slint's software renderer on an MCU core: the
  MCU-domain Cortex-R5F of a TI AM62P, or the Cortex-M7 of an NXP i.MX 8M Plus
  or i.MX 95;
- the **rich UI** (dials, drive information, waveforms), drawn with Slint's
  FemtoVG renderer on the GPU by the application core (Cortex-A53, or the
  i.MX 95's Cortex-A55), through the
  [YakoGL](https://github.com/signal-slot/yakogl) OpenGL ES library.

The application core runs the "Supervisor": it loads signed, unprivileged
applications (`apps/`), isolates their faults and restarts them. The rich UI
is shown while the sandboxed application runs. When the application faults
or is stopped, the rich UI disappears and the safety layer keeps updating on
its own.

There are two designs, a meter cluster and a medical monitor; the panel shows
one at a time.

A video of the demo on a board:

https://github.com/user-attachments/assets/effe5a7b-8a7d-4b6a-9cba-1b6ac6dbfe5b

The other documents (`docs/`) are in Japanese, except `platform/fw_imx8mp/`,
which is in English.

## Hardware

Only what the code and the documents in this repository were run on.

| | Toradex Verdin AM62P | Toradex Verdin iMX8M Plus | Toradex Verdin iMX95 |
| --- | --- | --- | --- |
| Carrier board | Dahlia | Mallow | Mallow |
| Display | Toradex 7" DSI display (Riverdi RVT70HSDNWCA0, 1024x600, SN65DSI83 DSI-to-LVDS bridge, ILI2132A touch) on the passive Toradex DSI Display Adapter | Toradex 10.1" DSI display (1280x800, SN65DSI84 bridge, ILI2132 touch) | Toradex Capacitive Touch Display 10.1" LVDS (1280x800) on X12, the SoC's own LVDS output |
| MCU core | MCU R5F (`mcu_r5f0_0`) | Cortex-M7 | Cortex-M7 |
| GPU | PowerVR BXS-4-64 | Vivante GC7000UL | Mali-G310 |
| Console | Dahlia X18 (USB debug, FT4232H): UART_3 = A53 and U-Boot, UART_4 = R5F, 115200 Bd | UART_1 on the Mallow's pin header (the A53). The M7 has no serial console on the Mallow; it logs into a RAM ring (`platform/fw_imx8mp/README.md`) | UART_3 = A55. The M7's UART_4 is on the Mallow's pin header only; the M7 can log into shared memory instead (`docs/imx95-m7-display.md`) |
| OS on the eMMC | Torizon OS, used to launch the demo with `kexec` and to write the boot partition (the docs record 7.6.1) | Torizon OS, used for the remoteproc route and to write the boot partition | Torizon OS 7; its U-Boot starts the Supervisor in the runs recorded here |

Sources: `docs/porting.md`, `docs/display-sharing.md`, `docs/uboot-boot.md`,
`platform/fw_imx8mp/boards/touch.overlay`, `platform/fw_imx8mp/docs/`,
`docs/imx95-m7-display.md`, `boards/toradex/verdin_imx95/doc/index.rst`.
`docs/demo-hardware.md` describes optional physical demo inputs (switches, a
potentiometer, a fuel nozzle with a reed switch). None are needed: every
input can be set from a shell.

## Status

| | Result |
| --- | --- |
| QEMU, native_sim | Package verification, isolation, fault and restart, SD update and platform model tests (`tests/`). No safety layer and no rich UI: QEMU has neither the MCU core nor the GPU. |
| Verdin AM62P | The R5F safety layer and the GPU-drawn rich UI on one panel, composited by the DSS. Rich UI at the panel rate (about 59.4 fps, no skipped frames, 2026-11-07). Power-on boot from eMMC boot1 through TI's MCU+ SDK SBL (`sbl/`): the SBL starts the MCU R5F before the A53, then TF-A and yakogl's second-stage loader, which loads the Supervisor. The first lit picture is the composite of both layers, at 241 ms of R5F uptime (2026-11-22, `docs/display-sharing.md`). Not measured from power-on. Seen once on this route (2026-11-13): the panel stayed dark until a power cycle; no log was attached, so it is not explained. On the earlier route, where the Supervisor starts the R5F (`direct.conf`), the safety layer came about 3 s after power-on (2026-11-08) and on some power-ons the R5F did not start; that defect was not resolved. |
| Verdin iMX8M Plus | "Route 3": the M7 blends its safety layer into the frame the A53 renders and flips the panel. The A53 image is this repository's Supervisor, which starts the M7. From eMMC boot1, the first lit picture is latched 532.9 ms after the SPL starts with the lean SPL of `spl-imx8mp/`, and 469.0 ms with its direct load (2026-11-16, `docs/imx8mp-spl-board-runs.md`; the boot ROM's time before the SPL is not included). The fuel gauge on the M7's layer and the touch fault were seen on the panel (2026-11-16). Earlier, with yakogl's Slint example as the A53 image: 536.6 ms, and the rich UI at 60 fps without frame gaps (2026-11-08). |
| Verdin iMX95 | The M7's safety layer over the A55's rich UI, drawn on the Mali-G310, on the LVDS panel (2026-11-30, `docs/imx95-m7-display.md`; boot image loaded over USB, the Supervisor started from U-Boot or by the SPL). The M7 latches its first safety picture 127 ms after it starts. The rich UI takes about 46 ms a frame (120 frames in about 5.7 s). The A55 restarts alone while the M7 keeps the panel. One boot from the eMMC boot partition ran with the panel dark (TF-A had taken the backlight pins from the M7); the fix is built and has not run. Not measured from power-on. Not done: touch, the DSI output, the first picture as a composite. |

The AM62P and iMX95 results above were measured with hwlayer-manager
`4e698d3` and this repository's earlier copy of its two-plane backend. With
the commit `west.yml` pins now, the two MCU firmwares build (2026-12-21). The
AM62P ran once with it, started from Torizon through kexec (2026-12-22): both
layers were on the panel, the rich UI kept the panel rate (120 frames in
about 2021 ms, none skipped, over two minutes), and after a faulting
application the rich UI went away and came back. The R5F's console was not
connected in that run, so the time of the first picture and the stack of the
thread the planner runs on were not measured again; the boot from eMMC boot1
did not run with it. The iMX95's firmware has not run on a board with it.

## Try it without hardware (QEMU, native_sim)

The CI workflow (`.github/workflows/ci.yml`, with the workspace set-up in
`.github/actions/zephyr-workspace/action.yml`) is the reference for this path.

### Prerequisites

- A Linux x86-64 host with Python 3, `west`, the Python package `cryptography`
  (package signing), and `ninja-build`, `gperf`, `device-tree-compiler`,
  `gcc-multilib`, `g++-multilib` (the Ubuntu packages CI installs).
- Zephyr at the commit pinned in `west.yml`
  (`af17c0c8aa2a82a0b714a423915ad3610063ee68`); `west update` fetches it.
- Zephyr SDK 1.0.1 (the version the pinned Zephyr names in
  `zephyr/SDK_VERSION`), with the `aarch64-zephyr-elf` and `arm-zephyr-eabi`
  toolchains and the host tools, which include QEMU.
- Rust through rustup, with the `aarch64-unknown-none` target. The default
  Supervisor build compiles the Rust application `apps/cluster`, which needs
  rustc 1.95 or later, or `RUSTC_BOOTSTRAP=1` with an older stable toolchain
  (`docs/build.md`).
- A Slint checkout. `west update` puts one in `modules/lib/slint`, at the
  commit `west.yml` pins (the one the board builds were made with).
- A checkout of [hwlayer-manager](https://github.com/signal-slot/hwlayer-manager),
  the hardware composition engine the MCU firmware of the AM62P and the
  i.MX 95 presents its planes through. `west update` puts it in
  `modules/lib/hwlayer-manager` at the commit `west.yml` pins
  (`3ec4792b536d182c37b9df5cee85378fcadd29e5`), which the firmware builds
  find by themselves; elsewhere, set `MCUI_HWLAYER_DIR`. The firmware's Rust
  crate takes the engine's crate (`composition-ffi`) and the build compiles
  the engine's two-plane backend from that checkout. hwlayer-manager has no
  releases; its main moves fast, so use the pinned commit.

### Workspace

```sh
pip install west
west init -m https://github.com/signal-slot/slint-zephyr-yakogl-mixed-criticality-ui --mr main mcui-ws
cd mcui-ws
west update
pip install cryptography -r zephyr/scripts/requirements-base.txt \
    -r zephyr/scripts/requirements-build-test.txt -r zephyr/scripts/requirements-run-test.txt
west zephyr-export
rustup target add aarch64-unknown-none

# Zephyr SDK, as CI installs it
curl -sSfL -o sdk.tar.xz \
    https://github.com/zephyrproject-rtos/sdk-ng/releases/download/v1.0.1/zephyr-sdk-1.0.1_linux-x86_64_minimal.tar.xz
tar xf sdk.tar.xz && rm sdk.tar.xz
(cd zephyr-sdk-1.0.1 && ./setup.sh -t aarch64-zephyr-elf -t arm-zephyr-eabi -h && ./setup.sh -c)
export ZEPHYR_SDK_INSTALL_DIR=$PWD/zephyr-sdk-1.0.1

export ZEPHYR_WORKSPACE=$PWD MCUI_SLINT_DIR=$PWD/modules/lib/slint
source slint-zephyr-yakogl-mixed-criticality-ui/scripts/env.sh
cd slint-zephyr-yakogl-mixed-criticality-ui
```

### Tests

```sh
scripts/run-tests.sh      # twister: tests/ on qemu_cortex_a53 and native_sim
```

### The Supervisor on QEMU, with a fault

```sh
west build -p always -b qemu_cortex_a53 -d build/sup supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" -DCONFIG_MCUI_PROVISION_APPS=\"cluster\"
scripts/run-qemu.sh build/sup        # serial shell; quit with Ctrl-A x
```

On QEMU the MCU's platform model runs on the A53 (thread `r5f_sim`) and its
inputs are set from the Supervisor's shell. The `cluster` application starts
at boot. It draws nothing: it reads the fuel and the trip and computes a
range index (none with an empty tank), and a touch makes it fault on purpose
(`mcui touch <x> <y>`).

```
mcui app list             # slot states
mcui plat accel 80        # drive
mcui plat fuel 0          # test hook: empty the tank
                          # -> the cluster app panics (BRK); only it is terminated,
                          #    restarted with backoff, then CRASH_LOOP
mcui plat accel -100      # brake to a stop
mcui plat nozzle in       # refuel -> the input change retries at once -> RUNNING
mcui stats                # loads, reclaims, heap
```

Other faults have their own test applications: `mcui app load t_divzero`,
`t_memfault`, `t_mmio`, `t_stackoverflow`, `t_nocap` (`apps/t_*`).

### A Slint application on the QEMU display

The `cluster` application has no surface, so the QEMU window stays black
with it. `apps/slint_demo` is an unprivileged Slint application (software
renderer) that draws into its own surface: a speed bar, the fuel and range
index, the heart rate, a moving marker and a touch button.

```sh
west build -p always -b qemu_cortex_a53 -d build/sup_slint supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" -DEXTRA_CONF_FILE=gui.conf \
    -DMCUI_RUST_APPS=slint_demo -DCONFIG_MCUI_PROVISION_APPS=\"slint_demo\"
scripts/run-qemu.sh build/sup_slint --gui     # SDL window, 1024x600; the mouse is the touch
```

The first build compiles the Slint compiler for the host and takes several
minutes. `--headless-gui`, `scripts/screenshot.sh` and `scripts/qemu-touch.sh`
do the same without a window (`docs/build.md`).

## Verdin AM62P

### Build

The board builds need, in addition to the workspace above:

- a checkout of [yakogl](https://github.com/signal-slot/yakogl) in
  `YAKOGL_DIR` (or next to this repository), set before sourcing
  `scripts/env.sh`. It defines the `verdin_am62p` board and the AM62P54 SoC
  and provides the PowerVR driver and YakoGL; `scripts/env.sh` adds its two
  Zephyr modules to `MCUI_EXTRA_MODULES`;
- the Zephyr patches listed in `zephyr/patches.yml`, applied with
  `west patch apply`. Without patch 0001 the sandboxed
  applications fault within seconds on the board;
- the PowerVR firmware and the no_std Slint, femtovg and glow trees. None can
  be in a repository; one script downloads and prepares them:

  ```sh
  scripts/fetch-board-deps.sh "$YAKOGL_DIR" ../board-deps
  ```

  It takes TI's DDK firmware for the GPU (`rgx.fw.36.53.104.796`, from TI's
  public graphics release, checked against the SHA-256 of the file the boards
  ran), writes yakogl's `driver/src/fw/pvr_fw_blob.h` from it, and recreates
  the three Rust trees from upstream sources and yakogl's patches
  (`examples/nostd/`). It prints the `-DSLINT_NOSTD_DIR=... -DNOSTD_PATCH_DIR=...`
  arguments of the rich UI build below;
- Noto Sans installed on the host (Debian/Ubuntu `fonts-noto-core`): the
  Slint compiler embeds the cluster's fonts at build time;
- the `rust-src` component (`rustup component add rust-src`): the R5F
  firmware and the rich UI build `core` and `alloc` themselves
  (`-Z build-std`; the build sets `RUSTC_BOOTSTRAP=1` for that cargo call,
  so a stable toolchain works).

R5F firmware, split into the DDR image and the TCM blob:

```sh
west build -p always -b verdin_am62p/am62p54/mcu_r5f0_0 -d build/fws platform/fw -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"
python3 sdk/tools/r5split.py build/fws/zephyr/zephyr.elf build/fws/blobs   # r5_ddr.bin, r5_tcm.bin
```

Supervisor with the rich UI:

```sh
west build -p always -b verdin_am62p/am62p54/a53 -d build/sup_rich supervisor -- \
    -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES" \
    -DEXTRA_CONF_FILE="kexec.conf;richui.conf" \
    -DSLINT_NOSTD_DIR=<work>/slint-nostd/slint -DNOSTD_PATCH_DIR=<work>/nostd \
    -DCONFIG_MCUI_R5_DDR_IMAGE_SIZE=0xa20000 \
    -DCONFIG_MCUI_R5_TCM_BLOB_ADDR=0x90c00000 -DCONFIG_KERNEL_VM_SIZE=0x14000000
```

`docs/build.md` (section 実機フルスタック) has every input and the exact
command of the last verified build.

### Boot

From Torizon OS, with yakogl's `kexec` tool (`driver/tools/kexec-zephyr`):

```sh
kexec_zephyr zephyr.bin 0x82000000 r5_ddr.bin@0x90000000 r5_tcm.bin@0x90c00000
```

`zephyr.bin` is `build/sup_rich/zephyr/zephyr.bin`. The Supervisor starts
the R5F through TISCI, brings up the GPU and starts the `cluster`
application. `kernel reboot cold` on the A53 shell goes back to Torizon.

At power-on, from eMMC boot1 (`sbl/`; boot0 keeps Toradex's chain to Torizon):

```sh
sbl/fetch.sh <work>       # TI's MCU+ SDK, compiler and SysConfig, Toradex's TF-A; nothing is redistributed here
# the Supervisor as above, with -DEXTRA_CONF_FILE="sbl.conf;richui.conf"
sbl/tools/slot-payload.sh "$YAKOGL_DIR" build/sup_rich slot.img
sbl/build.sh <work> --r5f-elf build/fws/zephyr/zephyr.elf --loader-elf <boot_stage2 build>/zephyr/zephyr.elf
```

`<work>/out/bootpart-sbl-4MiB.bin` is the image for boot1: TI's SBL, the R5F
firmware, TF-A and yakogl's second-stage loader
(`driver/samples/zephyr/boot_stage2`), which reads `slot.img` from a file on
the eMMC by raw sectors. yakogl's `docs/notes/am62p-direct-boot.md` ("At the
board", "Recovery") has the loader's build, how the slot file is made and
where its sectors come from, the boot1 write and the way back. The sectors in
`slot-payload.sh` (`SLOT_SECTOR`, `SLOT_END_SECTOR`) are those of the board
this ran on: set them, and the loader's, to your own slot file's.
`sbl/tools/to-boot0.py` sends the board back to boot0 over the A53 console.
A Supervisor built with `sbl.conf` leaves its `.bss` to that loader and
works only with a payload from `slot-payload.sh`.

### What you should see

- The meter cluster at 1024x600: the rich UI's dials and drive information,
  with the R5F's speed digits, gear, fuel and telltales on top.
- The R5F shell (UART_4) drives the model: `plat set accel 50`,
  `plat set blink l`, `plat scene medical` (both layers switch to the medical
  monitor), `plat scene auto`, `plat demo on|off` (automatic drive cycle and
  refuel, on by default).
- Stop the application and the rich UI goes away while the safety layer
  stays live and says FULL UI RESTARTING: `mcui app stop cluster` on the A53
  shell (UART_3), or a finger on the panel: the application faults (a Rust
  panic, then BRK), the Supervisor terminates only it and restarts it after
  the backoff (3 s for the first one in `richui.conf`). An empty tank is not
  a fault.

## Verdin iMX8M Plus (route 3)

`platform/fw_imx8mp` is the M7 side. It runs the same safety model and the
same `platform/fw/ui/safety.slint`, and blends in software because the LCDIF
scans out a single plane.

The A53 side is this repository's Supervisor, built for
`verdin_imx8mp/mimx8ml8/a53/direct` with the GPU rich UI at 1280x800 on the
Vivante GC7000UL (`route3.conf` with `richui.conf`; the Mallow's console needs
`supervisor/boards/mallow_uart1_console.overlay`). Its platform link is the
producer of the frame ring (`supervisor/core/link_ring.c`,
`link_ring_core.c`): the rich UI renders into the A53's four buffers in the
M7's carve-out, each frame is published to the ring, the vehicle state is read
from the M7's page, and the frame loop is paced by the sequence number the M7
reports as shown. As the power-on image it also

- starts the M7 (`supervisor/core/m7_boot.c`, `m7_boot_core.c`) from an
  image the second-stage loader placed in DDR beside the Supervisor
  (`sdk/tools/m7split.py` turns the M7's ELF into it), reads the TCM back,
  hands the M7 the ring's session and releases the core through TF-A;
- brings the panel up from cold with the backlight off
  (`supervisor/core/panel_imx8mp.c`, through yakogl's display driver) and
  leaves the first lit picture to the M7;
- arms WDOG1 and feeds it (`supervisor/core/wdog_imx.c`);
- writes the A53's stamps into the boot timeline page the M7 reads, and
  prints both cores' stamps once the first frame is on the panel.

A blob that is missing or damaged, a TCM that reads back wrong, an M7 or a
panel that does not come up: the Supervisor keeps running, says so once, and
`mcui stats` reports "no M7". This image booted from eMMC boot1 on
2026-11-15 and 2026-11-16; `docs/imx8mp-spl-board-runs.md` (Japanese) has
the runs and their times, `docs/imx8mp-route3-first-run.md` the plan they
followed and the way back. The host tests are `tests/link_ring`,
`tests/m7_boot` and `sdk/tools/test_m7split.py`. Not done: restarting the
A53 under a running M7, and the medical scene on this board.

### Build the M7 firmware

```sh
platform/fw_imx8mp/scripts/build.sh build/fw_imx8mp_takeover -DCONFIG_MCUI_M7_TAKEOVER_AT_BOOT=y
```

It needs `ZEPHYR_WORKSPACE`, the Zephyr SDK, cargo with the
`thumbv7em-none-eabihf` target, `MCUI_SLINT_DIR`, `dtc`, and the `hal_nxp`
module (in the `west.yml` allow-list). Output:
`build/fw_imx8mp_takeover/zephyr/zephyr.elf` and the device tree overlay
`build/fw_imx8mp_takeover/mcui-imx8mp_hmp_overlay.dtbo`.

### Boot

- **At power-on, the Supervisor.** Build the Supervisor with
  `-DEXTRA_CONF_FILE="route3.conf;richui.conf"`, the M7 firmware as above, and
  run `platform/fw_imx8mp/scripts/route3-payload.sh <yakogl> <Supervisor
  build> <M7 build> <out>`. The payload goes into yakogl's second-stage
  loader, and that into a boot image for eMMC boot1; yakogl's
  `docs/notes/imx8mp-direct-boot.md` has the build, the write, the recovery
  and the boot-partition layout. The boot image needs a dump of your own
  board's boot0. `spl-imx8mp/` (`fetch.sh`, `build.sh --base <boot image>`)
  builds the SPL from source with boot-time stamps and puts its faster
  variants into that image (`docs/imx8mp-spl.md`).
- **At power-on, yakogl's example image.** yakogl's direct image
  (`examples/slint` with `imx8mp_route3.conf`) can carry this M7 ELF
  (`-DCONFIG_YAKOGL_BOARD_IMX8MP_ROUTE3_M7_ELF=...`) in the Supervisor's
  place: it brings the panel up, releases the M7 and publishes every frame to
  the ring. This is the image the 2026-11-08 figures come from.
- **From Torizon OS.** `platform/fw_imx8mp/scripts/install_route3.sh`
  installs a systemd unit that starts the M7 through remoteproc at every boot
  and lets it adopt the panel Linux has lit (`platform/fw_imx8mp/README.md`,
  `platform/fw_imx8mp/docs/step6-a53-producer.md`).

### What you should see

The meter cluster at 1280x800: the M7's safety elements over the A53's
GPU-drawn rich UI. When the A53 stops publishing, the M7 shows its own
picture. From Torizon, `platform/fw_imx8mp/scripts/status.sh` and
`platform/fw_imx8mp/scripts/dump_fb.sh` read the M7's status block and frame
buffers.

## Verdin iMX95

The M7 (`platform/fw` built for `verdin_imx95/mimx9596/m7/ddr`) owns the
display: the DPU's two planes, the SoC's LVDS bridge and the backlight. The
A55 runs the Supervisor (`verdin_imx95/mimx9596/a55`, with
`imx95_m7.conf` and `richui.conf`), draws the rich UI on the Mali-G310 through
YakoGL and hands its frames to the M7 over shared memory and a messaging
unit, as the A53 does to the R5F on the AM62P. The System Manager gives the
display to the M7's side (`boot-imx95/patches/imx-sm-toradex`).
`supervisor/imx95_a55only.conf` is the A55 alone with the rich UI, without
the M7.

```sh
boot-imx95/fetch.sh <work> --accept-nxp-eula   # Toradex's SM, OEI, U-Boot, NXP's TF-A and firmware (NXP's EULA)
boot-imx95/build.sh <work> --m7-bin <M7 build>/zephyr/zephyr.bin --spl-a55-bin <Supervisor build>/zephyr/zephyr.bin
```

`<work>/out/flash.bin` is the boot image. `build.sh` has three other routes
for the A55 (`--uboot`, `--m7-only`, and `--a55-bin`, which did not start the
A55 on the board). `docs/imx95-m7-display.md`
(Japanese) has the builds, the load over USB with `uuu` that leaves the eMMC
alone, what ran on 2026-11-30 and what has not been checked.

## Repository layout

```
include/cluster/    ABI, MCU-A53 messages, frame ring, UI layout (defined here; yakogl's samples carry a copy: scripts/check-cluster-abi.sh)
include/mcui/       capability syscalls, package format, platform core API, drivers
lib/pkg/            package verification (Monocypher)
lib/platform_core/  portable MCU logic: vehicle and medical models, warnings, heartbeat watch
lib/display_calc/   display register calculations (native tests)
platform/fw/        MCU firmware of the AM62P (R5F) and the i.MX 95 (M7); ui/safety.slint is the safety layer of every board
platform/fw_imx8mp/ i.MX 8M Plus Cortex-M7 firmware (route 3)
supervisor/         A53 Application Supervisor (core/ is shared with the tests)
supervisor/rich_ui/ the rich UI crate: ui/cluster.slint and ui/medmon.slint, drawn by the GPU
apps/               sandboxed applications: cluster, slint_demo, hello*, gpu_demo, fault tests t_*
sdk/                application SDK: runtime, pkgtool.py, build-app.sh, Dockerfile
boards/ soc/ dts/   extensions of yakogl's board and SoC definitions (AM62P MCU R5F, i.MX8MP A53 hook, i.MX 95 M7)
drivers/            MCU drivers: polling TISCI, AM62P DSS, Cadence DSI/DPHY, SN65DSI83, i.MX 95 DPU
sbl/                AM62P power-on boot through TI's MCU+ SDK SBL (fetch.sh, build.sh, patches)
spl-imx8mp/         i.MX 8M Plus SPL built from source, with boot-time stamps and faster variants
boot-imx95/         i.MX 95 boot image: System Manager, OEI, TF-A, with the display given to the M7
tests/              twister suites, and tests/ui_layers (host check of the two layers)
tools/uicheck/      renders the rich UI and the safety layer on the host and checks the overlap
scripts/            env.sh, run-tests.sh, run-qemu.sh, apply-zephyr-patches.sh, sbom.py, ...
third_party/        Monocypher, zephyr-lang-rust patches
zephyr/             Zephyr module definition, and the Zephyr patches (patches.yml)
```

## Documentation

| | |
| --- | --- |
| `docs/build.md` | builds, QEMU, tests, the AM62P full stack, the rich UI crate |
| `docs/architecture.md` | layers, isolation model, fault handling and recovery |
| `docs/app-abi.md` | package format, entry point, capability API |
| `docs/security.md` | trust boundaries, package verification, keys |
| `docs/limitations.md` | known limits and open risks |
| `docs/demo-hardware.md` | demo inputs and shell operation |
| `docs/display-sharing.md`, `docs/display-bringup.md` | AM62P display ownership (the R5F owns DSS1 and DSI) and bring-up |
| `docs/uboot-boot.md`, `docs/remoteproc-bringup.md` | earlier AM62P boot routes through U-Boot and Linux remoteproc |
| `docs/porting.md` | AM62P addresses, interrupts, board definitions |
| `docs/gpu.md` | the GPU service and the PowerVR BXS |
| `platform/fw_imx8mp/README.md`, `platform/fw_imx8mp/docs/` | the i.MX 8M Plus M7 firmware and route 3 |
| `docs/imx8mp-route3-first-run.md`, `docs/imx8mp-spl.md`, `docs/imx8mp-spl-board-runs.md` | the Supervisor as the i.MX 8M Plus power-on image, the SPL built here, and the board runs |
| `docs/imx95-m7-display.md`, `docs/imx95-pre-study.md` | the Verdin iMX95: the M7's display, the boot image, the board runs |
| `zephyr/patches/README.md` | why each Zephyr patch is needed |

## Licence

Apache-2.0 (`LICENSE`; copyright and third-party notices in `NOTICE`, licence
texts in `LICENSES/`). `third_party/monocypher` is BSD-2-Clause or CC0. The
font glyph data comes from Noto Sans (OFL-1.1). The development signing key is
not in the repository; the first build creates one per checkout
(`docs/security.md`).

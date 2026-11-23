# slint-zephyr-yakogl-mixed-criticality-ui

A mixed-criticality UI demo on Zephyr. One panel shows two layers drawn by two
different cores of the same SoC:

- the **safety layer** (speed, gear, fuel, telltales; the vital values in the
  medical scene), drawn with Slint's software renderer on an MCU core: the
  MCU-domain Cortex-R5F of a TI AM62P, or the Cortex-M7 of an NXP i.MX 8M Plus;
- the **rich UI** (dials, drive information, waveforms), drawn with Slint's
  FemtoVG renderer on the GPU by the Cortex-A53, through the
  [YakoGL](https://github.com/signal-slot/yakogl) OpenGL ES library.

On the AM62P the A53 runs the "Supervisor": it loads signed, unprivileged
applications (`apps/`), isolates their faults and restarts them. The rich UI
is shown while the sandboxed application runs. When the application faults
or is stopped, the rich UI disappears and the safety layer keeps updating on
its own.

There are two designs, a meter cluster and a medical monitor; the panel shows
one at a time.

The other documents (`docs/`) are in Japanese, except `platform/fw_imx8mp/`,
which is in English.

## Hardware

Only what the code and the documents in this repository were run on.

| | Toradex Verdin AM62P | Toradex Verdin iMX8M Plus |
| --- | --- | --- |
| Carrier board | Dahlia | Mallow |
| Display | Toradex 7" DSI display (Riverdi RVT70HSDNWCA0, 1024x600, SN65DSI83 DSI-to-LVDS bridge, ILI2132A touch) on the passive Toradex DSI Display Adapter | Toradex 10.1" DSI display (1280x800, SN65DSI84 bridge, ILI2132 touch) |
| MCU core | MCU R5F (`mcu_r5f0_0`) | Cortex-M7 |
| Console | Dahlia X18 (USB debug, FT4232H): UART_3 = A53 and U-Boot, UART_4 = R5F, 115200 Bd | The M7 has no serial console on the Mallow; it logs into a RAM ring (`platform/fw_imx8mp/README.md`) |
| OS on the eMMC | Torizon OS, used to launch the demo with `kexec` (the docs record 7.6.1) | Torizon OS, used for the remoteproc route and to write the boot partition |

Sources: `docs/porting.md`, `docs/display-sharing.md`, `docs/uboot-boot.md`,
`platform/fw_imx8mp/boards/touch.overlay`, `platform/fw_imx8mp/docs/`.
`docs/demo-hardware.md` describes optional physical demo inputs (switches, a
potentiometer, a fuel nozzle with a reed switch). None are needed: every
input can be set from a shell.

## Status

| | Result |
| --- | --- |
| QEMU, native_sim | Package verification, isolation, fault and restart, SD update and platform model tests (`tests/`). No safety layer and no rich UI: QEMU has neither the MCU core nor the GPU. |
| Verdin AM62P | The R5F safety layer and the GPU-drawn rich UI on one panel, composited by the DSS. Rich UI at the panel rate (about 59.4 fps, no skipped frames, 2026-11-07). A power-on boot straight into the demo exists: a second-stage loader from yakogl in eMMC boot1 loads the Supervisor and the R5F images. Measured 2026-11-08: the safety layer about 3 s after power-on, the rich UI about 1 s later. Known defect: on some power-ons the R5F does not start and the panel stays dark (under investigation). The loader is not on yakogl's main branch yet. |
| Verdin iMX8M Plus | "Route 3": the M7 blends its safety layer into the frame the A53 renders and flips the panel. Power-on to the first M7 picture latched: 536.6 ms (2026-11-08); the A53 rich UI at 60 fps without frame gaps. The A53 image that ran is yakogl's Slint example. This repository's Supervisor now builds as that A53 image, starts the M7 itself and is packed into the loader's payload; that image has not run on a board. |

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
  the hardware composition engine the MCU firmware presents its planes
  through. `west update` puts it in `modules/lib/hwlayer-manager`, which the
  firmware builds find by themselves; elsewhere, set `MCUI_HWLAYER_DIR`.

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
application. `kernel reboot cold` on the A53 shell goes back to Torizon. The
power-on boot from eMMC boot1 is not described here, because its loader is
not on yakogl's main branch yet.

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

This repository has the M7 side, `platform/fw_imx8mp`. It runs the same safety
model and the same `platform/fw/ui/safety.slint`, and blends in software
because the LCDIF scans out a single plane. The A53 side is yakogl's
`examples/slint`, built with `imx8mp_route3.conf`.

The Supervisor is being moved onto this A53. It builds for
`verdin_imx8mp/mimx8ml8/a53/direct` with the GPU rich UI at 1280x800 on the
Vivante GC7000 (`supervisor/boards/verdin_imx8mp_mimx8ml8_a53_direct.conf`
with `richui.conf`), and its platform link is the producer of the frame ring
(`supervisor/core/link_ring.c`, `link_ring_core.c`): the rich UI renders into
the A53's four buffers in the M7's carve-out, each frame is published to the
ring, the vehicle state is read from the M7's page, and the frame loop is
paced by the sequence number the M7 reports as shown.

With `supervisor/route3.conf` the same image is the power-on image of route 3,
doing what yakogl's example image did for the M7:

- it starts the M7 (`supervisor/core/m7_boot.c`, `m7_boot_core.c`) from an
  image the second-stage loader placed in DDR beside the Supervisor
  (`sdk/tools/m7split.py` turns the M7's ELF into it), reads the TCM back,
  hands the M7 the ring's session and releases the core through TF-A;
- it brings the panel up from cold with the backlight off
  (`supervisor/core/panel_imx8mp.c`, through yakogl's display driver) and
  leaves the first lit picture to the M7;
- it arms WDOG1 and feeds it (`supervisor/core/wdog_imx.c`);
- it writes the A53's stamps into the boot timeline page the M7 reads, and
  prints both cores' stamps once the first frame is on the panel.

A blob that is missing or damaged, a TCM that reads back wrong, an M7 or a
panel that does not come up: the Supervisor keeps running, says so once, and
`mcui stats` reports "no M7". `platform/fw_imx8mp/scripts/route3-payload.sh`
packs the Supervisor and the M7 into the loader's payload. All of this is
built and tested on the host (`tests/link_ring`, `tests/m7_boot`,
`sdk/tools/test_m7split.py`); **none of it has run on a board**.
`docs/imx8mp-route3-first-run.md` (Japanese) is the plan for the first run:
what to write, what to expect, and how to get back. Not done: restarting the
A53 under a running M7, the medical scene on this board, and the
boot-partition image itself, which needs a dump of the board's boot0.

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

- **At power-on, yakogl's example image (the one that has run).** yakogl's
  direct image carries this M7 ELF
  (`-DCONFIG_YAKOGL_BOARD_IMX8MP_ROUTE3_M7_ELF=...`), brings the panel up,
  releases the M7 and publishes every frame to the ring. It is written to eMMC
  boot1 together with a second-stage loader. yakogl's
  `docs/notes/imx8mp-direct-boot.md` has the build, the write, the recovery
  and the boot-partition layout. Building the boot image needs a dump of your
  own board's boot0.
- **At power-on, the Supervisor (built, not run).** Build the Supervisor with
  `-DEXTRA_CONF_FILE="route3.conf;richui.conf"`, the M7 firmware as above, and
  run `platform/fw_imx8mp/scripts/route3-payload.sh <yakogl> <Supervisor
  build> <M7 build> <out>`. The payload goes into yakogl's loader and that
  into the boot image the same way as the example's
  (`docs/imx8mp-route3-first-run.md`).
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

## Repository layout

```
include/cluster/    ABI, MCU-A53 messages, frame ring, UI layout (the same headers as yakogl)
include/mcui/       capability syscalls, package format, platform core API, drivers
lib/pkg/            package verification (Monocypher)
lib/platform_core/  portable MCU logic: vehicle and medical models, warnings, heartbeat watch
lib/display_calc/   display register calculations (native tests)
platform/fw/        AM62P MCU R5F firmware; ui/safety.slint is the safety layer of both boards
platform/fw_imx8mp/ i.MX 8M Plus Cortex-M7 firmware (route 3)
supervisor/         A53 Application Supervisor (core/ is shared with the tests)
supervisor/rich_ui/ the rich UI crate: ui/cluster.slint and ui/medmon.slint, drawn by the GPU
apps/               sandboxed applications: cluster, slint_demo, hello*, gpu_demo, fault tests t_*
sdk/                application SDK: runtime, pkgtool.py, build-app.sh, Dockerfile
boards/ soc/ dts/   extensions of yakogl's board and SoC definitions (AM62P MCU R5F, i.MX8MP A53 hook)
drivers/            R5F drivers: polling TISCI, AM62P DSS, Cadence DSI/DPHY, SN65DSI83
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
| `zephyr/patches/README.md` | why each Zephyr patch is needed |

## Licence

Apache-2.0 (`LICENSE`; copyright and third-party notices in `NOTICE`, licence
texts in `LICENSES/`). `third_party/monocypher` is BSD-2-Clause or CC0. The
font glyph data comes from Noto Sans (OFL-1.1). The development signing key is
not in the repository; the first build creates one per checkout
(`docs/security.md`).

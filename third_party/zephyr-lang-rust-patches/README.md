# zephyr-lang-rust patches

These patches modify zephyr-lang-rust and are made under its licence,
Apache-2.0.

Zephyr's Rust support is an optional module (`modules/lang/rust`). Pull it into
the workspace once:

```sh
west config manifest.project-filter +zephyr-lang-rust
west update
```

Then apply these patches (`scripts/apply-zephyr-patches.sh` does both trees).

## 0001 aarch64 support

The module maps Zephyr's architecture to a Rust target and refuses to build for
anything it does not know. It knows Cortex-M, RISC-V, x86_64, POSIX and Hexagon,
but not 64-bit Arm, so `CONFIG_RUST` could not even be set on the Verdin AM62P's
Cortex-A53. The patch adds the mapping to `aarch64-unknown-none` (the bare-metal
target the no_std Slint and FemtoVG crates already use) and lets
`RUST_SUPPORTED` default to y on `ARM64`.

Nothing else was needed: the guard the module puts on every architecture,
`!TIMER_READS_ITS_FREQUENCY_AT_RUNTIME`, is already satisfied on this board
(the AM62P SoC sets `SYS_CLOCK_HW_CYCLES_PER_SEC` at build time), and the
`zephyr` crate's bindgen run works against the Arm headers as it does elsewhere.

Verified on silicon (2026-09-18, Verdin AM62P, four Cortex-A53, `CONFIG_SMP=y`):
the module's `hello_world` prints `Hello world from Rust on verdin_am62p`, and
its `philosophers` sample starts its six threads with channels between them.

## 0002 alloc: honour alignments stricter than malloc's

The crate's global allocator (`CONFIG_RUST_ALLOC`) rejected any layout asking
for more than 8-byte alignment, aborting the program. On a 64-bit target that is
routine: `u128` is 16-byte aligned, so a `Vec` or `Box` of anything holding one
fails. The module's own `samples/bench` dies on its first allocation on aarch64.
The patch sends those to `aligned_alloc`; `free` releases them the same way.

Verified on `qemu_cortex_a53/qemu_cortex_a53/smp` with four CPUs: `samples/bench`
reaches "Done with all tests" (given a heap large enough for it), where before it
aborted at once.

## 0003 armv7r (Cortex-R) support

The same mapping problem as 0001, one architecture further: an AM62P has four
Cortex-A53 and a Cortex-R5F, and the module did not know Cortex-R either, so
`CONFIG_RUST` could not be set on the R5F.

Two things make it more than a line in the table.

The FPU. `armv7r-none-eabihf` assumes a double-precision FPU; Zephyr builds this
core with `-mfpu=vfpv3xd`, which is single precision, so a double-precision
instruction from Rust code would fault. `CONFIG_VFP_FEATURE_SINGLE_PRECISION`
therefore adds `-C target-feature=-fp64`, the same shape the C side is built
with. Without an FPU the soft-float target is used instead.

The core library. Neither armv7r target has a prebuilt `rust-std`, so
`rustup target add` has nothing to install and cargo must build `core` and
`alloc` from source. `CONFIG_RUST_BUILD_STD` passes `-Z build-std=core,alloc`
and defaults to y on `ARMV7_R`. It needs a nightly toolchain and `rust-src`.

Tested by building the module's `samples/hello_world` for
`verdin_am62p/am62p54/mcu_r5f0_0`: cargo builds `core` and `alloc` into
`librustapp.a` for `armv7r-none-eabihf` with `target-feature=-fp64`, and the
image links against the `v7-r+fp.sp` libgcc. **It has not run on that core yet.**

## Watch out on an SMP board

The crate's critical section (`zephyr/src/sys.rs`) is `irq_lock` based. That
stops interrupts on the calling CPU and nothing else, so on an SMP board it does
not exclude the other cores. The lazy initialisation of a static kernel object
(`zephyr/src/object.rs`, `StaticKernelObject::get`) runs inside such a section,
so in principle two cores can initialise the same `k_mutex` or semaphore at
once. The module's own comment says the implementation "has only been tested on
single CPU".

This is a latent race, not something that has been observed. It looked for a
while as though `philosophers` stalled on this board before its first
ten-second statistics line, and this race was the suspected cause. It does not
stall: the console log had been read while the capture was still running, and
the statistics were in the rest of it. Unpatched, the sample prints them on the
four-core board and on `qemu_cortex_a53/qemu_cortex_a53/smp` with two CPUs and
with four (a device-tree overlay adds `cpu@2` and `cpu@3`).

`pending/0004-smp-safe-critical-section.patch` closes the race anyway. It runs
on four-CPU QEMU and on the board, and it fixes no symptom anyone has seen.

## A gotcha with the async samples

`samples/async-philosophers` appears to hang: it prints "Running 'async-sem'
test" and nothing more, on one CPU or on four. Nothing is wrong with the port.
Its `Cargo.toml` leaves `embassy-time` at its default, which assumes a 1 MHz
tick, while Zephyr on `qemu_cortex_a53` ticks at 100 Hz, so every delay is
10000 times too long. The sample says so in a comment above the dependency and
offers the two lines commented out. With `features = ["tick-hz-100"]` the
philosophers run immediately.

An async application on this board wants `tick-hz-10_000`, its
`CONFIG_SYS_CLOCK_TICKS_PER_SEC`.

## Sending these upstream

Each patch is a `git format-patch` of one commit, so `git am` takes it, and each
message says what was tested. Where they stand:

| patch | what it fixes | tested |
| --- | --- | --- |
| 0001 aarch64 support | `CONFIG_RUST` cannot be set on a Cortex-A board | Verdin AM62P (hello, philosophers); QEMU A53 with 1, 2 and 4 CPUs: hello, philosophers, bench, blocking, async-philosophers, and the module's `tests/time` and `tests/timer` |
| 0002 allocator alignment | `CONFIG_RUST_ALLOC` aborts on 16-byte alignments, killing the module's own `samples/bench` on a 64-bit target | QEMU A53 SMP, 4 CPUs: bench reaches "Done with all tests" |
| 0003 armv7r support | `CONFIG_RUST` cannot be set on a Cortex-R board, and the target has no prebuilt `rust-std` | builds `hello_world` for the AM62P R5F; not run on that core |
| pending/0004 SMP critical section | a race nobody has caught in the act | QEMU A53 SMP, 4 CPUs, and the four-core board |

0001 and 0002 are worth sending as they are. 0003 is ready in shape, but it
should run on the R5F before it goes anywhere. 0004 needs either a reproduction
of the race or a maintainer who agrees the reasoning is enough, and it is the
one that touches the most delicate code; it has no failing test behind it.

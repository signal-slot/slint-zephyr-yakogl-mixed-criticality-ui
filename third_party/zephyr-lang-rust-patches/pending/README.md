# Pending patches

Not applied by `scripts/apply-zephyr-patches.sh`: these are proposed fixes that
have not been verified on hardware yet. Apply one by hand to try it.

## 0004 SMP-safe critical section

Why: see the "Watch out on an SMP board" section one directory up. The crate's
critical section is `irq_lock` only, which excludes no other CPU, and static
kernel objects are lazily initialised inside one.

What it does: keeps the interrupt lock and adds a recursive spinlock over it
(owner CPU id in an atomic, nesting depth per CPU), with a `zr_cpu_id()` helper
in the bindgen seed header.

Where it stands: it runs on `qemu_cortex_a53/qemu_cortex_a53/smp` with four CPUs
(the module's `philosophers` sample keeps printing its statistics), and it has
not run on the board. It was written to explain `philosophers` stopping before
its first statistics line there, but that explanation did not hold: the
unpatched sample keeps printing on four-CPU QEMU, so the patch closes a race
that has not been observed rather than a known failure.

First attempt at it used `arch_proc_id()` for the CPU id; on arm64 that is the
raw MPIDR, whose bit 31 is set, and the array index went out of bounds on the
first critical section. QEMU caught it in a second. It uses
`arch_curr_cpu()->id` now.

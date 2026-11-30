# Zephyr patches

Patches the PoC needs on top of the pinned Zephyr revision (`west.yml`).
They modify Zephyr and are made under Zephyr's licence, Apache-2.0. They are
listed in `zephyr/patches.yml`; apply them once after `west update`:

```sh
west patch apply
```

(`scripts/apply-zephyr-patches.sh` does the same and also patches
zephyr-lang-rust when that optional module is in the workspace.)

## 0001 arm64 mmu: tag every translation with an ASID

On the real AM62P (four Cortex-A53, `CONFIG_USERSPACE`), every sandboxed
application faulted within seconds with an instruction abort "permission
fault, level 3" on its own text (`ESR 0x8200000f`), although the page-table
walk printed by the fault handler showed the page mapped read-only and
executable for EL0. QEMU never showed it. Cause: Zephyr maps a memory
domain's partitions non-global (tagged with the domain's ASID) over the same
virtual addresses the kernel maps globally for itself; the "force non-global
on duplication" in `dup_table()` only touches the table being duplicated, so
global kernel entries for those addresses survive in the TLB (the kernel
touched them under another set of tables, or a speculative fetch did). A
global TLB entry matches every ASID, so a user fetch that hits one fails the
permission check (kernel RW, never-execute) with the domain's tables being
perfectly right. The patch marks every translation non-global when
`CONFIG_USERSPACE` is set: the kernel's entries are tagged with the ASID of
the tables they were fetched through, and no alias can exist. Cost: kernel
entries are not shared across ASIDs in the TLB.

Found 2026-09-15 on the Verdin AM62P with the demo applications of that time
(`cluster_c`, `cluster` and `cluster_rich`, earlier versions of the demo
apps, since removed or rewritten; all failed the same way, single core too;
`gpu_demo` only by luck). Zephyr af17c0c8.

## 0002 arm64 smp: the "Secondary CPU core N is up" line is a kernel log

`arch_cpu_start()` in `arch/arm64/core/smp.c` printed "Secondary CPU core %d
(MPID:%#llx) is up" with `printk` for every secondary core. On the boards
the console is polled and synchronous at 115200 Bd, so the three lines of a
four-core SoC (about 38 characters each) are about 10 ms between the
kernel's start and `main()`, on the cold-boot path to the first picture:
on the Verdin iMX8M Plus the Supervisor's stamps were kernel 612621 and
main 622660 microseconds of the system counter (2026-11-15), and the AM62P
has the same three lines.

The patch makes the line `LOG_INF` of the kernel's own log module (`os`,
`CONFIG_KERNEL_LOG_LEVEL`), which `mmu.c` and `fatal.c` in the same
directory already log through. Of the two ways to lose the line this is the
one upstream can take: no new Kconfig symbol, a default build with logging
keeps the line (the default level is INF), and a product that lowers the
kernel's log level loses it with the other informational lines. The
failure messages before `k_panic()` stay `printk`. The Supervisor's board
configurations already set `CONFIG_LOG_DEFAULT_LEVEL=2` (`sbl.conf`,
`direct.conf`, `route3.conf`), which is the kernel's level too, so the line
is compiled out there with no change to a conf file; the QEMU build (level
INF) prints it as `<inf> os: Secondary CPU core 1 (MPID:0x1) is up`.

What a build without `CONFIG_LOG` loses: the line (an upstream review may
ask for `printk` to remain in that case). Built 2026-11-15 for
`qemu_cortex_a53`, `verdin_am62p/am62p54/a53` and
`verdin_imx8mp/mimx8ml8/a53/direct`; not run on a board with it yet. Zephyr
af17c0c8.

## 0003 gicv3: active interrupts are cleared at init

`intc_gicv3.c` disables every interrupt and clears its pending state when it
initialises the distributor and a redistributor, but leaves the active state
as it finds it. When the cores are restarted without the GIC, an interrupt
that was being handled stays active and is never delivered again.

On the Verdin iMX95 the A55's logical machine is restarted that way, beside
the running M7: the System Manager resets the A55 cores, TF-A (built with
`SYS_PWR_FULL_CTRL=0`) asks for exactly that on PSCI SYSTEM_RESET. The
Supervisor's board code calls it from a timer handler, so the timer's PPI was
active. The restarted Supervisor ran to its first frame and then stood still:
no delayed thread started, no sleep ended, the watchdog was not fed and reset
the whole system 60 s later (2026-11-30).

The patch writes GICR_ICACTIVER0 and the distributor's GICD_ICACTIVERn where
the pending bits are cleared, as Linux's GIC driver does at its init. Zephyr
af17c0c8.

## The i.MX8M M7 caches (an earlier 0002, removed)

An earlier patch here turned on the Cortex-M7's caches in
`soc/nxp/imx/imx8m/m7/soc.c`; without them a Slint redraw of the safety layer
took 378 ms instead of 22 ms. Zephyr has done the same itself since
c162980efd9 ("soc: imx8mp: Allow cache management for M7 core",
2026-02-05), which the pinned revision includes, so the patch is gone.
`platform/fw_imx8mp/src/m7_mpu.c` still sets its own MPU map and enables the
caches after it.

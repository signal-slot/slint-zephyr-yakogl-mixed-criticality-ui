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

## The i.MX8M M7 caches (formerly 0002)

An earlier patch here turned on the Cortex-M7's caches in
`soc/nxp/imx/imx8m/m7/soc.c`; without them a Slint redraw of the safety layer
took 378 ms instead of 22 ms. Zephyr has done the same itself since
c162980efd9 ("soc: imx8mp: Allow cache management for M7 core",
2026-02-05), which the pinned revision includes, so the patch is gone.
`platform/fw_imx8mp/src/m7_mpu.c` still sets its own MPU map and enables the
caches after it.

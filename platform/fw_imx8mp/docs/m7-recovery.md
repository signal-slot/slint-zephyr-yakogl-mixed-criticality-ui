# Recovering a wedged M7, and why `remoteproc stop` does not

A safety core that hangs has to be recoverable without rebooting the board.
On 2026-09-22 one was not: the M7 froze after its first frame, and every
`remoteproc stop` / `firmware` / `start` afterwards loaded a new ELF into DDR
and left the core exactly where it was. Three builds in a row read
`boot_mark = 0` (never started) while `dmesg` reported the image booted and
the remote processor up.

This is what the driver actually does, read out of the kernel this board runs
(Toradex `linux 6.6.84`, `drivers/remoteproc/imx_rproc.c`), and what to change.

## The binding decides everything, and ours picks the one with no registers

`dts/mcui-imx8mp_hmp_overlay.dts` says:

```dts
imx8mp_cm7: imx8mp-cm7 {
        compatible = "fsl,imx8mp-cm7";
        ...
        syscon = <&src>;
};
```

There are two bindings for this core, and they are not variations on a theme:

| compatible | dcfg | method |
| --- | --- | --- |
| `fsl,imx8mp-cm7` | `imx_rproc_cfg_imx8mn` | `IMX_RPROC_SMC` |
| `fsl,imx8mp-cm7-mmio` | `imx_rproc_cfg_imx8mn_mmio` | `IMX_RPROC_MMIO` |

The one we use is, in full:

```c
static const struct imx_rproc_dcfg imx_rproc_cfg_imx8mn = {
        .att            = imx_rproc_att_imx8mn,
        .att_size       = ARRAY_SIZE(imx_rproc_att_imx8mn),
        .method         = IMX_RPROC_SMC,
};
```

**No `src_reg`, no `src_mask`, no `src_start`, no `src_stop`, no `gpr_reg`.**
Linux touches no reset register at all. `syscon = <&src>` in our overlay is
never used on this path. Stop and start are:

```c
arm_smccc_smc(IMX_SIP_RPROC, IMX_SIP_RPROC_STOP,  0, ...);
arm_smccc_smc(IMX_SIP_RPROC, IMX_SIP_RPROC_START, rproc->bootaddr, ...);
```

and the message everyone has seen is the firmware's answer coming back:

```c
if (res.a1)
        dev_info(dev, "Not in wfi, force stopped\n");
```

So "Not in wfi, force stopped" is **TF-A telling Linux the core was not in
WFI** when it was asked to stop. Whether TF-A's "force" leaves a core that
can be started again is not something Linux knows or checks, and the evidence
here is that for a wedged core it does not: the start that follows returns
success and nothing executes.

Note what this is *not*. `clk-imx8mp.mcore_booted=1`, which `provision.sh`
puts on the kernel command line, appears only in the **clock** drivers
(`clk-composite-8m.c`, `clk-imx8m*.c`) and never in `imx_rproc.c`. It stops
Linux gating clocks the M7 uses. It has no bearing on stop or start. An
earlier guess that it might make remoteproc decline to reset was wrong.

## The other binding holds the core with CPUWAIT

```c
static const struct imx_rproc_dcfg imx_rproc_cfg_imx8mn_mmio = {
        .src_reg        = IMX7D_SRC_SCR,          /* 0x0C */
        .src_mask       = IMX7D_M4_RST_MASK,
        .src_start      = IMX7D_M4_START,
        .src_stop       = IMX8M_M7_STOP,
        .gpr_reg        = IMX8M_GPR22,            /* 0x58 */
        .gpr_wait       = IMX8M_GPR22_CM7_CPUWAIT,/* BIT(0) */
        ...
        .method         = IMX_RPROC_MMIO,
};
```

and on that path stop and start are register writes Linux makes itself:

```c
/* stop */  regmap_set_bits(priv->gpr, GPR22, CM7_CPUWAIT);
            regmap_update_bits(priv->regmap, SRC_SCR, M4_RST_MASK, M7_STOP);
/* start */ regmap_clear_bits(priv->gpr, GPR22, CM7_CPUWAIT);
```

**CPUWAIT is the part that matters.** It is an external hold on the core, not
a request the core has to honour, so it works on a core that is wedged,
looping, or in lockup — exactly the states in which asking politely fails.
The SRC write then takes the core through reset while it is held, and clearing
CPUWAIT lets it start from its vector table.

## Where the reset vector comes from — and it is already in the ELF

The worry about switching bindings is a good one: the MMIO path passes no boot
address, so if the core's vector came from `rproc->bootaddr` it would start
from a stale entry the moment the ELF changed. It does not, and the ELF says
so.

The image's first load segment is at device address 0, and the att table maps
that to TCML:

```c
/* ITCM */ { 0x00000000, 0x007E0000, 0x00020000, ATT_OWN | ATT_IOMEM },
```

That segment is the Cortex-M vector table. Its first two words are the initial
stack pointer and the reset vector, and the reset vector is exactly this
build's ELF entry — dumped from two different builds:

```
683eba8   rom_start: c0305180 3d460580 ...   SP 0x805130c0, PC 0x8005463d
          ELF entry point                                     0x8005463d
fw_60fps  rom_start: c0305180 41470580 ...   SP 0x805130c0, PC 0x80054741
          ELF entry point                                     0x80054741
```

`rproc_elf_load_segments()` runs before `rproc_start()` and is the same code
for every method, so **TCML is rewritten from the ELF on every load, whichever
binding is in use.** A core released from reset fetches SP and PC from the
table that was just written, and they belong to the image just loaded.

So there is nothing to add: the Zephyr image already carries the TCM stub. The
MMIO path needs no boot address because a Cortex-M does not take one — it
reads its vector table, and remoteproc has already put the right one there.

## The fix

Two lines in our own overlay, because `syscon = <&src>` is already there and
the MMIO path needs only one thing more:

```diff
 imx8mp_cm7: imx8mp-cm7 {
-        compatible = "fsl,imx8mp-cm7";
+        compatible = "fsl,imx8mp-cm7-mmio";
+        fsl,iomuxc-gpr = <&gpr>;
         ...
         syscon = <&src>;
 };
```

The label is `gpr`, not `iomuxc_gpr`: `imx8mp.dtsi` has
`gpr: syscon@30340000`. (An earlier draft of this document said
`<&iomuxc_gpr>`, which would not have compiled.)

`priv->gpr` is optional in the driver (`syscon_regmap_lookup_by_phandle`
failing leaves it NULL and the stop falls back to the SRC write alone), so the
phandle is what buys the CPUWAIT hold. `syscon` is **not** optional on this
path — without it probe fails with "failed to find syscon" — and ours already
has it.

It needs a reboot, since U-Boot applies the overlay, and it should be tried
against a deliberately wedged M7 rather than a healthy one: a healthy core
stops cleanly either way, so a test on a healthy core proves nothing about the
case this is for.

## The read-only probe, for a wedged core

Both registers, from `imx8mp.dtsi` (`src: reset-controller@30390000`,
`gpr: syscon@30340000`) and the driver's own offsets:

```sh
sudo ./mmio_rd 0x3039000c 1   # SRC_SCR   (SRC + IMX7D_SRC_SCR 0x0C)
sudo ./mmio_rd 0x30340058 1   # GPR22     (GPR + IMX8M_GPR22   0x58)
```

The bits that matter in SRC_SCR are the low four:

| bit | name | meaning |
| --- | --- | --- |
| 3 | `ENABLE_M4` | the core is enabled |
| 2 | `SW_M4P_RST` | platform reset, released when set |
| 1 | `SW_M4C_RST` | core reset, released when set |
| 0 | `SW_M4C_NON_SCLR_RST` | non-self-clearing core reset: **set means held** |

so `IMX7D_M4_START` is `0xE` and `IMX8M_M7_STOP` is `0xA`.

**Read them immediately after a `remoteproc stop` on a wedged core.** The low
nibble answers the question this whole document is about:

- `0xE` — the core is still released. The stop did not take, and TF-A's
  "force stopped" did not reach the reset. This is what would confirm the
  inference below.
- `0xA` or anything with bit 1 clear — the core is genuinely in reset, and
  the wedge is somewhere else entirely.

GPR22 bit 0 is CPUWAIT. On the SMC binding Linux never writes it, so expect 0;
a 1 would mean something else is holding the core.

## What is not established

- That TF-A's force-stop fails to reset a wedged core. That is an inference
  from three loads that executed nothing plus the fact that the SMC config
  gives Linux no register to check. The probe above settles it in two reads.
- That the MMIO binding recovers this board. Unverified; the change is from
  the driver source, not from a run.
- Whether writing CPUWAIT from userspace behind the driver's back is a safe
  recovery for `route3_boot.sh --reload` to use. It is the same bit, and it
  would not need a reboot — but it is two cores disagreeing about who owns a
  reset, which is the kind of thing that works until it does not. The binding
  change is the honest fix; a userspace poke is a lab trick and should be
  labelled one if it is used.

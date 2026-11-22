.. _verdin_imx95_m7:

Toradex Verdin iMX95: Cortex-M7 targets
#######################################

Overview
********

This directory extends the Toradex Verdin iMX95 board of yakogl
(https://github.com/signal-slot/yakogl, ``driver/boards/toradex/verdin_imx95``)
with the Cortex-M7 targets of the mixed-criticality platform of this
repository:

* ``verdin_imx95/mimx9596/m7`` — the image in the M7's TCM, no display: the
  platform core, the shell and the watchdog.
* ``verdin_imx95/mimx9596/m7/ddr`` — the image in DDR, with the display: the
  safety layer on the Mallow carrier's X4 DSI connector (Toradex Capacitive
  Touch Display 10.1" DSI).

The board and its Cortex-A55 target ``verdin_imx95/mimx9596/a55`` (Application
Supervisor) are yakogl's; the MIMX9596 SoC and its M7 cluster are Zephyr's. The
M7 targets therefore need yakogl's ``driver/`` Zephyr module in the build. A
yakogl without the board leaves this extension unused.

Clocks, power and pins go through NXP's System Manager on the Cortex-M33 (SCMI
over MU5); every peripheral, pad and memory window the image uses must be
granted to the M7's logical machine in the System Manager's configuration.

Hardware used
*************

* Console: Verdin UART_4 = LPUART2 (SODIMM 151/153), 115200 8N1. Toradex
  intends this UART for the M7; the A55's console is UART_3 = LPUART1.
* Watchdog: WDOG5, the M7's own.
* Memory (``ddr``): 0x80000000, 64 MiB, the start of the window NXP's System
  Manager configuration gives the M7.
* Display (``ddr``): the DPU's display engine 0 with two planes
  (``drivers/display/display_imx95_dpu.c``), the DW MIPI DSI host (Zephyr's
  ``nxp,mipi-dsi-dwc``), the SN65DSI83 on LPI2C3, its enable on line 3 of the
  module's PCAL6416A on LPI2C2, the backlight on GPIO2_IO19 (PWM_3_DSI, held
  high), the display reset on GPIO5_IO06 (DSI_RESET_CON#).
* Link to the A55 (``ddr``): the rings of ``include/mcui/shm_link.h`` in
  shared memory at 0x84000000 (2 MiB, not cached here), the doorbell on MU7
  (this core has its B side) without data (``MCUI_FW_LINK_MBOX``).

* Demo inputs (``ddr``): as on the AM62P, the touch controller (polled over
  LPI2C3), the demo autopilot (``MCUI_FW_DEMO_AUTOREFUEL``) and the shell's
  ``plat set``. No buttons: the AM62P's ``gpio-keys`` node is disabled too,
  its pins not being wired.

The A55's side of the link is in ``supervisor/boards/verdin_imx95_mimx9596_a55``
(``.overlay``, ``.conf``); the Supervisor does not link for this board yet
(yakogl #9043, ``docs/imx95-m7-display.md``).

Building
********

.. code-block:: console

   west build -p always -b verdin_imx95/mimx9596/m7/ddr -d build/fw_imx95 \
       $MCUI_ROOT/platform/fw -- -DZEPHYR_EXTRA_MODULES="$YAKOGL_DIR/driver"

The boot image for the eMMC (NXP's ELE firmware, Toradex's OEI, Toradex's
System Manager with the display given to the M7, and this image at
0x80000000) is built by ``boot-imx95/fetch.sh`` and ``boot-imx95/build.sh``
(``docs/imx95-m7-display.md``).

Nothing has run on a board yet.

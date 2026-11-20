.. _verdin_imx95_m7:

Toradex Verdin iMX95: Cortex-M7 target
######################################

Overview
********

This directory extends the Toradex Verdin iMX95 board of yakogl
(https://github.com/signal-slot/yakogl, ``driver/boards/toradex/verdin_imx95``)
with the Cortex-M7 target of the mixed-criticality platform of this
repository:

* ``verdin_imx95/mimx9596/m7`` — Cortex-M7 (Platform Firmware, the safety layer)

The board and its Cortex-A55 target ``verdin_imx95/mimx9596/a55`` (Application
Supervisor) are yakogl's; the MIMX9596 SoC and its M7 cluster are Zephyr's. The
M7 target therefore needs yakogl's ``driver/`` Zephyr module in the build. A
yakogl without the board leaves this extension unused.

The M7 runs from its TCM (ITCM 0x0, DTCM 0x20000000, 256 KiB each), as
Zephyr's ``imx95_evk/mimx9596/m7``. Clocks, power and pins go through NXP's
System Manager on the Cortex-M33 (SCMI over MU5); every peripheral and pad the
image uses must be granted to the M7's logical machine in the System Manager's
configuration.

Hardware used
*************

* Console: Verdin UART_4 = LPUART2 (SODIMM 151/153), 115200 8N1. Toradex
  intends this UART for the M7; the A55's console is UART_3 = LPUART1.
* Watchdog: WDOG5, the M7's own.

Not yet: the display, the link to the A55, the demo inputs
(``docs/imx95-pre-study.md``).

Building
********

.. code-block:: console

   west build -p always -b verdin_imx95/mimx9596/m7 -d build/fw_imx95 \
       $MCUI_ROOT/platform/fw -- -DZEPHYR_EXTRA_MODULES="$YAKOGL_DIR/driver"

Nothing has run on a board yet.

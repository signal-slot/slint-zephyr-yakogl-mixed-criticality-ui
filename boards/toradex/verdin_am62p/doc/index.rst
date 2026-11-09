.. _verdin_am62p_mcu_r5f:

Toradex Verdin AM62P: MCU R5F target
####################################

Overview
********

This directory extends the Toradex Verdin AM62P board of yakogl
(https://github.com/signal-slot/yakogl, ``driver/boards/toradex/verdin_am62p``)
with the MCU-domain Cortex-R5F target of the mixed-criticality platform of this
repository:

* ``verdin_am62p/am62p54/mcu_r5f0_0`` — MCU-domain Cortex-R5F (Platform Firmware)

The board, its Cortex-A53 target ``verdin_am62p/am62p54/a53`` (Application
Supervisor) and the AM62P54 SoC are yakogl's. Both targets therefore need
yakogl's ``driver/`` Zephyr module in the build.

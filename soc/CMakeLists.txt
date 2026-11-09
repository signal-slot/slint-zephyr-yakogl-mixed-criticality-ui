# SPDX-License-Identifier: Apache-2.0
# Zephyr adds <soc root>/soc/CMakeLists.txt of every SoC root besides the SoC's
# own directory, which for the AM62P54 is yakogl's (soc/ti/k3/soc.yml): the
# MCU R5F cluster this repository adds is compiled from here.
add_subdirectory_ifdef(CONFIG_SOC_SERIES_AM62PX_R5 ti/k3/am62px)

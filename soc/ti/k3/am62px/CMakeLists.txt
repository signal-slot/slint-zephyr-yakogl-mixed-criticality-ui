# SPDX-License-Identifier: Apache-2.0
# The MCU R5F cluster of the AM62P54 (added from ../../../CMakeLists.txt). The
# series' common part (the control-partition unlock, the include paths) is in
# yakogl's driver/soc/ti/k3/am62px/CMakeLists.txt, which Zephyr adds first.
# Reuses the TI K3 common code from the Zephyr tree.
set(K3_COMMON ${ZEPHYR_BASE}/soc/ti/k3/common)

zephyr_include_directories(${CMAKE_CURRENT_LIST_DIR} ${K3_COMMON}/cortex_r)
zephyr_sources(soc_r5.c)
zephyr_sources_ifdef(CONFIG_SOC_AM62PX_BOOT_SPRINGBOARD boot_r5.S)
zephyr_sources_ifdef(CONFIG_SOC_AM62PX_RSC_TABLE rsc_table.c)
zephyr_sources(soc_r5_fixups.c)
if(CONFIG_OPENAMP_RSC_TABLE OR CONFIG_SOC_AM62PX_RSC_TABLE)
  zephyr_linker_section(NAME .resource_table GROUP ROM_REGION NOINPUT)
  zephyr_linker_section_configure(SECTION .resource_table KEEP INPUT ".resource_table*")
endif()
set(SOC_LINKER_SCRIPT ${CMAKE_CURRENT_LIST_DIR}/linker_r5.ld CACHE INTERNAL "")

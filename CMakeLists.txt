# SPDX-License-Identifier: Apache-2.0
#
# Zephyr module glue for the application platform.  This file is
# processed when the repository is listed as a Zephyr module (west manifest
# or ZEPHYR_EXTRA_MODULES); the Supervisor, the Platform Firmware and the
# tests are separate Zephyr applications under supervisor/, platform/fw/
# and tests/.

zephyr_include_directories(include)

if(CONFIG_MCUI_MONOCYPHER)
  zephyr_library_named(mcui_monocypher)
  zephyr_library_sources(
    third_party/monocypher/monocypher.c
    third_party/monocypher/monocypher-ed25519.c
  )
  zephyr_include_directories(third_party/monocypher)
  # Monocypher is written for strict C99 and warns on Zephyr's stricter flags.
  zephyr_library_compile_options(-Wno-unused-parameter)
endif()

if(CONFIG_MCUI_PKG)
  zephyr_library_named(mcui_pkg)
  zephyr_library_sources(lib/pkg/pkg.c)
endif()

if(CONFIG_MCUI_PLATFORM_CORE)
  zephyr_library_named(mcui_platform_core)
  zephyr_library_sources(
    lib/platform_core/platform_core.c
    lib/platform_core/ui_draw.c
    lib/platform_core/ui_fonts.c
    lib/platform_core/ui_fonts_display.c
  )
endif()

if(CONFIG_MCUI_DISPLAY_CALC)
  zephyr_library_named(mcui_display_calc)
  zephyr_library_sources(lib/display_calc/display_calc.c)
endif()

if(CONFIG_MCUI_TISCI_POLL OR CONFIG_MCUI_TISCI_ZEPHYR OR CONFIG_MCUI_DSS_AM62P OR CONFIG_MCUI_DPU_IMX95 OR CONFIG_MCUI_DSI_CDNS_J721E OR CONFIG_MCUI_PANEL_SN65DSI83)
  zephyr_library_named(mcui_drivers)
  zephyr_library_sources_ifdef(CONFIG_MCUI_TISCI_POLL drivers/firmware/tisci_poll.c)
  zephyr_library_sources_ifdef(CONFIG_MCUI_TISCI_ZEPHYR lib/tisci_zephyr/tisci_zephyr.c)
  zephyr_library_sources_ifdef(CONFIG_MCUI_TISCI_POWER_ON drivers/firmware/tisci_power_on.c)
  zephyr_library_sources_ifdef(CONFIG_MCUI_DSS_AM62P drivers/display/display_am62p_dss.c)
  if(CONFIG_MCUI_DPU_IMX95)
    set(mcui_hal_dpu ${ZEPHYR_HAL_NXP_MODULE_DIR}/mcux/mcux-sdk-ng/drivers/dpu_1)
    zephyr_library_sources(drivers/display/display_imx95_dpu.c ${mcui_hal_dpu}/fsl_dpu.c)
    zephyr_library_include_directories(${mcui_hal_dpu})
  endif()
  zephyr_library_sources_ifdef(CONFIG_MCUI_DSI_CDNS_J721E drivers/mipi_dsi/dsi_cdns_j721e.c)
  zephyr_library_sources_ifdef(CONFIG_MCUI_PANEL_SN65DSI83 drivers/display/panel_sn65dsi83_lvds.c)
endif()

if(CONFIG_MCUI_APP_API)
  zephyr_syscall_header(${CMAKE_CURRENT_SOURCE_DIR}/include/mcui/app_api.h)
endif()

# SPDX-License-Identifier: Apache-2.0
#
# Supervisor core: included by the Supervisor application and by the
# isolation test suite.  The parent sets MCUI_APPS (embedded variants
# built from apps/) and MCUI_TAMPERED (name;base;mode triples).

set(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
include(${MCUI_ROOT}/sdk/cmake/mcui_apps.cmake)

target_sources(app PRIVATE
  ${CMAKE_CURRENT_LIST_DIR}/app_runtime.c
  ${CMAKE_CURRENT_LIST_DIR}/fault.c
  ${CMAKE_CURRENT_LIST_DIR}/syscalls.c
  ${CMAKE_CURRENT_LIST_DIR}/keys.c
  ${CMAKE_CURRENT_LIST_DIR}/gpu_service.c
  ${CMAKE_CURRENT_LIST_DIR}/display.c
  ${CMAKE_CURRENT_LIST_DIR}/timeline.c
)
target_sources_ifdef(CONFIG_MCUI_SHELL app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/shell.c)
# GPU service on the real GPU when the yakogl modules are in the build
# (CONFIG_MCUI_GPU_GL): YakoGL (the yakogl root module, CONFIG_YAKOGL) and a
# GPU driver of yakogl's driver/ module, the PowerVR's or the Vivante's.
# gpu_gl.c is EGL and GL ES 2.0 and is the same file for both.
if(CONFIG_MCUI_GPU_GL)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/gpu_gl.c)
  target_compile_definitions(app PRIVATE MCUI_GPU_GL=1)
endif()
target_sources_ifdef(CONFIG_MCUI_SD_STORE app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/sd_store.c)
# The Slint rich UI drawn by the GPU in the Supervisor (rich_ui.c) and the
# Rust staticlib it calls (this repository's crate, supervisor/rich_ui)
if(CONFIG_MCUI_RICH_UI_SLINT)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/rich_ui.c)
  include(${CMAKE_CURRENT_LIST_DIR}/rich_ui.cmake)
endif()
target_sources_ifdef(CONFIG_MCUI_LINK_SIM app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/link_sim.c)
target_sources_ifdef(CONFIG_MCUI_LINK_IPM app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/link_ipm.c)
target_sources_ifdef(CONFIG_MCUI_LINK_NONE app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/link_none.c)
target_sources_ifdef(CONFIG_MCUI_SCANOUT_IMX95 app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/scanout_imx95.c)
# The frame ring to the i.MX8MP's M7: the Zephyr half and the protocol half
# (the latter also built on the host, tests/link_ring). Both read the M7's
# memory map from its firmware's own header instead of restating it.
if(CONFIG_MCUI_LINK_RING)
  target_sources(app PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/link_ring.c
    ${CMAKE_CURRENT_LIST_DIR}/link_ring_core.c
  )
  set_property(SOURCE
    ${CMAKE_CURRENT_LIST_DIR}/link_ring.c
    ${CMAKE_CURRENT_LIST_DIR}/link_ring_core.c
    TARGET_DIRECTORY app APPEND PROPERTY INCLUDE_DIRECTORIES ${MCUI_ROOT}/platform/fw_imx8mp/src)
endif()
# The i.MX8MP's panel from cold, left dark for the M7 (yakogl's display driver,
# called directly; the M7's map gives the frame's size)
if(CONFIG_MCUI_PANEL_COLD)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/panel_imx8mp.c)
  set_property(SOURCE ${CMAKE_CURRENT_LIST_DIR}/panel_imx8mp.c
    TARGET_DIRECTORY app APPEND PROPERTY INCLUDE_DIRECTORIES ${MCUI_ROOT}/platform/fw_imx8mp/src)
endif()
# Starting the i.MX8MP's M7 from the image the loader staged: the Zephyr half
# and the deciding half (the latter also built on the host, tests/m7_boot)
if(CONFIG_MCUI_M7_BOOT)
  target_sources(app PRIVATE
    ${CMAKE_CURRENT_LIST_DIR}/m7_boot.c
    ${CMAKE_CURRENT_LIST_DIR}/m7_boot_core.c
  )
  set_property(SOURCE
    ${CMAKE_CURRENT_LIST_DIR}/m7_boot.c
    ${CMAKE_CURRENT_LIST_DIR}/m7_boot_core.c
    TARGET_DIRECTORY app APPEND PROPERTY INCLUDE_DIRECTORIES ${MCUI_ROOT}/platform/fw_imx8mp/src)
endif()
# The i.MX8MP's WDOG1: armed through yakogl's drivers library (its header is
# not on the global include path), fed here
if(CONFIG_MCUI_IMX_WDOG)
  target_sources(app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/wdog_imx.c)
  set_property(SOURCE ${CMAKE_CURRENT_LIST_DIR}/wdog_imx.c
    TARGET_DIRECTORY app APPEND PROPERTY INCLUDE_DIRECTORIES
    ${ZEPHYR_YAKOGL_DRIVERS_MODULE_DIR}/rust/include)
endif()
target_sources_ifdef(CONFIG_MCUI_R5_BOOT app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/r5_boot.c)
target_sources_ifdef(CONFIG_MCUI_TEXT_GUARD app PRIVATE ${CMAKE_CURRENT_LIST_DIR}/text_guard.c)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_LIST_DIR} ${CMAKE_CURRENT_BINARY_DIR})

mcui_trusted_keys_header(${CMAKE_CURRENT_BINARY_DIR}/trusted_keys.inc)

foreach(a ${MCUI_APPS})
  mcui_add_app(${a} ${MCUI_ROOT}/apps/${a})
endforeach()
foreach(a ${MCUI_RUST_APPS})
  mcui_add_rust_app(${a} ${MCUI_ROOT}/apps/${a})
endforeach()
foreach(t ${MCUI_TAMPERED})
  string(REPLACE ":" ";" parts ${t})
  list(GET parts 0 tname)
  list(GET parts 1 tbase)
  list(GET parts 2 tmode)
  mcui_add_tampered(${tname} ${tbase} ${tmode})
endforeach()
mcui_finalize_embedded()

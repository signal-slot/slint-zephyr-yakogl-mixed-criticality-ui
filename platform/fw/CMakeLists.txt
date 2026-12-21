# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_platform_fw LANGUAGES C)
target_sources(app PRIVATE src/main.c src/inputs.c)
target_sources_ifdef(CONFIG_MCUI_FW_LINK_IPM app PRIVATE src/link_ipm.c)
target_sources_ifdef(CONFIG_MCUI_FW_LINK_MBOX app PRIVATE src/link_ipm.c)
target_sources_ifdef(CONFIG_MCUI_FW_LINK_NONE app PRIVATE src/link_none.c)
target_sources_ifdef(CONFIG_MCUI_FW_SHELL app PRIVATE src/shell.c)
target_sources_ifdef(CONFIG_MCUI_FW_BRINGUP_DIAG app PRIVATE src/diag.c)
if(CONFIG_CPU_CORTEX_M AND CONFIG_RAM_CONSOLE)
  target_sources(app PRIVATE src/diag_cortex_m.c)
endif()
target_sources_ifdef(CONFIG_MCUI_FW_RPROC_MBOX app PRIVATE src/rproc_mbox.c)
# The display goes through the hardware composition engine (hwlayer-manager):
# its two-plane backend is compiled from that checkout, as the engine's crate
# is (rust/hwlayer.cmake sets HWLAYER_DIR).
if(CONFIG_MCUI_FW_DISPLAY_HW)
  include(${CMAKE_CURRENT_SOURCE_DIR}/rust/hwlayer.cmake)
  target_sources(app PRIVATE src/display_hw.c src/first_picture.c src/compositor.c
                 src/twoplane_zephyr.c ${HWLAYER_DIR}/backends/twoplane/ce_twoplane.c)
  target_include_directories(app PRIVATE ${HWLAYER_DIR}/backends/twoplane
                             ${HWLAYER_DIR}/crates/composition-ffi/include)
endif()
if(CONFIG_MCUI_FW_DISPLAY_HW AND CONFIG_MCUI_DSS_AM62P)
  target_sources(app PRIVATE src/display_port_am62p.c)
endif()
if(CONFIG_MCUI_FW_DISPLAY_HW AND CONFIG_MCUI_DPU_IMX95)
  target_sources(app PRIVATE src/display_port_imx95.c)
endif()

# The panel the safety layer is laid out for: the chosen display's size.
# include/cluster/ui_layout.h and ui/<w>x<h>/ hold the layouts there are
# (1024x600, the AM62P's DSI display; 1280x800, the Toradex 10.1" DSI
# display), and the A53/A55's rich UI is built against the same one.
if(CONFIG_MCUI_FW_DISPLAY_HW)
  dt_chosen(mcui_display PROPERTY "zephyr,display")
  dt_prop(mcui_panel_w PATH ${mcui_display} PROPERTY width)
  dt_prop(mcui_panel_h PATH ${mcui_display} PROPERTY height)
  set(MCUI_PANEL "${mcui_panel_w}x${mcui_panel_h}")
  if(MCUI_PANEL STREQUAL "1280x800")
    target_compile_definitions(app PRIVATE CLUSTER_PANEL_1280X800)
  elseif(NOT MCUI_PANEL STREQUAL "1024x600")
    message(FATAL_ERROR "MCUI_FW_DISPLAY_HW: no layout for a ${MCUI_PANEL} panel")
  endif()
endif()
target_sources_ifdef(CONFIG_MCUI_FW_SLINT app PRIVATE src/display_slint.c)

# ---------------------------------------------------------------------------
# Slint safety layer (CONFIG_MCUI_FW_SLINT): the Rust staticlib built from
# rust/ (ui/safety.slint compiled by rust/build.rs with the fonts pre-rendered)
# for the core's triple, linked whole into the firmware. The Slint checkout
# comes from MCUI_SLINT_DIR (scripts/env.sh).
# ---------------------------------------------------------------------------
if(CONFIG_MCUI_FW_SLINT)
  find_program(CARGO cargo REQUIRED)
  if(NOT MCUI_SLINT_DIR AND DEFINED ENV{MCUI_SLINT_DIR})
    set(MCUI_SLINT_DIR "$ENV{MCUI_SLINT_DIR}")
  endif()
  if(NOT EXISTS "${MCUI_SLINT_DIR}/api/rs/slint/Cargo.toml")
    message(FATAL_ERROR "MCUI_FW_SLINT: MCUI_SLINT_DIR='${MCUI_SLINT_DIR}' is not a Slint checkout")
  endif()
  include(${CMAKE_CURRENT_SOURCE_DIR}/rust/hwlayer.cmake)  # for a build without the display
  set(CARGO_SRC "${CMAKE_CURRENT_SOURCE_DIR}/rust")
  set(SLINT_DIR "${MCUI_SLINT_DIR}")
  set(cargo_build_dir "${CMAKE_CURRENT_BINARY_DIR}/rust")
  set(cargo_target_dir "${cargo_build_dir}/target")
  # The R5F's triple has no precompiled core/alloc (-Z build-std, which
  # needs rust-src); the Cortex-M7's has, and is told its full FPv5-D16 FPU,
  # not the triple's default single-precision one (as platform/fw_imx8mp).
  if(CONFIG_CPU_CORTEX_M7)
    set(RUST_TARGET thumbv7em-none-eabihf)
    set(mcui_cargo_env "RUSTFLAGS=-C target-cpu=cortex-m7")
    set(mcui_cargo_std)
  else()
    set(RUST_TARGET armv7r-none-eabihf)
    # -Z build-std on a stable toolchain
    set(mcui_cargo_env "RUSTC_BOOTSTRAP=1")
    set(mcui_cargo_std -Z build-std=core,alloc)
  endif()
  set(slint_staticlib "${cargo_target_dir}/${RUST_TARGET}/release/libmcui_fw_slint.a")
  file(MAKE_DIRECTORY "${cargo_build_dir}")
  configure_file("${CARGO_SRC}/Cargo.toml.in" "${cargo_build_dir}/Cargo.toml" @ONLY)
  set(SLINT_UI_FILE "${CMAKE_CURRENT_SOURCE_DIR}/ui/safety.slint")
  # The generated layout for this panel (scripts/gen_layout_slint.py); the
  # rich UI is built against the same directory, which is what keeps the
  # two layers aligned.
  set(MCUI_LAYOUT_DIR "${MCUI_ROOT}/ui/${MCUI_PANEL}")
  # The engine's crates are sources of this library too: without them a
  # changed hwlayer-manager checkout left the old engine linked.
  file(GLOB_RECURSE slint_rust_srcs CONFIGURE_DEPENDS
       "${CARGO_SRC}/src/*.rs" "${CARGO_SRC}/build.rs"
       "${CMAKE_CURRENT_SOURCE_DIR}/ui/*.slint"
       "${MCUI_LAYOUT_DIR}/*.slint"
       "${HWLAYER_DIR}/crates/composition-core/src/*.rs"
       "${HWLAYER_DIR}/crates/composition-core/Cargo.toml"
       "${HWLAYER_DIR}/crates/composition-ffi/src/*.rs"
       "${HWLAYER_DIR}/crates/composition-ffi/Cargo.toml")
  add_custom_command(
    OUTPUT "${slint_staticlib}"
    COMMAND ${CMAKE_COMMAND} -E env
            "CARGO_TARGET_DIR=${cargo_target_dir}"
            "SLINT_UI_FILE=${SLINT_UI_FILE}"
            "MCUI_LAYOUT_DIR=${MCUI_LAYOUT_DIR}"
            ${mcui_cargo_env}
            ${CARGO} build --release
            ${mcui_cargo_std}
            --target ${RUST_TARGET}
            --features composition
            --manifest-path "${cargo_build_dir}/Cargo.toml"
    DEPENDS ${slint_rust_srcs} "${cargo_build_dir}/Cargo.toml"
    WORKING_DIRECTORY "${cargo_build_dir}"
    COMMENT "cargo build mcui_fw_slint (${RUST_TARGET}, release)"
    VERBATIM)
  add_custom_target(mcui_fw_slint_build DEPENDS "${slint_staticlib}")
  add_dependencies(app mcui_fw_slint_build)
  target_link_libraries(app PRIVATE "${slint_staticlib}")
  # the engine's C API (src/compositor.c), from the same checkout as the crate
  target_include_directories(app PRIVATE "${HWLAYER_DIR}/crates/composition-ffi/include")
endif()
target_include_directories(app PRIVATE src)

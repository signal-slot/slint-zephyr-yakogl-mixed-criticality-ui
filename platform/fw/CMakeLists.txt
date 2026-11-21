# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_platform_fw LANGUAGES C)
target_sources(app PRIVATE src/main.c src/inputs.c)
target_sources_ifdef(CONFIG_MCUI_FW_LINK_IPM app PRIVATE src/link_ipm.c)
target_sources_ifdef(CONFIG_MCUI_FW_LINK_NONE app PRIVATE src/link_none.c)
target_sources_ifdef(CONFIG_MCUI_FW_SHELL app PRIVATE src/shell.c)
target_sources_ifdef(CONFIG_MCUI_FW_BRINGUP_DIAG app PRIVATE src/diag.c)
target_sources_ifdef(CONFIG_MCUI_FW_RPROC_MBOX app PRIVATE src/rproc_mbox.c)
target_sources_ifdef(CONFIG_MCUI_FW_DISPLAY_HW app PRIVATE src/display_hw.c src/first_picture.c
                     src/compositor.c src/ce_twoplane.c)
if(CONFIG_MCUI_FW_DISPLAY_HW AND CONFIG_MCUI_DSS_AM62P)
  target_sources(app PRIVATE src/display_port_am62p.c)
endif()
target_sources_ifdef(CONFIG_MCUI_FW_SLINT app PRIVATE src/display_slint.c)

# ---------------------------------------------------------------------------
# Slint safety layer (CONFIG_MCUI_FW_SLINT): the Rust staticlib built from
# rust/ (ui/safety.slint compiled by rust/build.rs with the fonts pre-rendered)
# for armv7r-none-eabihf with -Z build-std=core,alloc, linked whole into the
# firmware. The Slint checkout comes from MCUI_SLINT_DIR (scripts/env.sh).
# ---------------------------------------------------------------------------
if(CONFIG_MCUI_FW_SLINT)
  find_program(CARGO cargo REQUIRED)
  if(NOT MCUI_SLINT_DIR AND DEFINED ENV{MCUI_SLINT_DIR})
    set(MCUI_SLINT_DIR "$ENV{MCUI_SLINT_DIR}")
  endif()
  if(NOT EXISTS "${MCUI_SLINT_DIR}/api/rs/slint/Cargo.toml")
    message(FATAL_ERROR "MCUI_FW_SLINT: MCUI_SLINT_DIR='${MCUI_SLINT_DIR}' is not a Slint checkout")
  endif()
  include(${CMAKE_CURRENT_SOURCE_DIR}/rust/hwlayer.cmake)
  set(CARGO_SRC "${CMAKE_CURRENT_SOURCE_DIR}/rust")
  set(SLINT_DIR "${MCUI_SLINT_DIR}")
  set(cargo_build_dir "${CMAKE_CURRENT_BINARY_DIR}/rust")
  set(cargo_target_dir "${cargo_build_dir}/target")
  set(RUST_TARGET armv7r-none-eabihf)
  set(slint_staticlib "${cargo_target_dir}/${RUST_TARGET}/release/libmcui_fw_slint.a")
  file(MAKE_DIRECTORY "${cargo_build_dir}")
  configure_file("${CARGO_SRC}/Cargo.toml.in" "${cargo_build_dir}/Cargo.toml" @ONLY)
  set(SLINT_UI_FILE "${CMAKE_CURRENT_SOURCE_DIR}/ui/safety.slint")
  # The generated layout for this panel (scripts/gen_layout_slint.py). The
  # AM62P's DSI panel is 1024x600; the rich UI on the A53 is built against this
  # same directory, which is what keeps the two layers aligned.
  set(MCUI_LAYOUT_DIR "${MCUI_ROOT}/ui/1024x600")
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
            # -Z build-std on a stable toolchain (it needs rust-src)
            "RUSTC_BOOTSTRAP=1"
            ${CARGO} build --release
            -Z build-std=core,alloc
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

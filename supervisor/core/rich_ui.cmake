# SPDX-License-Identifier: Apache-2.0
#
# The Rust staticlib behind rich_ui.c: this repository's rich-UI crate
# (supervisor/rich_ui, package mcui_rich_ui; the meter cluster and the medical
# monitor, ui/cluster.slint and ui/medmon.slint), built for
# aarch64-unknown-none, release, -Z build-std=core,alloc, with its committed
# Cargo.lock and --locked, against the out-of-repo no_std Slint workspace and
# the femtovg/glow forks -- the same trees and the same way yakogl builds its
# Slint sample (yakogl's examples/nostd/README.md recreates the trees). yakogl
# is used as the GL library only: its PowerVR driver and YakoGL, the two Zephyr
# modules; nothing of its Slint sample is built.
#
# The layout (cluster-layout.slint) is this repository's ui/<panel>, the
# generated file the R5F's safety layer is built from too, and the colour
# theme is the safety layer's (platform/fw/ui/theme.slint).
#
# Inputs, as CMake -D or environment variables:
#   SLINT_NOSTD_DIR       the patched no_std Slint tree
#   NOSTD_PATCH_DIR       the femtovg/ and glow/ forks
#                         (default: SLINT_NOSTD_DIR/../../nostd)
#   MCUI_RICH_UI_PANEL    ui/<panel> to lay out for (default 1024x600, the
#                         AM62P's panel, PLAT_DISPLAY_W x PLAT_DISPLAY_H)
#   RICH_UI_CARGO_LOCKED  ON (default): supervisor/rich_ui/Cargo.lock, --locked
find_program(CARGO cargo REQUIRED)

foreach(v SLINT_NOSTD_DIR NOSTD_PATCH_DIR)
  if(NOT ${v} AND DEFINED ENV{${v}})
    set(${v} "$ENV{${v}}")
  endif()
endforeach()
if(NOT SLINT_NOSTD_DIR OR NOT EXISTS "${SLINT_NOSTD_DIR}/internal/renderers/femtovg/Cargo.toml")
  message(FATAL_ERROR
    "rich UI: SLINT_NOSTD_DIR='${SLINT_NOSTD_DIR}' is not the no_std Slint workspace "
    "(yakogl's examples/nostd/README.md recreates it)")
endif()
if(NOT NOSTD_PATCH_DIR)
  get_filename_component(NOSTD_PATCH_DIR "${SLINT_NOSTD_DIR}/../../nostd" ABSOLUTE)
endif()
if(NOT EXISTS "${NOSTD_PATCH_DIR}/femtovg/Cargo.toml" OR NOT EXISTS "${NOSTD_PATCH_DIR}/glow/Cargo.toml")
  message(FATAL_ERROR "rich UI: NOSTD_PATCH_DIR='${NOSTD_PATCH_DIR}' must hold the femtovg/ and glow/ forks")
endif()

set(MCUI_RICH_UI_PANEL "1024x600" CACHE STRING "ui/<panel> the rich UI is laid out for")
set(rich_ui_layout_dir "${MCUI_ROOT}/ui/${MCUI_RICH_UI_PANEL}")
if(NOT EXISTS "${rich_ui_layout_dir}/cluster-layout.slint")
  message(FATAL_ERROR "rich UI: no generated layout ui/${MCUI_RICH_UI_PANEL}/cluster-layout.slint")
endif()

set(CRATE_DIR "${MCUI_ROOT}/supervisor/rich_ui")
set(rich_ui_slint_file "${CRATE_DIR}/ui/cluster.slint")
set(rich_ui_theme_dir "${MCUI_ROOT}/platform/fw/ui")
set(cargo_build_dir "${CMAKE_CURRENT_BINARY_DIR}/rich_ui_rust")
set(cargo_target_dir "${cargo_build_dir}/target")
set(RUST_TARGET aarch64-unknown-none)
set(rich_ui_staticlib "${cargo_target_dir}/${RUST_TARGET}/release/libmcui_rich_ui.a")
file(MAKE_DIRECTORY "${cargo_build_dir}")
configure_file("${CRATE_DIR}/Cargo.toml.in" "${cargo_build_dir}/Cargo.toml" @ONLY)

option(RICH_UI_CARGO_LOCKED "Build the rich UI with supervisor/rich_ui/Cargo.lock and --locked" ON)
set(rich_ui_lock "${CRATE_DIR}/Cargo.lock")
set(rich_ui_cargo_flags "")
if(RICH_UI_CARGO_LOCKED)
  configure_file("${rich_ui_lock}" "${cargo_build_dir}/Cargo.lock" COPYONLY)
  set(rich_ui_cargo_flags --locked)
endif()

file(GLOB_RECURSE rich_ui_srcs CONFIGURE_DEPENDS
     "${CRATE_DIR}/src/*.rs" "${CRATE_DIR}/build.rs" "${CRATE_DIR}/ui/*.slint"
     "${rich_ui_layout_dir}/*.slint" "${rich_ui_theme_dir}/theme.slint"
     "${CRATE_DIR}/ui/assets/slint-logo.png"
     "${SLINT_NOSTD_DIR}/internal/renderers/femtovg/*.rs"
     "${SLINT_NOSTD_DIR}/internal/core/*.rs"
     "${NOSTD_PATCH_DIR}/femtovg/src/*.rs" "${NOSTD_PATCH_DIR}/femtovg/src/*.glsl"
     "${NOSTD_PATCH_DIR}/glow/src/*.rs")

add_custom_command(
  OUTPUT "${rich_ui_staticlib}"
  COMMAND ${CMAKE_COMMAND} -E env
          "CARGO_TARGET_DIR=${cargo_target_dir}"
          "RICH_UI_SLINT_FILE=${rich_ui_slint_file}"
          "RICH_UI_INCLUDE_PATH=${rich_ui_layout_dir}:${rich_ui_theme_dir}"
          "RUSTFLAGS=-C target-cpu=cortex-a53"
          # -Z build-std on a stable toolchain (it needs rust-src)
          "RUSTC_BOOTSTRAP=1"
          ${CARGO} build --release ${rich_ui_cargo_flags}
          -Z build-std=core,alloc --target ${RUST_TARGET}
          --manifest-path "${cargo_build_dir}/Cargo.toml"
  DEPENDS ${rich_ui_srcs} "${cargo_build_dir}/Cargo.toml" "${rich_ui_lock}"
  WORKING_DIRECTORY "${cargo_build_dir}"
  COMMENT "cargo build mcui_rich_ui, the Supervisor's rich UI (${RUST_TARGET}, release)"
  VERBATIM)
add_custom_target(rich_ui_slint_build DEPENDS "${rich_ui_staticlib}")
add_dependencies(app rich_ui_slint_build)
target_include_directories(app PRIVATE "${CRATE_DIR}/include")
target_link_libraries(app PRIVATE "${rich_ui_staticlib}")

# SPDX-License-Identifier: Apache-2.0
#
# Platform Firmware for the Cortex-M7 of the Toradex Verdin iMX8M Plus.
# Build (see README.md for the whole runbook):
#
#   west build -p always -b verdin_imx8mp/mimx8ml8/m7/ddr \
#       -d build/m7 platform/fw_imx8mp -- \
#       -DZEPHYR_EXTRA_MODULES="$MCUI_EXTRA_MODULES"
#
# The safety layer itself is not built here: it is the same Rust crate and the
# same ui/safety.slint as the AM62P R5F firmware (../fw), compiled for
# thumbv7em-none-eabihf instead of armv7r-none-eabihf.
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_m7_fw LANGUAGES C)

set(MCUI_FW_DIR ${MCUI_ROOT}/platform/fw)

target_sources(app PRIVATE src/main.c src/compose.c src/m7_mpu.c src/lcdif_m7.c
                           src/app_frame.c src/frame_policy.c)
target_sources_ifdef(CONFIG_MCUI_M7_TOUCH app PRIVATE src/touch_m7.c)
target_sources_ifdef(CONFIG_MCUI_M7_A53_RESTART app PRIVATE src/a53_power_m7.c)
target_sources_ifdef(CONFIG_MCUI_M7_FRAME_REPORT app PRIVATE src/frame_stats.c)
target_include_directories(app PRIVATE src ${MCUI_FW_DIR}/src)

# ---------------------------------------------------------------------------
# A build identity the running firmware publishes, so that "the new ELF is on
# the board" and "the M7 is running it" can be told apart. On 2026-09-22 they
# differed: the ELF was copied, the service restarted, route3_boot.sh took its
# "already owns the panel" exit, and the old firmware kept running with the
# installer reporting success. The status block carries build_id and the same
# value is written beside the ELF as mcui_build_id.txt for the installer to
# compare against.
# ---------------------------------------------------------------------------
set(mcui_build_id_h ${CMAKE_CURRENT_BINARY_DIR}/mcui_gen/mcui_build_id.h)
set(mcui_build_id_txt ${CMAKE_BINARY_DIR}/zephyr/mcui_build_id.txt)
add_custom_target(mcui_m7_build_id ALL
  BYPRODUCTS ${mcui_build_id_h} ${mcui_build_id_txt}
  COMMAND ${CMAKE_COMMAND} -DOUT_H=${mcui_build_id_h} -DOUT_TXT=${mcui_build_id_txt}
          -P ${CMAKE_CURRENT_SOURCE_DIR}/cmake/build_id.cmake
  COMMENT "M7 firmware build id")
add_dependencies(app mcui_m7_build_id)
target_include_directories(app PRIVATE ${CMAKE_CURRENT_BINARY_DIR}/mcui_gen)

# The Verdin's DSI panel. include/cluster/ui_layout.h lays the design out for it;
# without this it lays it out for the AM62P's 1024x600 panel and display_m7.c's
# BUILD_ASSERT catches the mismatch with M7_FB_W x M7_FB_H.
target_compile_definitions(app PRIVATE CLUSTER_PANEL_1280X800)

if(CONFIG_MCUI_M7_SLINT)
  # The Slint runtime glue is shared with the R5F firmware verbatim.
  target_sources(app PRIVATE src/display_m7.c ${MCUI_FW_DIR}/src/display_slint.c)
endif()

# ---------------------------------------------------------------------------
# The Slint safety layer as a Rust staticlib, from ../fw/rust and
# ../fw/ui/safety.slint. Same crate, same UI, different target triple: the M7
# is thumbv7em-none-eabihf (Cortex-M7 with an FPv5-D16 FPU). The triple ships
# a precompiled core/alloc, so unlike the R5F build this needs no -Z build-std.
# ---------------------------------------------------------------------------
if(CONFIG_MCUI_M7_SLINT)
  find_program(CARGO cargo REQUIRED)
  if(NOT MCUI_SLINT_DIR AND DEFINED ENV{MCUI_SLINT_DIR})
    set(MCUI_SLINT_DIR "$ENV{MCUI_SLINT_DIR}")
  endif()
  if(NOT EXISTS "${MCUI_SLINT_DIR}/api/rs/slint/Cargo.toml")
    message(FATAL_ERROR "MCUI_M7_SLINT: MCUI_SLINT_DIR='${MCUI_SLINT_DIR}' is not a Slint checkout")
  endif()
  # Cargo.toml.in names the engine's crate (an optional dependency this
  # firmware does not enable); Cargo still reads its manifest.
  include(${MCUI_FW_DIR}/rust/hwlayer.cmake)
  set(CARGO_SRC "${MCUI_FW_DIR}/rust")
  set(SLINT_DIR "${MCUI_SLINT_DIR}")
  set(cargo_build_dir "${CMAKE_CURRENT_BINARY_DIR}/rust")
  set(cargo_target_dir "${cargo_build_dir}/target")
  set(RUST_TARGET thumbv7em-none-eabihf)
  set(slint_staticlib "${cargo_target_dir}/${RUST_TARGET}/release/libmcui_fw_slint.a")
  file(MAKE_DIRECTORY "${cargo_build_dir}")
  # The software renderer at full optimisation on the M7: its per-pixel loops
  # are where a full repaint's time goes, and the image has the room (FLASH
  # 71.7 % of 2 MiB at "s", 2026-11-04). The rest stays at "s".
  set(MCUI_RUST_PROFILE_EXTRA "[profile.release.package.i-slint-renderer-software]\nopt-level = 3\n\n[profile.release.package.i-slint-core]\nopt-level = 3\n\n[profile.release.package.zeno]\nopt-level = 3\n")
  string(REPLACE "\\n" "\n" MCUI_RUST_PROFILE_EXTRA "${MCUI_RUST_PROFILE_EXTRA}")
  configure_file("${CARGO_SRC}/Cargo.toml.in" "${cargo_build_dir}/Cargo.toml" @ONLY)
  set(SLINT_UI_FILE "${MCUI_FW_DIR}/ui/safety.slint")
  # The Verdin's DSI panel is 1280x800, so the same design is built against the
  # 1280x800 layout instead of the AM62P's 1024x600 one. This is the only
  # difference between the two safety layers, and the A53 producer is built
  # against the same directory.
  set(MCUI_LAYOUT_DIR "${MCUI_ROOT}/ui/1280x800")
  file(GLOB_RECURSE slint_rust_srcs CONFIGURE_DEPENDS
       "${CARGO_SRC}/src/*.rs" "${CARGO_SRC}/build.rs" "${MCUI_FW_DIR}/ui/*.slint"
       "${MCUI_LAYOUT_DIR}/*.slint")
  add_custom_command(
    OUTPUT "${slint_staticlib}"
    COMMAND ${CMAKE_COMMAND} -E env
            "CARGO_TARGET_DIR=${cargo_target_dir}"
            "SLINT_UI_FILE=${SLINT_UI_FILE}"
            "MCUI_LAYOUT_DIR=${MCUI_LAYOUT_DIR}"
            # the Verdin's M7 has the full FPv5-D16 FPU, not the target's
            # default single-precision one
            "RUSTFLAGS=-C target-cpu=cortex-m7"
            ${CARGO} build --release
            --target ${RUST_TARGET}
            --manifest-path "${cargo_build_dir}/Cargo.toml"
    DEPENDS ${slint_rust_srcs} "${cargo_build_dir}/Cargo.toml"
    WORKING_DIRECTORY "${cargo_build_dir}"
    COMMENT "cargo build mcui_fw_slint (${RUST_TARGET}, release)"
    VERBATIM)
  add_custom_target(mcui_m7_slint_build DEPENDS "${slint_staticlib}")
  add_dependencies(app mcui_m7_slint_build)
  target_link_libraries(app PRIVATE "${slint_staticlib}")
endif()

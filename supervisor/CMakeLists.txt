# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# Register this repository as a Zephyr module when built stand-alone
# (west workspace builds get it from the manifest).
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_supervisor LANGUAGES C)

target_sources(app PRIVATE src/main.c)

# Applications embedded into this image (see apps/).  On a fresh "SD card"
# the variants listed in CONFIG_MCUI_PROVISION_APPS are written out.
set(MCUI_APPS hello hello_v2 hello_abi2 gpu_demo
    t_memfault t_mmio t_nocap t_exit t_stackoverflow t_divzero)
set(MCUI_TAMPERED hello_badsig:hello:signature hello_badelf:hello:elf hello_badkey:hello:key)
# Rust/Slint apps need cargo, the aarch64-unknown-none target and a Slint checkout:
#   -DMCUI_RUST_APPS=slint_demo [-DMCUI_SLINT_DIR=<path>]
set(MCUI_RUST_APPS "cluster" CACHE STRING "Rust applications to build (apps/<name>)")
# More C applications, e.g. -DMCUI_EXTRA_APPS=<name> for one kept out of the list above
set(MCUI_EXTRA_APPS "" CACHE STRING "Additional C applications to embed (apps/<name>)")
list(APPEND MCUI_APPS ${MCUI_EXTRA_APPS})
add_subdirectory(core)

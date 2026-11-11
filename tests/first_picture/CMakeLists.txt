# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_test_first_picture)

# Compiled straight out of the R5F firmware: first_picture.c has no Zephyr and
# no MMIO in it precisely so that this works.
target_sources(app PRIVATE src/main.c ${MCUI_ROOT}/platform/fw/src/first_picture.c)
target_include_directories(app PRIVATE ${MCUI_ROOT}/platform/fw/src)

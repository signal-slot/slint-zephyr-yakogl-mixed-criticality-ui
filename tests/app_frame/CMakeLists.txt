# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_test_app_frame)

# The consumer under test is compiled straight out of the M7 firmware rather
# than copied here: app_frame.c has no Zephyr, no MMIO and no cache
# maintenance in it precisely so that this works, and testing a copy would
# only test the copy.
target_sources(app PRIVATE src/main.c ${MCUI_ROOT}/platform/fw_imx8mp/src/app_frame.c)
target_include_directories(app PRIVATE ${MCUI_ROOT}/platform/fw_imx8mp/src)

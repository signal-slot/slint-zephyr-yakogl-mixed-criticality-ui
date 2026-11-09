# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_test_compose)

# The compositor under test is compiled straight out of the M7 firmware, not
# copied here: testing a copy would only test the copy. It pulls in Zephyr for
# k_cycle_get_32() and the cache calls, both of which native_sim provides --
# the cache calls as no-ops, which is exactly right, because what they protect
# is invisible to a test either way.
target_sources(app PRIVATE src/main.c ${MCUI_ROOT}/platform/fw_imx8mp/src/compose.c)
target_include_directories(app PRIVATE ${MCUI_ROOT}/platform/fw_imx8mp/src)

# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_test_link_ring)

# Both ends are the real ones, compiled straight out of where they live: the
# producer is the Supervisor's (link_ring_core.c, the protocol half of its
# frame-ring link), the consumer is the M7 firmware's (app_frame.c decides
# what it takes, frame_policy.c what it does with it). Neither has Zephyr,
# MMIO or cache maintenance in it, for this purpose; a block of memory stands
# in for the M7's window.
target_sources(app PRIVATE
  src/main.c
  ${MCUI_ROOT}/supervisor/core/link_ring_core.c
  ${MCUI_ROOT}/platform/fw_imx8mp/src/app_frame.c
  ${MCUI_ROOT}/platform/fw_imx8mp/src/frame_policy.c
)
target_include_directories(app PRIVATE
  ${MCUI_ROOT}/supervisor/core
  ${MCUI_ROOT}/platform/fw_imx8mp/src
)

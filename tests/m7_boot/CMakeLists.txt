# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_test_m7_boot)

# The Supervisor's M7 start (m7_boot_core.c) over the frame-ring link's
# protocol half (link_ring_core.c), against the M7 firmware's own consumer
# (app_frame.c, frame_policy.c), as tests/link_ring has them. The hardware is
# a model in src/main.c; the staged image is one sdk/tools/m7split.py writes
# when this is built (gen_fixture.py), so the Python writer and the C reader
# are checked against each other.
set(fixture ${CMAKE_CURRENT_BINARY_DIR}/m7_fixture.h)
add_custom_command(
  OUTPUT ${fixture}
  COMMAND ${PYTHON_EXECUTABLE} -B ${CMAKE_CURRENT_LIST_DIR}/gen_fixture.py ${fixture}
  DEPENDS ${CMAKE_CURRENT_LIST_DIR}/gen_fixture.py ${MCUI_ROOT}/sdk/tools/m7split.py
  COMMENT "m7split.py: the staged M7 image for the test"
  VERBATIM)
add_custom_target(m7_boot_fixture DEPENDS ${fixture})
add_dependencies(app m7_boot_fixture)

target_sources(app PRIVATE
  src/main.c
  ${MCUI_ROOT}/supervisor/core/m7_boot_core.c
  ${MCUI_ROOT}/supervisor/core/link_ring_core.c
  ${MCUI_ROOT}/platform/fw_imx8mp/src/app_frame.c
  ${MCUI_ROOT}/platform/fw_imx8mp/src/frame_policy.c
)
target_include_directories(app PRIVATE
  ${MCUI_ROOT}/supervisor/core
  ${MCUI_ROOT}/platform/fw_imx8mp/src
  ${CMAKE_CURRENT_BINARY_DIR}
)

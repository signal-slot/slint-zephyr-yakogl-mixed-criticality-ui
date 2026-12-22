# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})
find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_test_pkg)
target_sources(app PRIVATE src/main.c)
# fixtures: sign a dummy payload at build time with the development key
set(FX ${PROJECT_BINARY_DIR}/fixtures)
file(MAKE_DIRECTORY ${FX})
file(WRITE ${FX}/payload.bin "not really an elf but 64 bytes of payload data.............")
file(WRITE ${FX}/app.json "{\"app_id\":\"fx\",\"version\":\"1.2.3\",\"capabilities\":[\"log\"],\"stack_bytes\":4096}")
set(TOOL ${MCUI_ROOT}/sdk/tools/pkgtool.py)
# a fixture key of its own, made in the build directory
set(KEY ${FX}/fx.pem)
if(NOT EXISTS ${KEY})
  execute_process(COMMAND ${PYTHON_EXECUTABLE} ${TOOL} keygen --out-key ${KEY} --out-pub ${FX}/fx.pub
    OUTPUT_QUIET COMMAND_ERROR_IS_FATAL ANY)
endif()
add_custom_command(OUTPUT ${FX}/good.pkg
  COMMAND ${PYTHON_EXECUTABLE} ${TOOL} sign --key ${KEY} --manifest ${FX}/app.json --elf ${FX}/payload.bin --out ${FX}/good.pkg
  DEPENDS ${TOOL} ${FX}/app.json ${FX}/payload.bin)
foreach(m signature elf manifest key)
  add_custom_command(OUTPUT ${FX}/bad_${m}.pkg
    COMMAND ${PYTHON_EXECUTABLE} ${TOOL} tamper --mode ${m} --in ${FX}/good.pkg --out ${FX}/bad_${m}.pkg
    DEPENDS ${FX}/good.pkg)
  generate_inc_file_for_target(app ${FX}/bad_${m}.pkg ${ZEPHYR_BINARY_DIR}/include/generated/fx_bad_${m}.inc)
endforeach()
generate_inc_file_for_target(app ${FX}/good.pkg ${ZEPHYR_BINARY_DIR}/include/generated/fx_good.inc)
execute_process(COMMAND ${PYTHON_EXECUTABLE} ${TOOL} header --pub ${FX}/fx.pub --name dev
  OUTPUT_FILE ${ZEPHYR_BINARY_DIR}/include/generated/fx_key.inc)

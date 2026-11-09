# SPDX-License-Identifier: Apache-2.0
#
# The board extension's early-init hook (GICv3 EOI mode after a kexec from
# Linux), compiled for the A53 target only.
#
# This is board.cmake, not CMakeLists.txt, on purpose: Zephyr adds only the
# primary board directory's CMakeLists.txt (boards/CMakeLists.txt uses
# BOARD_DIR, which for an extension is the upstream verdin_imx8mp directory),
# whereas kernel.cmake includes board.cmake from every directory in
# BOARD_DIRECTORIES, extensions included. Without this, board_a53.c is never
# compiled and every A53 image fails at the final link on
# board_early_init_hook.
if(CONFIG_BOARD_VERDIN_IMX8MP_MIMX8ML8_A53)
  zephyr_library_named(board_verdin_imx8mp_a53)
  zephyr_library_sources(${CMAKE_CURRENT_LIST_DIR}/board_a53.c)
endif()

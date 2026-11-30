# SPDX-License-Identifier: Apache-2.0
cmake_minimum_required(VERSION 3.20.0)

# Register this repository as a Zephyr module when built stand-alone
# (west workspace builds get it from the manifest).
get_filename_component(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/.. ABSOLUTE)
list(APPEND ZEPHYR_EXTRA_MODULES ${MCUI_ROOT})

find_package(Zephyr REQUIRED HINTS $ENV{ZEPHYR_BASE})
project(mcui_supervisor LANGUAGES C)

# The Zephyr patches of zephyr/patches.yml have to be in the tree this builds
# from: without 0001 an application takes a permission fault on a page its
# domain maps (the Verdin iMX95, 2026-11-30: the workspace was not patched and
# the cluster application faulted on its first return from a system call).
# -DMCUI_SKIP_ZEPHYR_PATCH_CHECK=ON builds without the check.
if(NOT MCUI_SKIP_ZEPHYR_PATCH_CHECK)
  file(GLOB mcui_zephyr_patches ${CMAKE_CURRENT_LIST_DIR}/../zephyr/patches/zephyr/*.patch)
  foreach(mcui_patch ${mcui_zephyr_patches})
    execute_process(COMMAND git apply --check --reverse ${mcui_patch}
                    WORKING_DIRECTORY ${ZEPHYR_BASE}
                    RESULT_VARIABLE mcui_patch_rc OUTPUT_QUIET ERROR_QUIET)
    if(NOT mcui_patch_rc EQUAL 0)
      get_filename_component(mcui_patch_name ${mcui_patch} NAME)
      message(FATAL_ERROR "Zephyr patch ${mcui_patch_name} is not applied in ${ZEPHYR_BASE}: "
                          "run scripts/apply-zephyr-patches.sh (or west patch apply). "
                          "-DMCUI_SKIP_ZEPHYR_PATCH_CHECK=ON builds without this check.")
    endif()
  endforeach()
endif()

target_sources(app PRIVATE src/main.c)

# memcpy, memmove and memset as the toolchain's C library has them when it is
# built for speed (CONFIG_MCUI_LIBC_FAST_MEM, core/Kconfig says why they are
# not what the image gets by itself). The compiler driver names the library
# its default multilib holds -- the one it links when the link line has no
# -Os -- and its two objects are taken out of it and linked as objects of
# the application: strong definitions the link meets first, which neither the
# size-built library nor a Rust archive's weak ones replace.
if(CONFIG_MCUI_LIBC_FAST_MEM)
  set(fast_mem_flags ${TOOLCHAIN_C_FLAGS})
  list(FILTER fast_mem_flags EXCLUDE REGEX "^-O")
  execute_process(
    COMMAND ${CMAKE_C_COMPILER} ${fast_mem_flags} -specs=picolibc.specs --print-file-name=libc.a
    OUTPUT_VARIABLE fast_mem_libc OUTPUT_STRIP_TRAILING_WHITESPACE RESULT_VARIABLE fast_mem_rc)
  if(NOT fast_mem_rc EQUAL 0 OR NOT IS_ABSOLUTE "${fast_mem_libc}" OR NOT EXISTS "${fast_mem_libc}")
    message(FATAL_ERROR
      "CONFIG_MCUI_LIBC_FAST_MEM: the toolchain names no speed-built C library "
      "('${fast_mem_libc}'); set CONFIG_MCUI_LIBC_FAST_MEM=n to build without its routines")
  endif()
  if(fast_mem_libc MATCHES "/space/")
    message(FATAL_ERROR
      "CONFIG_MCUI_LIBC_FAST_MEM: ${fast_mem_libc} is the size-built C library "
      "(its memcpy stores a byte at a time); set CONFIG_MCUI_LIBC_FAST_MEM=n")
  endif()
  set(fast_mem_dir ${CMAKE_CURRENT_BINARY_DIR}/fast_mem)
  set(fast_mem_objs ${fast_mem_dir}/memcpy.S.o ${fast_mem_dir}/memset.S.o)
  file(MAKE_DIRECTORY ${fast_mem_dir})
  add_custom_command(
    OUTPUT ${fast_mem_objs}
    COMMAND ${CMAKE_AR} x ${fast_mem_libc} memcpy.S.o memset.S.o
    # what the three names must be in those objects: memmove is memcpy.S.o's
    COMMAND ${CMAKE_COMMAND} -DNM=${CMAKE_NM} -DOBJS=memcpy.S.o$<SEMICOLON>memset.S.o
            -P ${CMAKE_CURRENT_LIST_DIR}/fast_mem_check.cmake
    WORKING_DIRECTORY ${fast_mem_dir}
    DEPENDS ${fast_mem_libc} ${CMAKE_CURRENT_LIST_DIR}/fast_mem_check.cmake
    COMMENT "memcpy, memmove, memset from ${fast_mem_libc}"
    VERBATIM)
  set_source_files_properties(${fast_mem_objs} PROPERTIES EXTERNAL_OBJECT TRUE GENERATED TRUE)
  target_sources(app PRIVATE ${fast_mem_objs})
endif()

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

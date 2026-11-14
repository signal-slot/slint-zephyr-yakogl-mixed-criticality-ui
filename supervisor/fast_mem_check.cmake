# SPDX-License-Identifier: Apache-2.0
#
# cmake -DNM=<nm> -DOBJS=<a.o;b.o> -P fast_mem_check.cmake
#
# The objects supervisor/CMakeLists.txt took out of the toolchain's C library
# (CONFIG_MCUI_LIBC_FAST_MEM) define memcpy, memmove and memset as global
# functions, each once. A toolchain whose library is laid out otherwise stops
# the build here and not at a link that quietly takes other routines.
set(found "")
foreach(obj ${OBJS})
  execute_process(COMMAND ${NM} -g --defined-only ${obj} OUTPUT_VARIABLE out RESULT_VARIABLE rc)
  if(NOT rc EQUAL 0)
    message(FATAL_ERROR "fast_mem_check: ${NM} ${obj} failed")
  endif()
  string(REGEX MATCHALL "[0-9a-f]+ T [A-Za-z_0-9]+" syms "${out}")
  foreach(s ${syms})
    string(REGEX REPLACE "^[0-9a-f]+ T " "" name "${s}")
    list(APPEND found ${name})
  endforeach()
endforeach()
list(SORT found)
if(NOT "${found}" STREQUAL "memcpy;memmove;memset")
  message(FATAL_ERROR
    "fast_mem_check: ${OBJS} define '${found}', not memcpy, memmove and memset; "
    "set CONFIG_MCUI_LIBC_FAST_MEM=n for this toolchain")
endif()

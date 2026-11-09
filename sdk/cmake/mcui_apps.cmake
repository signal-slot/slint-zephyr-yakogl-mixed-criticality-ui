# SPDX-License-Identifier: Apache-2.0
#
# In-tree application build: compiles an app plus the SDK runtime into a
# relocatable LLEXT object, signs it into a .pkg with pkgtool and embeds
# the result into the Supervisor image (for QEMU provisioning / tests).

set(MCUI_ROOT ${CMAKE_CURRENT_LIST_DIR}/../..)
set(MCUI_PKGTOOL ${MCUI_ROOT}/sdk/tools/pkgtool.py)
set(MCUI_SIGNING_KEY ${MCUI_ROOT}/sdk/keys/dev_ed25519.pem CACHE FILEPATH "Ed25519 private key used to sign packages")
# The default is this checkout's own development key, made on first use
# (sdk/tools/devkey.sh; never committed). A key given here is used as it is.
if(MCUI_SIGNING_KEY STREQUAL "${MCUI_ROOT}/sdk/keys/dev_ed25519.pem")
  execute_process(COMMAND ${MCUI_ROOT}/sdk/tools/devkey.sh ${MCUI_ROOT}/sdk/keys
    RESULT_VARIABLE mcui_devkey_rc OUTPUT_QUIET)
  if(NOT mcui_devkey_rc EQUAL 0)
    message(FATAL_ERROR "sdk/tools/devkey.sh could not make the development key")
  endif()
endif()
set(MCUI_KEYS_DIR ${MCUI_ROOT}/sdk/keys CACHE PATH "Directory of trusted public keys (*.pub)")
set(MCUI_PKG_OUT ${PROJECT_BINARY_DIR}/apps)
set(MCUI_INC_OUT ${ZEPHYR_BINARY_DIR}/include/generated/mcui_pkgs)
file(MAKE_DIRECTORY ${MCUI_PKG_OUT} ${MCUI_INC_OUT})
# Flags for code that runs inside the app domain: freestanding, and
# __ZEPHYR_USER__ so every syscall stub always traps (no z_impl_ references).
set(MCUI_APP_CFLAGS
  -Os -ffreestanding -fno-builtin -fno-tree-loop-distribute-patterns
  -fno-stack-protector -Wno-unused-parameter -D__ZEPHYR_USER__
  -I${MCUI_ROOT}/sdk/runtime)
# Slint checkout used by Rust apps (west workspace: modules/lib/slint)
if(NOT DEFINED MCUI_SLINT_DIR)
  if(DEFINED ENV{MCUI_SLINT_DIR})
    set(MCUI_SLINT_DIR $ENV{MCUI_SLINT_DIR})
  elseif(EXISTS ${ZEPHYR_BASE}/../modules/lib/slint/api/rs/slint)
    set(MCUI_SLINT_DIR ${ZEPHYR_BASE}/../modules/lib/slint)
  endif()
endif()

function(mcui_trusted_keys_header out)
  file(GLOB pubs ${MCUI_KEYS_DIR}/*.pub)
  set(content "/* generated from ${MCUI_KEYS_DIR} */\n")
  foreach(pub ${pubs})
    get_filename_component(kname ${pub} NAME_WE)
    execute_process(
      COMMAND ${PYTHON_EXECUTABLE} ${MCUI_PKGTOOL} header --pub ${pub} --name ${kname}
      OUTPUT_VARIABLE line RESULT_VARIABLE rc)
    if(NOT rc EQUAL 0)
      message(FATAL_ERROR "pkgtool header failed for ${pub}")
    endif()
    string(APPEND content "${line}")
  endforeach()
  file(WRITE ${out} "${content}")
  set_property(DIRECTORY APPEND PROPERTY CMAKE_CONFIGURE_DEPENDS ${pubs})
endfunction()

function(mcui_embed_pkg name path)
  generate_inc_file_for_target(app ${path} ${MCUI_INC_OUT}/${name}.pkg.inc)
  set_property(GLOBAL APPEND PROPERTY MCUI_EMBEDDED ${name})
endfunction()

function(mcui_add_app name srcdir)
  set(LLEXT_APPEND_FLAGS ${MCUI_APP_CFLAGS})
  add_llext_target(${name}_llext
    OUTPUT ${MCUI_PKG_OUT}/${name}.zephyr.llext
    SOURCES ${MCUI_ROOT}/sdk/runtime/runtime.c ${MCUI_ROOT}/lib/platform_core/ui_draw.c
            ${MCUI_ROOT}/lib/platform_core/ui_fonts.c ${srcdir}/main.c)
  # Zephyr's add_llext_target only has an order-only dependency between the
  # relocatable object and its OUTPUT, so an edited source does not refresh
  # the .llext on incremental builds.  Take the object directly instead.
  add_custom_command(
    OUTPUT ${MCUI_PKG_OUT}/${name}.llext
    COMMAND ${CMAKE_OBJCOPY} --strip-debug $<TARGET_FILE:${name}_llext_llext_lib> ${MCUI_PKG_OUT}/${name}.llext
    DEPENDS ${name}_llext_llext_lib $<TARGET_FILE:${name}_llext_llext_lib>
    COMMENT "Stripping ${name}.llext")
  add_custom_command(
    OUTPUT ${MCUI_PKG_OUT}/${name}.pkg
    COMMAND ${PYTHON_EXECUTABLE} ${MCUI_PKGTOOL} sign
      --key ${MCUI_SIGNING_KEY} --manifest ${srcdir}/app.json
      --elf ${MCUI_PKG_OUT}/${name}.llext --out ${MCUI_PKG_OUT}/${name}.pkg
    DEPENDS ${MCUI_PKG_OUT}/${name}.llext ${srcdir}/app.json ${MCUI_PKGTOOL}
    COMMENT "Signing ${name}.pkg")
  add_custom_target(${name}_pkg ALL DEPENDS ${MCUI_PKG_OUT}/${name}.pkg)
  mcui_embed_pkg(${name} ${MCUI_PKG_OUT}/${name}.pkg)
endfunction()

function(mcui_add_tampered name base mode)
  add_custom_command(
    OUTPUT ${MCUI_PKG_OUT}/${name}.pkg
    COMMAND ${PYTHON_EXECUTABLE} ${MCUI_PKGTOOL} tamper --mode ${mode}
      --in ${MCUI_PKG_OUT}/${base}.pkg --out ${MCUI_PKG_OUT}/${name}.pkg
    DEPENDS ${MCUI_PKG_OUT}/${base}.pkg ${base}_pkg
    COMMENT "Tampering ${base}.pkg (${mode}) -> ${name}.pkg")
  add_custom_target(${name}_pkg ALL DEPENDS ${MCUI_PKG_OUT}/${name}.pkg)
  mcui_embed_pkg(${name} ${MCUI_PKG_OUT}/${name}.pkg)
endfunction()

# Rust application (staticlib for aarch64-unknown-none) + C runtime, partially
# linked into one relocatable ELF with sdk/cmake/app_relocatable.ld.
function(mcui_add_rust_app name srcdir)
  if(NOT DEFINED MCUI_SLINT_DIR)
    message(FATAL_ERROR "mcui_add_rust_app(${name}): set MCUI_SLINT_DIR (Slint checkout)")
  endif()
  find_program(CARGO cargo REQUIRED)
  set(cargo_dir ${PROJECT_BINARY_DIR}/cargo/${name})
  file(MAKE_DIRECTORY ${cargo_dir})
  set(SRC ${srcdir})
  set(SLINT ${MCUI_SLINT_DIR})
  configure_file(${srcdir}/Cargo.toml.in ${cargo_dir}/Cargo.toml @ONLY)
  file(GLOB_RECURSE rust_inputs ${srcdir}/src/*.rs ${srcdir}/ui/*.slint ${srcdir}/build.rs)
  file(READ ${srcdir}/Cargo.toml.in cargo_toml)
  string(REGEX MATCH "name = \"([^\"]+)\"" _m "${cargo_toml}")
  string(REPLACE "-" "_" libname "${CMAKE_MATCH_1}")
  set(staticlib ${cargo_dir}/target/aarch64-unknown-none/release/lib${libname}.a)
  add_custom_command(
    OUTPUT ${staticlib}
    COMMAND ${CMAKE_COMMAND} -E env MCUI_APP_SRC=${srcdir} CARGO_TARGET_DIR=${cargo_dir}/target
      ${CARGO} build --quiet --release --target aarch64-unknown-none --manifest-path ${cargo_dir}/Cargo.toml
    DEPENDS ${rust_inputs} ${cargo_dir}/Cargo.toml
    COMMENT "cargo build ${name} (aarch64-unknown-none)")
  # C side: SDK runtime + syscall shim as one relocatable object
  set(LLEXT_APPEND_FLAGS ${MCUI_APP_CFLAGS})
  add_llext_target(${name}_rt
    OUTPUT ${MCUI_PKG_OUT}/${name}.rt.llext
    SOURCES ${MCUI_ROOT}/sdk/runtime/runtime.c ${MCUI_ROOT}/sdk/runtime/rust_shim.c
            ${MCUI_ROOT}/lib/platform_core/ui_draw.c ${MCUI_ROOT}/lib/platform_core/ui_fonts.c)
  add_custom_command(
    OUTPUT ${MCUI_PKG_OUT}/${name}.llext
    COMMAND ${CMAKE_LINKER} -r -T ${MCUI_ROOT}/sdk/cmake/app_relocatable.ld
      -o ${MCUI_PKG_OUT}/${name}.full.llext $<TARGET_FILE:${name}_rt_llext_lib> ${staticlib}
    COMMAND ${CMAKE_OBJCOPY} --strip-debug ${MCUI_PKG_OUT}/${name}.full.llext ${MCUI_PKG_OUT}/${name}.llext
    DEPENDS ${name}_rt_llext_lib $<TARGET_FILE:${name}_rt_llext_lib> ${staticlib} ${MCUI_ROOT}/sdk/cmake/app_relocatable.ld
    COMMENT "Linking ${name}.llext (Rust + runtime)")
  add_custom_command(
    OUTPUT ${MCUI_PKG_OUT}/${name}.pkg
    COMMAND ${PYTHON_EXECUTABLE} ${MCUI_PKGTOOL} sign
      --key ${MCUI_SIGNING_KEY} --manifest ${srcdir}/app.json
      --elf ${MCUI_PKG_OUT}/${name}.llext --out ${MCUI_PKG_OUT}/${name}.pkg
    DEPENDS ${MCUI_PKG_OUT}/${name}.llext ${srcdir}/app.json ${MCUI_PKGTOOL}
    COMMENT "Signing ${name}.pkg")
  add_custom_target(${name}_pkg ALL DEPENDS ${MCUI_PKG_OUT}/${name}.pkg)
  mcui_embed_pkg(${name} ${MCUI_PKG_OUT}/${name}.pkg)
endfunction()

function(mcui_finalize_embedded)
  get_property(names GLOBAL PROPERTY MCUI_EMBEDDED)
  set(src ${CMAKE_CURRENT_BINARY_DIR}/embedded_pkgs.c)
  set(c "/* generated */\n#include \"supervisor.h\"\n#include <string.h>\n")
  foreach(n ${names})
    string(APPEND c "static const uint8_t pkg_${n}[] = {\n#include \"mcui_pkgs/${n}.pkg.inc\"\n};\n")
  endforeach()
  string(APPEND c "const struct embedded_pkg mcui_embedded_pkgs[] = {\n")
  foreach(n ${names})
    string(APPEND c "\t{ \"${n}\", pkg_${n}, sizeof(pkg_${n}) },\n")
  endforeach()
  string(APPEND c "};\nconst size_t mcui_embedded_pkgs_count = ARRAY_SIZE(mcui_embedded_pkgs);\n")
  string(APPEND c "const struct embedded_pkg *embedded_pkg_find(const char *name)\n{\n")
  string(APPEND c "\tfor (size_t i = 0; i < mcui_embedded_pkgs_count; i++) {\n")
  string(APPEND c "\t\tif (strcmp(mcui_embedded_pkgs[i].name, name) == 0) {\n\t\t\treturn &mcui_embedded_pkgs[i];\n\t\t}\n\t}\n\treturn NULL;\n}\n")
  file(WRITE ${src} "${c}")
  target_sources(app PRIVATE ${src})
endfunction()

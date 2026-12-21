# SPDX-License-Identifier: Apache-2.0
#
# Where the hardware composition engine is (https://github.com/signal-slot/hwlayer-manager,
# pinned in west.yml): MCUI_HWLAYER_DIR (CMake or environment), else the
# west workspace's modules/lib/hwlayer-manager. Sets HWLAYER_DIR, used by
# Cargo.toml.in (the crate composition-ffi) and for the C header.
if(NOT MCUI_HWLAYER_DIR AND DEFINED ENV{MCUI_HWLAYER_DIR})
  set(MCUI_HWLAYER_DIR "$ENV{MCUI_HWLAYER_DIR}")
endif()
if(NOT MCUI_HWLAYER_DIR AND WEST_TOPDIR)
  set(MCUI_HWLAYER_DIR "${WEST_TOPDIR}/modules/lib/hwlayer-manager")
endif()
if(NOT EXISTS "${MCUI_HWLAYER_DIR}/crates/composition-ffi/Cargo.toml" OR
   NOT EXISTS "${MCUI_HWLAYER_DIR}/backends/twoplane/ce_twoplane.c")
  message(FATAL_ERROR "MCUI_HWLAYER_DIR='${MCUI_HWLAYER_DIR}' is not a hwlayer-manager checkout with backends/twoplane "
                      "(west update fetches it into modules/lib/hwlayer-manager)")
endif()
set(HWLAYER_DIR "${MCUI_HWLAYER_DIR}")

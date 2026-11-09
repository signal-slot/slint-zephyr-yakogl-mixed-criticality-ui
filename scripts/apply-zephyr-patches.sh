#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Apply the Zephyr patches listed in zephyr/patches.yml (`west patch apply`,
# run from inside the west workspace), and third_party/zephyr-lang-rust-patches/
# *.patch to the Rust language module when that module is present (idempotent).
set -e
here=$(cd "$(dirname "$0")/.." && pwd)
zephyr=${ZEPHYR_BASE:-${ZEPHYR_WORKSPACE:?set ZEPHYR_WORKSPACE or ZEPHYR_BASE}/zephyr}
# west patch refuses a patch whose sha256 differs and skips none on its own:
# test whether each is applied already, so a second run is harmless.
cd "$zephyr"
pending=0
for p in "$here"/zephyr/patches/zephyr/*.patch; do
  if git apply --check --reverse "$p" >/dev/null 2>&1; then
    echo "already applied: $(basename "$p")"
  else
    pending=1
  fi
done
if [ "$pending" = 1 ]; then
  (cd "$here" && west patch apply)
fi

rust=${ZEPHYR_WORKSPACE:-$(dirname "$zephyr")}/modules/lang/rust
if [ -d "$rust/.git" ]; then
  cd "$rust"
  for p in "$here"/third_party/zephyr-lang-rust-patches/*.patch; do
    [ -e "$p" ] || continue
    if git apply --check --reverse "$p" >/dev/null 2>&1; then
      echo "already applied: $(basename "$p")"
    else
      git apply "$p" && echo "applied: $(basename "$p")"
    fi
  done
else
  echo "zephyr-lang-rust is not in the workspace; skipping its patches"
fi

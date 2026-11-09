#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Cross-build tools/frame_pub.c for the board and, unless told not to, copy it
# there.
#
#   BOARD_HOST=torizon@<board> platform/fw_imx8mp/scripts/build_frame_pub.sh \
#       [output file] [--no-copy]
#
# frame_pub stands in for the A53 rich UI: it publishes frames into the same
# frame ring the A53 will use, from Linux, so the M7's consumer can be
# exercised before that image exists. docs/step5-frame-ring.md is the runbook.
#
# Statically linked, because Torizon OS is a minimal image and this must not
# depend on whatever libc happens to be in it. One binary, no arguments to get
# wrong, which matters when someone else has to run it.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}
OUT=$MCUI_ROOT/build/frame_pub
COPY=yes
for arg in "$@"; do
	case "$arg" in
	--no-copy) COPY=no ;;
	--*) echo "unknown option '$arg'" >&2; exit 2 ;;
	*) OUT=$arg ;;
	esac
done

# The board is aarch64 Linux, which is neither the Zephyr SDK's bare-metal
# aarch64 nor the host compiler.
CC=${CC:-}
if [ -z "$CC" ]; then
	for c in aarch64-linux-gnu-gcc aarch64-unknown-linux-gnu-gcc aarch64-linux-musl-cc; do
		if command -v "$c" >/dev/null 2>&1; then
			CC=$c
			break
		fi
	done
fi
: "${CC:?no aarch64 Linux cross compiler found; set CC (tried aarch64-linux-gnu-gcc, aarch64-unknown-linux-gnu-gcc, aarch64-linux-musl-cc)}"

mkdir -p "$(dirname "$OUT")"
echo "### $CC -> $OUT"
"$CC" -static -O2 -Wall -Wextra -std=c11 -D_DEFAULT_SOURCE \
	-I "$MCUI_ROOT/include" \
	-o "$OUT" "$MCUI_ROOT/platform/fw_imx8mp/tools/frame_pub.c"
file "$OUT" 2>/dev/null || ls -l "$OUT"

if [ "$COPY" = yes ]; then
	echo "### scp -> $HOST:/home/torizon/frame_pub"
	scp -o BatchMode=yes "$OUT" "$HOST:/home/torizon/frame_pub"
	echo "on the board:  sudo ./frame_pub -n 100"
fi

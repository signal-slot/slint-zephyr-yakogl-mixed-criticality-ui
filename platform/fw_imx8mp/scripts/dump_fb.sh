#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Read one of the M7's framebuffers out of DDR through Linux and save a PNG.
#
#   BOARD_PW=<sudo password> BOARD_HOST=torizon@<board> \
#       platform/fw_imx8mp/scripts/dump_fb.sh safety|app|scanout0|scanout1|shown|ring \
#           <out.png> [temp dir]
#
# `shown` is the buffer the LCDIF is scanning right now, as the firmware read
# the address back out of the hardware -- so a dump of it is a dump of the
# picture on the panel, taken without looking at the panel.
#
# `ring` is the last frame the M7 accepted from the A53. On the in-place path
# the two are the same buffer, which is the point: the M7 blends into the
# frame it was given and scans that out, so nothing is copied. Dumping both
# and finding one address is the evidence that it did.
#
# The buffers live in the no-map carveout the HMP overlay reserves, so
# they are not System RAM and /dev/mem may map them. mmio_rd (the driver repo's
# tools/kexec-zephyr/mmio_rd.c, on the board as ~/mmio_rd) reads them a word at
# a time into a raw stream; fb_to_png.py turns that into a picture.
#
# The addresses are not hard-coded here: they are read from the running
# firmware's status block, which publishes every one of them (src/m7_mem.h).
# That is deliberate -- the map has moved once already, when the second
# scan-out buffer was added.
set -e

MCUI_ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/../../.." && pwd)
WHICH=${1:?usage: dump_fb.sh safety|app|scanout0|scanout1|shown|ring <out.png> [temp dir]}
OUT=${2:?usage: dump_fb.sh safety|app|scanout0|scanout1|shown|ring <out.png> [temp dir]}
TMP=${3:-$(dirname "$OUT")}
HOST=${HOST:-${BOARD_HOST:?set BOARD_HOST=torizon@<board>}}
: "${BOARD_PW:?set BOARD_PW to the board sudo password}"

case "$WHICH" in
safety)   FIELD=fb_safety ;;
app|base) FIELD=fb_app ;;
scanout0) FIELD=fb_scanout0 ;;
scanout1) FIELD=fb_scanout1 ;;
shown)    FIELD=lcdif_fb ;;
ring)     FIELD=ring_pa ;;
*) echo "unknown buffer '$WHICH'" >&2; exit 1 ;;
esac

ADDR=$(BOARD_PW="$BOARD_PW" HOST="$HOST" "$(dirname -- "$0")/status.sh" |
	awk -v f="$FIELD" '$1 == f { print $2 }')
# Anywhere in the M7 carveout: 32 MiB at 0x8000_0000 today, 64 MiB planned, and
# on the in-place path the address comes from a frame the A53 named, not from
# this firmware's own map.
case "$ADDR" in
0x8[0-3]*) ;;
*) echo "status block gave no usable $FIELD ('$ADDR'): is the firmware running?" >&2
   exit 1 ;;
esac
echo "$WHICH -> $FIELD = $ADDR"

WORDS=$((1280 * 800))
RAW=$TMP/$WHICH.raw

# The password reaches sudo on stdin of the remote shell, never on its command
# line, so it stays out of the board's process list.
printf '%s\n' "$BOARD_PW" | ssh -o BatchMode=yes "$HOST" \
	"sudo -S -p '' ./mmio_rd $ADDR $WORDS raw" > "$RAW"
ls -l "$RAW"
python3 "$MCUI_ROOT/platform/fw_imx8mp/scripts/fb_to_png.py" "$RAW" "$OUT"

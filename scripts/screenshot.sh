#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Take a PNG screenshot of a QEMU started with run-qemu.sh --headless-gui.
#   scripts/screenshot.sh out.png [monitor host:port]
set -euo pipefail
OUT=${1:?out.png}; MON=${2:-127.0.0.1:4455}
PPM=$(mktemp --suffix=.ppm)
printf 'screendump %s\n' "$PPM" | timeout 5 bash -c "exec 3<>/dev/tcp/${MON/:/\/}; cat >&3; sleep 1" || true
sleep 1
if command -v magick >/dev/null; then magick "$PPM" "$OUT"; else python3 -c "from PIL import Image; Image.open('$PPM').save('$OUT')"; fi
rm -f "$PPM"; echo "wrote $OUT"

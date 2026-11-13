#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# The slot payload of the SBL route: the Supervisor image for yakogl's
# second-stage loader on boot1.
#
#   sbl/tools/slot-payload.sh <yakogl checkout> <Supervisor build directory> <out.img>
#
# The Supervisor built with sbl.conf does not clear its own .bss
# (CONFIG_MCUI_BSS_CLEARED_BY_LOADER): the loader does, with the caches on,
# while it reads. This script is where the two meet: it takes the range from
# the ELF (the image's last byte to __bss_end) and has the loader clear it
# (--clear-after), and it leaves the image's long zero runs out of the stored
# bytes (--split-zeros; the Supervisor's app partitions are 10.9 MB of zeros
# in zephyr.bin). It refuses an image that was not built for it, and reads the
# payload back against zephyr.bin.
set -euo pipefail
YK=$(cd "${1:?usage: $0 <yakogl checkout> <Supervisor build directory> <out.img>}" && pwd -P)
SUP=$(cd "${2:?usage: $0 <yakogl checkout> <Supervisor build directory> <out.img>}" && pwd -P)
OUT=${3:?usage: $0 <yakogl checkout> <Supervisor build directory> <out.img>}
# The slot file's sectors and the loader's staging buffer (the loader's
# CONFIG_BOOT_STAGE2_SECTOR, _END_SECTOR and _STAGING)
SECTOR=${SLOT_SECTOR:-21073376}
END_SECTOR=${SLOT_END_SECTOR:-21204448}
STAGING=${SLOT_STAGING:-0x91000000}
LOAD=0x82000000
ELF=$SUP/zephyr/zephyr.elf
BIN=$SUP/zephyr/zephyr.bin

grep -q '^CONFIG_SKIP_BSS_CLEAR=y' "$SUP/zephyr/.config" ||
	{ echo "slot-payload: $SUP was not built with sbl.conf (CONFIG_SKIP_BSS_CLEAR is not set)" >&2; exit 1; }
sym() { readelf -sW "$ELF" | awk -v n="$1" '$8 == n && !done { print "0x" $2; done = 1 }'; }
bss_start=$(sym __bss_start) bss_end=$(sym __bss_end)
[ -n "$bss_start" ] && [ -n "$bss_end" ] || { echo "slot-payload: no __bss_start/__bss_end in $ELF" >&2; exit 1; }
image_end=$((LOAD + $(stat -c %s "$BIN")))
# .bss follows the image; what lies between the two (alignment) is cleared too
[ $((bss_start)) -ge "$image_end" ] ||
	{ printf 'slot-payload: __bss_start 0x%x is inside the image (ends 0x%x)\n' $((bss_start)) "$image_end" >&2; exit 1; }
clear=$((bss_end - image_end))
printf 'slot-payload: image 0x%x..0x%x, .bss 0x%x..0x%x: the loader clears %d bytes after the image\n' \
	$((LOAD)) "$image_end" $((bss_start)) $((bss_end)) "$clear"

args=(--zephyr "$BIN" --load $LOAD --sector "$SECTOR" --end-sector "$END_SECTOR" --staging "$STAGING")
python3 "$YK/tools/am62p-mkboot.py" stage2img "${args[@]}" --split-zeros 65536 --clear-after "$clear" \
	--name showcase-sbl --compress none -o "$OUT"
# the parts and the zero ranges are read from the header and put together again against zephyr.bin
python3 "$YK/tools/am62p-mkboot.py" stage2check "${args[@]}" "$OUT"
sha256sum "$OUT"

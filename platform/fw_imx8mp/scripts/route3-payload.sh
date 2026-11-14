#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# The payload of route 3's power-on boot on the Verdin iMX8M Plus: what
# yakogl's second-stage loader puts in DDR before it jumps to the Supervisor.
#
#   platform/fw_imx8mp/scripts/route3-payload.sh <yakogl checkout> \
#       <Supervisor build directory> <M7 firmware build directory> <out directory>
#
# Two builds meet here, and a loader that was built for neither:
#
#   the Supervisor   verdin_imx8mp/mimx8ml8/a53/direct with route3.conf (and
#                    richui.conf): linked at the loader's load address, its
#                    .bss left for the loader to clear
#                    (CONFIG_MCUI_BSS_CLEARED_BY_LOADER), the M7 expected at
#                    CONFIG_MCUI_M7_BLOB_ADDR
#   the M7 firmware  platform/fw_imx8mp, built to take the panel at its start
#                    (CONFIG_MCUI_M7_TAKEOVER_AT_BOOT): nothing on this route
#                    sets its takeover knob later
#
# The payload is a version-3 image of yakogl's loader (tools/am62p-mkboot.py
# stage2img; the header is driver/samples/zephyr/boot_stage2/loader/src/
# lib.rs): the Supervisor cut at its long zero runs into parts, the bytes
# from the image's end to __bss_end as zeros the loader clears, and one more
# segment, the M7's image as sdk/tools/m7split.py's blob, at the address the
# Supervisor reads it from. The loader places segments only inside its own
# region, the Supervisor's RAM, which is why the M7's image is a staged blob
# and not its ELF's segments at 0x8000_0000: the Supervisor copies it there
# (supervisor/core/m7_boot.c).
#
# Everything is read from the two builds; nothing is typed twice. The script
# refuses a pair that was not built for this route, and reads the payload
# back the way the loader will (stage2check: every part and the M7 segment
# against the files they were made from).
#
# What it does not make: the boot-partition image. The loader has to be
# built with this payload linked in, and the result put in U-Boot proper's
# place in the board's own boot image, which needs a dump of the board's
# boot0. The commands are printed at the end.
set -euo pipefail
usage="usage: $0 <yakogl checkout> <Supervisor build directory> <M7 build directory> <out directory>"
YK=$(cd "${1:?$usage}" && pwd -P)
SUP=$(cd "${2:?$usage}" && pwd -P)
M7=$(cd "${3:?$usage}" && pwd -P)
mkdir -p "${4:?$usage}"
OUT=$(cd "$4" && pwd -P)
HERE=$(cd "$(dirname "$0")" && pwd -P)
ROOT=$(cd "$HERE/../../.." && pwd -P)
# The loader's region ends where the GPU carve-out begins: its
# CONFIG_BOOT_STAGE2_REGION_END for this board.
REGION_END=${ROUTE3_REGION_END:-0x58000000}
# deflate is what yakogl's route-3 payloads were; lz4 unpacks faster and is larger
COMPRESS=${ROUTE3_COMPRESS:-deflate}
# What U-Boot proper's slot in the board's boot image holds, by the layout
# yakogl read from the board (docs/notes/imx8mp-direct-boot.md): the boot
# partition up to U-Boot's environment (0x3FDE00), less the FIT at 0x58000
# with its 0x3000 of headers, TF-A (0xaa68) and the devicetree (0x14408).
# The loader and this payload share it. x2-mkflash.py is the judge; this is
# the arithmetic, to say early that a payload cannot fit.
SLOT_BYTES=${ROUTE3_SLOT_BYTES:-$((0x3FDE00 - 0x58000 - 0x3000 - 0xaa68 - 0x14408))}

fail() { echo "route3-payload: $*" >&2; exit 1; }
cfg() { sed -n "s/^$2=//p" "$1/zephyr/.config" | tr -d '"'; }

ELF=$SUP/zephyr/zephyr.elf
BIN=$SUP/zephyr/zephyr.bin
[ -f "$BIN" ] && [ -f "$ELF" ] || fail "$SUP is not a Supervisor build (no zephyr/zephyr.bin)"
[ "$(cfg "$SUP" CONFIG_MCUI_M7_BOOT)" = y ] ||
	fail "$SUP was not built with route3.conf (CONFIG_MCUI_M7_BOOT is not set): it would start no M7"
[ "$(cfg "$SUP" CONFIG_SKIP_BSS_CLEAR)" = y ] ||
	fail "$SUP was not built with route3.conf (CONFIG_SKIP_BSS_CLEAR is not set)"
LOAD=$(cfg "$SUP" CONFIG_SRAM_BASE_ADDRESS)
BLOB_ADDR=$(cfg "$SUP" CONFIG_MCUI_M7_BLOB_ADDR)
BLOB_MAX=$(cfg "$SUP" CONFIG_MCUI_M7_BLOB_MAX)
[ -n "$LOAD" ] && [ -n "$BLOB_ADDR" ] && [ -n "$BLOB_MAX" ] || fail "no load or M7 image address in $SUP/zephyr/.config"

M7_ELF=$M7/zephyr/zephyr.elf
[ -f "$M7_ELF" ] || fail "$M7 is not an M7 firmware build (no zephyr/zephyr.elf)"
[ "$(cfg "$M7" CONFIG_MCUI_M7_TAKEOVER_AT_BOOT)" = y ] ||
	fail "$M7 was built without CONFIG_MCUI_M7_TAKEOVER_AT_BOOT: that M7 never touches the panel on this route"
[ "$(cfg "$M7" CONFIG_MCUI_M7_SLINT)" = y ] || fail "$M7 has no safety layer (CONFIG_MCUI_M7_SLINT)"

# The M7's image as the blob the Supervisor loads, read back against the ELF.
python3 -B "$ROOT/sdk/tools/m7split.py" "$M7_ELF" "$OUT" > /dev/null
python3 -B "$ROOT/sdk/tools/m7split.py" --check "$OUT/m7_boot.img" "$M7_ELF"
blob_bytes=$(stat -c %s "$OUT/m7_boot.img")
[ "$blob_bytes" -le $((BLOB_MAX)) ] ||
	fail "m7_boot.img is $blob_bytes bytes, over the Supervisor's CONFIG_MCUI_M7_BLOB_MAX $BLOB_MAX"

# The Supervisor's footprint: the image, its .bss and what follows it up to
# the kernel's last byte (noinit: the UI heap, the stacks).
sym() { readelf -sW "$ELF" | awk -v n="$1" '$8 == n && !done { print "0x" $2; done = 1 }'; }
bss_start=$(sym __bss_start) bss_end=$(sym __bss_end) ram_end=$(sym z_mapped_end)
[ -n "$bss_start" ] && [ -n "$bss_end" ] && [ -n "$ram_end" ] ||
	fail "no __bss_start/__bss_end/z_mapped_end in $ELF"
image_end=$((LOAD + $(stat -c %s "$BIN")))
[ $((bss_start)) -ge "$image_end" ] ||
	fail "$(printf '__bss_start 0x%x is inside the image (ends 0x%x)' $((bss_start)) "$image_end")"
clear=$((bss_end - image_end))
printf 'route3-payload: Supervisor 0x%x..0x%x, .bss 0x%x..0x%x (the loader clears %d bytes after the image), footprint to 0x%x\n' \
	$((LOAD)) "$image_end" $((bss_start)) $((bss_end)) "$clear" $((ram_end))
# The M7 segment: inside the loader's region, above the Supervisor. The
# loader checks the same (and am62p-mkboot.py the overlap); said here first,
# in this route's words.
[ $((BLOB_ADDR)) -ge $((ram_end)) ] ||
	fail "$(printf 'the M7 image at 0x%x is inside the Supervisor (to 0x%x): move CONFIG_MCUI_M7_BLOB_ADDR' $((BLOB_ADDR)) $((ram_end)))"
[ $((BLOB_ADDR + blob_bytes)) -le $((REGION_END)) ] ||
	fail "$(printf 'the M7 image 0x%x + %d runs past the loader region (0x%x)' $((BLOB_ADDR)) "$blob_bytes" $((REGION_END)))"
printf 'route3-payload: M7 image 0x%x..0x%x (%d bytes), %d KiB above the Supervisor, %d KiB below the region end 0x%x\n' \
	$((BLOB_ADDR)) $((BLOB_ADDR + blob_bytes)) "$blob_bytes" $(((BLOB_ADDR - ram_end) / 1024)) \
	$(((REGION_END - BLOB_ADDR - blob_bytes) / 1024)) $((REGION_END))

IMG=$OUT/stage2-showcase-route3.img
# --sector/--end-sector bound a payload read from the eMMC user area. This
# one is linked into the loader, so the range is only made wide enough not
# to be the limit; the slot below is.
args=(--zephyr "$BIN" --load "$LOAD" --segment "$OUT/m7_boot.img@$BLOB_ADDR" --sector 64 --end-sector 65536)
python3 "$YK/tools/am62p-mkboot.py" stage2img "${args[@]}" --split-zeros 65536 --clear-after "$clear" \
	--name showcase-route3 --compress "$COMPRESS" -o "$IMG" > "$OUT/stage2img.log"
# the parts, the zero ranges and the M7 segment, read from the header and compared with the files
python3 "$YK/tools/am62p-mkboot.py" stage2check "${args[@]}" "$IMG" | grep -v "^  write: dd" | sed "s/, staging 0x[0-9a-f]*//"
img_bytes=$(stat -c %s "$IMG")
printf 'route3-payload: %s: %d bytes (%s); the loader and it share %d bytes of the boot image: %d left for the loader\n' \
	"$IMG" "$img_bytes" "$COMPRESS" "$SLOT_BYTES" $((SLOT_BYTES - img_bytes))
[ "$img_bytes" -lt "$SLOT_BYTES" ] ||
	fail "the payload alone is over what the boot image holds for the loader ($SLOT_BYTES bytes)"
sha256sum "$IMG" "$OUT/m7_boot.img"
cat <<END
route3-payload: next, with yakogl's tree and the board's own boot image (not made here):
  west build -b verdin_imx8mp/mimx8ml8/a53 -d <loader build> $YK/driver/samples/zephyr/boot_stage2 -- \\
      -DBOOT_STAGE2_PAYLOAD=$IMG
  $YK/tools/x2-mkflash.py build --base <the board's boot0 dump> --bl33 <loader build>/zephyr/zephyr.bin \\
      --limit 0x3FDE00 -o <boot image>
END

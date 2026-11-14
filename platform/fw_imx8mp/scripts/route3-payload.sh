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
# The compression is chosen here, per segment, for the unpack time. On the
# board (2026-11-15, system counter) the loader inflated the Supervisor's
# 8.94 MB at 72.9 MB/s (122.6 ms) and the M7's 1.55 MB at 69.3 MB/s
# (22.3 ms): 145 of the 180 ms between its entry and its jump. Its LZ4
# decoder has no Huffman stage and runs several times faster, for more
# stored bytes, and the loader with this payload linked in has to fit the
# boot image below U-Boot's environment. So the script makes the candidates
# from the fastest to the smallest (both LZ4; the Supervisor LZ4 and the M7
# deflate; the reverse; both deflate), and keeps the first one that leaves
# the margin below; when none does it says what each needs and writes no
# payload. ROUTE3_COMPRESS=<image>[+<m7>] (deflate, lz4 or none each) asks
# for one combination, which must fit as well.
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
# auto: the fastest combination that fits (the header comment); or one
# combination, <image>[+<m7>]
COMPRESS=${ROUTE3_COMPRESS:-auto}
# What the loader may be, by the layout yakogl's x2-mkflash.py writes from
# the board's own boot image (yakogl docs/notes/imx8mp-direct-boot.md): the
# boot partition up to U-Boot's environment (0x3FDE00); the FIT at 0x58000
# with 0x3000 of headers; then the loader (BL33), TF-A (0xaa68 bytes) and
# the devicetree (0x14408), each on a 4 KiB boundary. The devicetree must end
# at or below the limit, so the loader, rounded up to 4 KiB, has
#   0x3FDE00 - 0x58000 - 0x3000 - 0xb000 - 0x14408 = 0x3839f8, whole pages: 0x383000
# (3,682,304 bytes). x2-mkflash.py is the judge; this is the same
# arithmetic, to refuse a payload before a loader is built with it.
BOOT_LIMIT=${ROUTE3_BOOT_LIMIT:-0x3FDE00}
ATF_BYTES=${ROUTE3_ATF_BYTES:-0xaa68}
FDT_BYTES=${ROUTE3_FDT_BYTES:-0x14408}
LOADER_MAX=$(((BOOT_LIMIT - 0x58000 - 0x3000 - ((ATF_BYTES + 0xfff) & ~0xfff) - FDT_BYTES) & ~0xfff))
# The loader's own bytes, in front of the payload in its zephyr.bin (the
# payload is its last section, on a 64-byte boundary, and one byte follows
# it). 82,524 on the build that ran on 2026-11-15 and 79,452 on the one
# before: the larger, rounded up to 4 KiB.
LOADER_OWN=${ROUTE3_LOADER_OWN:-86016}
# The margin a combination must leave to be chosen: this script does not
# build the loader, so its own bytes above are an estimate that has moved by
# 3 KiB between two builds, and its page rounding hides up to 4 KiB more.
# 16 KiB is five times the first and leaves the second aside; a candidate
# that fits by less is not taken, the next smaller one is.
MARGIN=${ROUTE3_MARGIN:-16384}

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
# to be the limit; the loader's room in the boot image is.
base=(--zephyr "$BIN" --load "$LOAD" --sector 64 --end-sector 65536)
case $COMPRESS in
auto) combos="lz4+lz4 lz4+deflate deflate+lz4 deflate+deflate" ;;
*+*) combos=$COMPRESS ;;
*) combos=$COMPRESS+$COMPRESS ;;
esac
for c in $combos; do
	case ${c%+*}/${c#*+} in
	deflate/deflate | deflate/lz4 | deflate/none | lz4/deflate | lz4/lz4 | lz4/none | none/deflate | none/lz4 | none/none) ;;
	*) fail "ROUTE3_COMPRESS=$COMPRESS: give auto, or <image>[+<m7>] with deflate, lz4 or none for each" ;;
	esac
done
room=$((LOADER_MAX - LOADER_OWN))
printf 'route3-payload: the loader may be %d bytes in the boot image (limit 0x%x), about %d of them its own: %d for the payload, %d kept as margin\n' \
	"$LOADER_MAX" $((BOOT_LIMIT)) "$LOADER_OWN" "$room" "$MARGIN"
chosen= report=
for c in $combos; do
	args=("${base[@]}" --segment "$OUT/m7_boot.img@$BLOB_ADDR:${c#*+}")
	python3 "$YK/tools/am62p-mkboot.py" stage2img "${args[@]}" --split-zeros 65536 --clear-after "$clear" \
		--name showcase-route3 --compress "${c%+*}" -o "$IMG.$c" > "$OUT/stage2img.$c.log" ||
		fail "am62p-mkboot.py stage2img failed for $c: $OUT/stage2img.$c.log"
	n=$(stat -c %s "$IMG.$c")
	line=$(printf '%-16s %8d bytes, %7d to spare' "$c" "$n" $((room - n)))
	if [ $((room - n)) -ge "$MARGIN" ] && [ -z "$chosen" ]; then
		chosen=$c
		line="$line: chosen"
	elif [ $((room - n)) -lt 0 ]; then
		line="$line: does not fit"
	elif [ -z "$chosen" ]; then
		line="$line: fits, by less than the margin"
	fi
	printf 'route3-payload:   image+m7 %s\n' "$line"
	report="$report
  $line"
	# the candidates after the chosen one are smaller and slower: not made
	[ -z "$chosen" ] || break
done
if [ -z "$chosen" ]; then
	rm -f "$IMG" "$IMG".*+* "$OUT"/stage2img.*+*.log "$OUT/stage2img.log"
	fail "no payload fits the boot image: the loader may be $LOADER_MAX bytes (the boot image's limit $(printf '0x%x' $((BOOT_LIMIT))) less the SPL, the FIT's headers, TF-A and the devicetree), about $LOADER_OWN of them its own, and a payload must leave $MARGIN more (ROUTE3_MARGIN):$report
A smaller Supervisor or M7 image is needed (the application packages and the precompiled shader table are the large parts), or a boot partition whose environment is further up (ROUTE3_BOOT_LIMIT)."
fi
mv "$IMG.$chosen" "$IMG"
mv "$OUT/stage2img.$chosen.log" "$OUT/stage2img.log"
rm -f "$IMG".*+* "$OUT"/stage2img.*+*.log
args=("${base[@]}" --segment "$OUT/m7_boot.img@$BLOB_ADDR:${chosen#*+}")
# the parts, the zero ranges and the M7 segment, read from the header and compared with the files
python3 "$YK/tools/am62p-mkboot.py" stage2check "${args[@]}" "$IMG" | grep -v "^  write: dd" | sed "s/, staging 0x[0-9a-f]*//"
img_bytes=$(stat -c %s "$IMG")
printf 'route3-payload: %s: %d bytes (image %s, M7 %s); a loader of %d bytes with it is %d bytes of the %d it may be: %d to spare\n' \
	"$IMG" "$img_bytes" "${chosen%+*}" "${chosen#*+}" "$LOADER_OWN" $((LOADER_OWN + img_bytes)) "$LOADER_MAX" \
	$((room - img_bytes))
sha256sum "$IMG" "$OUT/m7_boot.img"
cat <<END
route3-payload: next, with yakogl's tree and the board's own boot image (not made here):
  west build -b verdin_imx8mp/mimx8ml8/a53 -d <loader build> $YK/driver/samples/zephyr/boot_stage2 -- \\
      -DBOOT_STAGE2_PAYLOAD=$IMG
  $YK/tools/x2-mkflash.py build --base <the board's boot0 dump> --bl33 <loader build>/zephyr/zephyr.bin \\
      --limit $(printf '0x%X' $((BOOT_LIMIT))) -o <boot image>
END

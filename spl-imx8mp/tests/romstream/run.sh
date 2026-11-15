#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
#
# The SPL's stream loader (the patched arch/arm/mach-imx/spl_imx_romapi.c of
# the work directory) run on the host against a ROM model and the composed
# images: main.c says how.
#
#   spl-imx8mp/tests/romstream/run.sh <work directory> <stem of the images>
#
# e.g. after "build.sh <work> --base boot1-x.bin": run.sh <work> boot1-x
# Needs gcc and libfdt (dtc's library and header) on the host.
#
# ROMAPI_C=<file> compiles that spl_imx_romapi.c instead of the work
# directory's (to run an earlier version of the patch against the cases).
set -euo pipefail
HERE=$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)
WORK=$(cd "${1:?usage: $0 <work directory> <stem of the images>}" && pwd -P)
STEM=${2:?usage: $0 <work directory> <stem of the images>}
SRC=$WORK/src/u-boot
IMG=$WORK/out/images
T=$WORK/build/romstream
mkdir -p "$T"
COMPOSE="python3 -I $HERE/../../tools/splcompose.py"

cc_one() { # output, switches...
	local out=$1
	shift
	gcc -std=gnu11 -O1 -Wall -Wextra -Wno-unused-parameter -Wno-unused-function -Wno-sign-compare \
		-Wno-pointer-sign -I"$HERE/shim" -I"$HERE" -idirafter "$SRC/include" \
		-DROMAPI_C="\"${ROMAPI_C:-$SRC/arch/arm/mach-imx/spl_imx_romapi.c}\"" "$@" "$HERE/main.c" -lfdt -o "$out"
}
# The stream loader as spl-stamps has it, as spl-fast has it, and as
# spl-direct has it.
cc_one "$T/plain" -DCONFIG_SPL_YK_STAMPS=1
cc_one "$T/fast" -DCONFIG_SPL_YK_STAMPS=1 -DCONFIG_SPL_YK_DIRECT_LOAD=1 -DCONFIG_SPL_YK_FIT_PAGE_SCAN=1
cc_one "$T/direct" -DCONFIG_SPL_YK_STAMPS=1 -DCONFIG_SPL_YK_DIRECT_LOAD=1

fail=0
run() { # title, binary, image, stream start, page size, expectation[, boot device]
	echo "$1"
	local rc=0
	"$T/$2" "$3" "$4" "$5" "$6" ${7:-} || rc=$?
	if [ $rc = 77 ]; then exit 77; fi
	if [ $rc != 0 ]; then echo "  FAILED"; fail=1; fi
}

STAMPS=$IMG/$STEM-spl-stamps.bin
FAST=$IMG/$STEM-spl-fast.bin
DIRECT=$IMG/$STEM-spl-direct.bin
# Where the ROM's own part of each image ends (the boot data's length): the
# stream the SPL gets is taken to start there.
rom_end() { python3 -I -c "import struct,sys; print(hex(struct.unpack_from('<I', open(sys.argv[1],'rb').read(), 0x24)[0]))" "$1"; }
END=$(rom_end "$FAST")
SEND=$(rom_end "$STAMPS")

run "1. the copying loader, the stamps image, the stream from the end of the ROM's part ($SEND)" plain "$STAMPS" "$SEND" 512 copy
run "2. the fast loader, the fast image, the stream from the end of the ROM's part ($END)" fast "$FAST" "$END" 512 direct
run "3. the fast loader, an image without the marks (the stamps image): copies as before" fast "$STAMPS" "$SEND" 512 copy
run "4. the fast loader, the stream starting one block later" fast "$FAST" $((END + 512)) 512 direct
run "5. the fast loader, the stream starting at the image's first byte" fast "$FAST" 0 512 direct
run "6. the fast loader, 1024-byte pages (the size the SPL assumes at least)" fast "$FAST" "$END" 1024 direct
# 8 bytes, not 4: the host's libfdt (used by main.c's FIT loader) refuses a
# devicetree that is not 8-aligned; U-Boot's does not.
run "7. the fast loader, a stream that is not at a block boundary (8 bytes off): found by the second search, copied" fast "$FAST" $((END + 8)) 512 copy
run "8. the fast loader, the FIT only 1 KiB into the stream" fast "$FAST" $((0x58000 - 1024)) 512 direct
run "9. the copying loader on the fast image: the marks are ignored" plain "$FAST" "$END" 512 copy

# A payload that is not the one the marks describe.
SPLCOMPOSE="$HERE/../../tools/splcompose.py" python3 -I - "$FAST" "$T/badhead.bin" "$T/badtail.bin" <<'PY'
import struct, sys
sys.path.insert(0, sys.argv[0])
img = bytearray(open(sys.argv[1], "rb").read())
FIT = 0x58000
def find(name):
    i = img.find(name, FIT, FIT + 0x3000)
    assert i > 0
    return i
# data-position and data-size of the first image (the firmware), big-endian, from the FIT
import importlib.util, os
spec = importlib.util.spec_from_file_location("sc", os.environ["SPLCOMPOSE"])
sc = importlib.util.module_from_spec(spec); spec.loader.exec_module(sc)
im = sc.Image(bytes(img))
_, pos, size = im.images[im.firmware]
a = bytearray(img); a[FIT + pos + 3] ^= 0xFF
open(sys.argv[2], "wb").write(a)
b = bytearray(img); b[FIT + pos + size - 2] ^= 0xFF
open(sys.argv[3], "wb").write(b)
PY
run "10. the fast loader, a payload whose first bytes are not the marks': copied as before" fast "$T/badhead.bin" "$END" 512 copy
run "11. the fast loader, a payload whose last bytes are not the marks': not started" fast "$T/badtail.bin" "$END" 512 refuse

# USB (uuu -b spl, SDPS): the ROM reports a page size of 1. The first
# direct load downloaded one byte of the payload as its "first page",
# compared sixteen, and gave the ROM odd destinations; these cases fail
# with that version (ROMAPI_C=<it>) on the destinations' alignment.
DEND=$(rom_end "$DIRECT")
run "12. the copying loader, the stamps image, USB (page size 1)" plain "$STAMPS" "$SEND" 1 copy usb
run "13. the fast loader, the fast image, USB" fast "$FAST" "$END" 1 direct usb
run "14. the fast loader, the fast image, USB, the stream buffer as an earlier attempt left it" fast "$FAST" "$END" 1 direct usb-warm
run "15. the direct loader, the direct image, USB" direct "$DIRECT" "$DEND" 1 direct usb
run "16. the direct loader, the direct image, USB, the stream buffer as an earlier attempt left it" direct "$DIRECT" "$DEND" 1 direct usb-warm
run "17. the direct loader, the direct image, eMMC (page size 512)" direct "$DIRECT" "$DEND" 512 direct
run "18. the fast loader, an image without the marks, USB: copies as before" fast "$STAMPS" "$SEND" 1 copy usb

if [ $fail = 0 ]; then echo "romstream: ok"; else echo "romstream: FAILED"; exit 1; fi

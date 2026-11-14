#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Turn the Cortex-M7 firmware's ELF (platform/fw_imx8mp) into the one blob the
A53 Supervisor loads it from on the Verdin iMX8M Plus.

  m7split.py <zephyr.elf> <out dir> [--build-id 0x........]
      <out>/m7_boot.img    the blob (below)
      <out>/m7_layout.txt  its records, for a person and for the payload script
  m7split.py --check <m7_boot.img> <zephyr.elf>
      read the blob the way the Supervisor does, place it into a model of the
      M7's memory and compare that with the ELF's loadable segments

Why a blob and not the ELF: on this route the second-stage loader places the
M7 firmware in DDR as one more segment of its payload, beside the Supervisor,
and the Supervisor copies it to where the M7 runs it and releases the core
(supervisor/core/m7_boot.c). The loader writes only inside its own region
(the A53 image's RAM), and the M7 runs from its TCM and from its carve-out at
0x8000_0000, which the loader does not map. So what the loader places is a
staged copy, and the Supervisor needs to know what goes where. The AM62P's
pair (r5split.py: r5_ddr.bin and r5_tcm.bin at two fixed addresses, a fixed
number of bytes copied) says that with Kconfig values. Here it is in the
blob: one segment in the loader's table, one address in Kconfig, and a blob
that is not there, is another build's or was cut short is refused before a
byte of the M7's memory is written.

The blob, little-endian, every field a 32-bit word:

  offset  field
  0       magic 'M7BL' (0x4c42374d)
  4       version, 1
  8       header bytes, 256
  12      total bytes (header and data), a multiple of 4
  16      entry: the ELF's e_entry (for the log; the M7 starts through the
          vector table at its address 0, which is a record like any other)
  20      build id: the firmware's (zephyr/mcui_build_id.txt beside the ELF,
          the value its status block publishes), 0 when unknown
  24      record count, 1..13
  28      CRC-32 (zlib's) of the data, bytes 256..total
  32      CRC-32 of the 256 header bytes with this field zero
  36      zero
  40      13 records of 16 bytes; unused ones zero
  248     zero (8 bytes)

A record is one PT_LOAD of the ELF: dest (the M7's address: p_paddr), offset
(of its bytes in the blob, a multiple of 4), filesz, memsz. The Supervisor
copies filesz bytes to dest and clears the rest of memsz, which is what
Linux's remoteproc and yakogl's loader did with the ELF. Where a record may
go (the same rule here and in supervisor/core/m7_boot_core.c):

  0x0000_0000 + 128 KiB   the ITCM (the vector table), in whole words
  0x2000_0000 + 128 KiB   the DTCM, in whole words
  0x8000_0000 + 16 MiB    the M7's code and data in DDR (m7_mem.h: ddr_code,
                          ddr_sys), up to its non-cacheable window
  0x8100_1000 + 16 KiB    its console ring

and nowhere else: not the status and control blocks, the frame ring, the
fault and timeline pages (the Supervisor has written them by then) or a frame
buffer. Records must not overlap, and one must start at address 0 with the
initial stack pointer and the reset vector in it.

Standard library only.
"""
import os
import struct
import sys
import zlib

MAGIC = 0x4C42374D  # 'M7BL'
VERSION = 1
HEADER_BYTES = 256
MAX_RECORDS = 13
RECORD_TABLE = 40

# The M7's memory as the blob may address it. The TCMs are the SoC's
# (IMX8MPRM; Linux's imx_rproc_att_imx8mn maps them the same way); the DDR
# ranges are platform/fw_imx8mp/src/m7_mem.h's, and test_m7split.py reads
# that header to see they still agree.
ITCM_BASE, DTCM_BASE, TCM_SIZE = 0x00000000, 0x20000000, 0x00020000
DDR_BASE, DDR_END = 0x80000000, 0x81000000        # M7_CACHEABLE_BASE .. M7_UNCACHED_BASE
RAMLOG_BASE, RAMLOG_SIZE = 0x81001000, 0x4000      # M7_RAMLOG_ADDR, M7_RAMLOG_SIZE
REGIONS = (
    ("itcm", ITCM_BASE, ITCM_BASE + TCM_SIZE, True),
    ("dtcm", DTCM_BASE, DTCM_BASE + TCM_SIZE, True),
    ("ddr", DDR_BASE, DDR_END, False),
    ("ramlog", RAMLOG_BASE, RAMLOG_BASE + RAMLOG_SIZE, False),
)

PT_LOAD = 1
EM_ARM = 40


class Refused(ValueError):
    """The ELF or the blob is not one this route can load."""


def region_of(dest, memsz):
    """The region a record lies in whole, or None."""
    for name, lo, hi, _ in REGIONS:
        if lo <= dest and dest + memsz <= hi:
            return name
    return None


def elf_segments(data):
    """(entry, [(paddr, file bytes, memsz)]) of a little-endian ARM ELF32
    executable: its PT_LOADs with a size, in file order."""
    if len(data) < 52 or data[:4] != b"\x7fELF" or data[4] != 1 or data[5] != 1:
        raise Refused("not a little-endian ELF32")
    (e_type, e_machine, _ver, e_entry, e_phoff, _shoff, _flags, _ehsize,
     e_phentsize, e_phnum) = struct.unpack_from("<HHIIIIIHHH", data, 16)
    if e_type != 2 or e_machine != EM_ARM:
        raise Refused("type %d machine %d: an executable for ARM is wanted" % (e_type, e_machine))
    if e_phentsize != 32 or e_phnum == 0 or e_phoff + e_phnum * 32 > len(data):
        raise Refused("no usable program headers")
    segs = []
    for i in range(e_phnum):
        p_type, p_offset, _vaddr, p_paddr, p_filesz, p_memsz = struct.unpack_from(
            "<IIIIII", data, e_phoff + i * 32)
        if p_type != PT_LOAD or p_memsz == 0:
            continue
        if p_filesz > p_memsz or p_offset + p_filesz > len(data):
            raise Refused("PT_LOAD %d: filesz 0x%x memsz 0x%x at file offset 0x%x of %d bytes"
                          % (i, p_filesz, p_memsz, p_offset, len(data)))
        segs.append((p_paddr, data[p_offset:p_offset + p_filesz], p_memsz))
    if not segs:
        raise Refused("no PT_LOAD")
    return e_entry, segs


def check_records(recs, total):
    """The placement rules for records [(dest, offset, filesz, memsz)] of a
    blob of `total` bytes; raises Refused with the first one broken."""
    if not 1 <= len(recs) <= MAX_RECORDS:
        raise Refused("%d records: 1..%d fit the header" % (len(recs), MAX_RECORDS))
    for i, (dest, offset, filesz, memsz) in enumerate(recs):
        what = "record %d (0x%08x, filesz 0x%x, memsz 0x%x)" % (i, dest, filesz, memsz)
        if memsz == 0 or filesz > memsz:
            raise Refused(what + ": filesz over memsz, or nothing to load")
        if dest + memsz > 1 << 32:
            raise Refused(what + ": runs past the M7's address space")
        name = region_of(dest, memsz)
        if name is None:
            raise Refused(what + ": outside the M7's TCMs, its code and data in DDR and its "
                          "console ring")
        if name in ("itcm", "dtcm") and dest % 4:
            raise Refused(what + ": a TCM is written in whole words")
        if offset % 4 or offset < HEADER_BYTES or offset + filesz > total:
            raise Refused(what + ": its bytes at 0x%x are not inside the blob's data" % offset)
        for j, (dest2, _o, _f, memsz2) in enumerate(recs[:i]):
            if dest < dest2 + memsz2 and dest2 < dest + memsz:
                raise Refused(what + ": overlaps record %d (0x%08x + 0x%x)" % (j, dest2, memsz2))
    if not any(dest == 0 and filesz >= 8 for dest, _o, filesz, _m in recs):
        raise Refused("no record at the M7's address 0: it would start without a stack pointer "
                      "and a reset vector")


def build(elf, build_id=0):
    """The blob for the ELF `elf` (bytes)."""
    entry, segs = elf_segments(elf)
    recs, data = [], bytearray()
    for paddr, body, memsz in segs:
        recs.append((paddr, HEADER_BYTES + len(data), len(body), memsz))
        data += body
        data += b"\0" * (-len(data) % 4)
    total = HEADER_BYTES + len(data)
    check_records(recs, total)
    h = bytearray(HEADER_BYTES)
    struct.pack_into("<8I", h, 0, MAGIC, VERSION, HEADER_BYTES, total, entry, build_id & 0xFFFFFFFF,
                     len(recs), zlib.crc32(bytes(data)) & 0xFFFFFFFF)
    for i, r in enumerate(recs):
        struct.pack_into("<4I", h, RECORD_TABLE + 16 * i, *r)
    struct.pack_into("<I", h, 32, zlib.crc32(bytes(h)) & 0xFFFFFFFF)
    return bytes(h) + bytes(data)


def parse(img):
    """The checks the Supervisor makes (m7_boot_core.c, m7_blob_check), in its
    order: a dict of the header's fields with "records", or Refused."""
    if len(img) < HEADER_BYTES:
        raise Refused("%d bytes: shorter than the header" % len(img))
    magic, version, hbytes, total, entry, build_id, count, data_crc, hdr_crc, zero = \
        struct.unpack_from("<10I", img, 0)
    if magic != MAGIC:
        raise Refused("magic 0x%08x: not an M7 blob" % magic)
    h = bytearray(img[:HEADER_BYTES])
    struct.pack_into("<I", h, 32, 0)
    if zlib.crc32(bytes(h)) & 0xFFFFFFFF != hdr_crc:
        raise Refused("the header's CRC-32 does not match")
    if version != VERSION or hbytes != HEADER_BYTES:
        raise Refused("version %d, header %d bytes: this reader takes %d and %d"
                      % (version, hbytes, VERSION, HEADER_BYTES))
    if total % 4 or total < HEADER_BYTES or total > len(img):
        raise Refused("total %d bytes of %d present" % (total, len(img)))
    if zero or any(img[RECORD_TABLE + 16 * MAX_RECORDS:HEADER_BYTES]):
        raise Refused("a reserved field is not zero")
    if not 1 <= count <= MAX_RECORDS:
        raise Refused("%d records" % count)
    recs = [struct.unpack_from("<4I", img, RECORD_TABLE + 16 * i) for i in range(count)]
    if any(img[RECORD_TABLE + 16 * count:RECORD_TABLE + 16 * MAX_RECORDS]):
        raise Refused("an unused record is not zero")
    check_records(recs, total)
    if zlib.crc32(img[HEADER_BYTES:total]) & 0xFFFFFFFF != data_crc:
        raise Refused("the data's CRC-32 does not match")
    return dict(entry=entry, build_id=build_id, total=total, records=recs)


def place(img, mem=None):
    """Place a blob as the Supervisor does: {address: byte} for every byte it
    writes (the file's bytes, then zeros up to memsz)."""
    mem = {} if mem is None else mem
    for dest, offset, filesz, memsz in parse(img)["records"]:
        for k in range(memsz):
            mem[dest + k] = img[offset + k] if k < filesz else 0
    return mem


def expected(elf):
    """What the ELF asks a loader to write: the same map from its PT_LOADs."""
    mem = {}
    for paddr, body, memsz in elf_segments(elf)[1]:
        for k in range(memsz):
            mem[paddr + k] = body[k] if k < len(body) else 0
    return mem


def same_placement(img, elf):
    """Does the blob, placed, give what the ELF's loadable segments give?
    Compared segment by segment, so an M7 image with megabytes of .bss does
    not become a dictionary of them."""
    want = sorted((p, b, m) for p, b, m in elf_segments(elf)[1])
    got = sorted((d, img[o:o + f], m) for d, o, f, m in parse(img)["records"])
    return want == got


def layout(img):
    f = parse(img)
    lines = ["entry=0x%08x build_id=0x%08x total=%d records=%d" % (
        f["entry"], f["build_id"], f["total"], len(f["records"]))]
    for dest, offset, filesz, memsz in f["records"]:
        lines.append("0x%08x filesz=0x%x memsz=0x%x offset=0x%x %s" % (
            dest, filesz, memsz, offset, region_of(dest, memsz)))
    return "\n".join(lines) + "\n"


def build_id_beside(elf_path):
    """The firmware's build id from mcui_build_id.txt beside the ELF (the M7
    build writes it: platform/fw_imx8mp/cmake/build_id.cmake), or 0."""
    try:
        with open(os.path.join(os.path.dirname(os.path.abspath(elf_path)), "mcui_build_id.txt")) as f:
            return int(f.read().split()[0], 0)
    except (OSError, ValueError, IndexError):
        return 0


def read_file(path):
    with open(path, "rb") as f:
        return f.read()


def main(argv):
    try:
        if len(argv) == 4 and argv[1] == "--check":
            img, elf = read_file(argv[2]), read_file(argv[3])
            if not same_placement(img, elf):
                raise Refused("%s does not place what %s loads" % (argv[2], argv[3]))
            sys.stdout.write(layout(img))
            print("m7split: ok: the blob places the ELF's %d loadable segments" % len(parse(img)["records"]))
            return 0
        if len(argv) not in (3, 5) or (len(argv) == 5 and argv[3] != "--build-id"):
            sys.stderr.write(__doc__)
            return 2
        elf = read_file(argv[1])
        build_id = int(argv[4], 0) if len(argv) == 5 else build_id_beside(argv[1])
        img = build(elf, build_id)
        if not same_placement(img, elf):
            raise Refused("internal: the blob does not place what the ELF loads")
        os.makedirs(argv[2], exist_ok=True)
        with open(os.path.join(argv[2], "m7_boot.img"), "wb") as f:
            f.write(img)
        with open(os.path.join(argv[2], "m7_layout.txt"), "w") as f:
            f.write(layout(img))
        sys.stdout.write(layout(img))
        return 0
    except Refused as e:
        sys.stderr.write("m7split: refused: %s\n" % e)
        return 1


if __name__ == "__main__":
    sys.exit(main(sys.argv))

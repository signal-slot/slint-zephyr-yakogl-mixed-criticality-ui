#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Desk test of m7split.py: the M7 firmware's ELF to the Supervisor's blob and
back. No board, no Zephyr.

  test_m7split.py            (exit 0 = every case passed)
  M7_ELF=<zephyr.elf> test_m7split.py   also the real firmware's ELF

What it holds the splitter to:
  - round trip: a blob, placed into a model of the M7's TCMs and DDR the way
    the Supervisor places it (filesz bytes, then zeros up to memsz), gives
    every byte the ELF's loadable segments give and writes no other;
  - a segment outside the M7's TCMs, its code and data in DDR and its console
    ring is refused when the blob is made, and so are overlapping segments, a
    TCM segment that does not start on a word, more segments than the header
    holds and an image with nothing at the reset vector;
  - a blob that was cut short, changed in its header or in its data, or whose
    record points outside it is refused when it is read;
  - the regions are the ones platform/fw_imx8mp/src/m7_mem.h names.

supervisor/core/m7_boot_core.c makes the same checks in C; tests/m7_boot
feeds it blobs this script wrote.
"""
import os
import re
import struct
import sys
import unittest
import zlib

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import m7split  # noqa: E402
from m7split import Refused  # noqa: E402


def make_elf(segs, entry=0x80000101, machine=40, etype=2):
    """A minimal ELF32: [(paddr, file bytes, memsz)] as PT_LOADs, with a
    PT_NOTE-like header in front that a loader must skip."""
    phnum = len(segs) + 1
    off = 52 + 32 * phnum
    ph, body = b"", b""
    ph += struct.pack("<8I", 0x70000001, 0, 0x1234, 0x1234, 0, 0, 4, 4)  # ARM_EXIDX: not loaded
    for paddr, data, memsz in segs:
        ph += struct.pack("<8I", 1, off + len(body), paddr, paddr, len(data), memsz, 7, 4)
        body += data
    eh = b"\x7fELF\x01\x01\x01" + b"\0" * 9
    eh += struct.pack("<HHIIIIIHHHHHH", etype, machine, 1, entry, 52, 0, 0, 52, 32, phnum, 0, 0, 0)
    return eh + ph + body


def pattern(n, seed):
    return bytes((seed + 7 * i) & 0xFF for i in range(n))


# The shape of the real firmware (readelf -l of platform/fw_imx8mp's ELF):
# the vector table in the ITCM, text, the load image of .data, the resource
# table, .bss and the console ring with nothing in the file.
SEGS = [
    (0x00000000, pattern(0x2bc, 1), 0x2bc),
    (0x80000000, pattern(0x5003, 2), 0x5003),
    (0x80005003, pattern(0xe0, 3), 0xe0),
    (0x800050e4, pattern(0x48, 4), 0x48),
    (0x802000e0, b"", 0x9000),
    (0x81001000, b"", 0x4000),
]


def reseal(img, edits):
    """A blob with header words changed and its header CRC put right again."""
    h = bytearray(img[:m7split.HEADER_BYTES])
    for off, value in edits:
        struct.pack_into("<I", h, off, value)
    struct.pack_into("<I", h, 32, 0)
    struct.pack_into("<I", h, 32, zlib.crc32(bytes(h)) & 0xFFFFFFFF)
    return bytes(h) + img[m7split.HEADER_BYTES:]


class Split(unittest.TestCase):
    def test_round_trip(self):
        elf = make_elf(SEGS)
        img = m7split.build(elf, 0x12345678)
        f = m7split.parse(img)
        self.assertEqual(f["build_id"], 0x12345678)
        self.assertEqual(f["entry"], 0x80000101)
        self.assertEqual(len(f["records"]), len(SEGS))
        self.assertEqual(len(img) % 4, 0)
        self.assertEqual(m7split.place(img), m7split.expected(elf))
        self.assertTrue(m7split.same_placement(img, elf))

    def test_placing_writes_nothing_else(self):
        elf = make_elf(SEGS)
        mem = m7split.place(m7split.build(elf))
        inside = lambda a: any(lo <= a < hi for _n, lo, hi, _w in m7split.REGIONS)
        self.assertTrue(all(inside(a) for a in mem))
        # the status block, the ring, the fault and timeline pages and the
        # frame buffers are never written
        for a in (0x81000000, 0x81000800, 0x81005000, 0x81006000, 0x81007000, 0x81008000, 0x82008000):
            self.assertNotIn(a, mem)

    def test_bss_is_cleared_not_stored(self):
        elf = make_elf(SEGS)
        img = m7split.build(elf)
        stored = sum(len(b) for _p, b, _m in SEGS)
        self.assertLess(len(img), m7split.HEADER_BYTES + stored + 4 * len(SEGS))
        mem = m7split.place(img)
        self.assertEqual(mem[0x802000e0], 0)
        self.assertEqual(mem[0x802000e0 + 0x9000 - 1], 0)

    def test_out_of_range_is_refused(self):
        for bad in (
            (0x00020000, b"\1" * 8, 8),          # past the ITCM
            (0x0001fffc, b"\1" * 8, 8),          # runs out of the ITCM
            (0x20020000, b"\1" * 8, 8),          # past the DTCM
            (0x7ffffffc, b"\1" * 8, 8),          # below the carve-out
            (0x80fffffc, b"\1" * 8, 8),          # into the status block
            (0x81000000, b"\1" * 8, 8),          # the status block
            (0x81000800, b"\1" * 8, 8),          # the control block
            (0x81005000, b"\1" * 8, 8),          # the frame ring
            (0x81007000, b"\1" * 8, 8),          # the timeline page
            (0x81004ffc, b"\1" * 8, 8),          # runs out of the console ring
            (0x81008000, b"\1" * 8, 8),          # a frame buffer
            (0x48000000, b"\1" * 8, 8),          # the A53's RAM
            (0xfffffffc, b"\1" * 8, 8),          # wraps
        ):
            with self.assertRaises(Refused, msg="0x%08x" % bad[0]):
                m7split.build(make_elf(SEGS[:1] + [bad]))

    def test_overlap_is_refused(self):
        with self.assertRaises(Refused):
            m7split.build(make_elf(SEGS[:2] + [(0x80005000, b"\2" * 16, 16)]))
        with self.assertRaises(Refused):  # a .bss over another segment's bytes
            m7split.build(make_elf(SEGS[:2] + [(0x80004000, b"", 0x2000)]))
        # touching is not overlapping
        m7split.build(make_elf(SEGS[:2] + [(0x80005003, b"\2" * 16, 16)]))

    def test_other_refusals(self):
        with self.assertRaises(Refused):  # a TCM is written in words
            m7split.build(make_elf(SEGS[:1] + [(0x00001002, b"\1" * 8, 8)]))
        with self.assertRaises(Refused):  # nothing at the reset vector
            m7split.build(make_elf(SEGS[1:]))
        with self.assertRaises(Refused):  # a vector table too short to hold SP and PC
            m7split.build(make_elf([(0, b"\1" * 4, 4)] + SEGS[1:]))
        with self.assertRaises(Refused):
            m7split.build(make_elf(SEGS[:1] + [(0x80000000 + 16 * i, b"\1" * 8, 8)
                                                for i in range(m7split.MAX_RECORDS)]))
        with self.assertRaises(Refused):
            m7split.build(make_elf(SEGS, machine=183))  # an AArch64 ELF
        with self.assertRaises(Refused):
            m7split.build(b"\x7fELF" + b"\0" * 10)
        with self.assertRaises(Refused):
            m7split.build(make_elf([]))

    def test_damaged_blob_is_refused(self):
        img = m7split.build(make_elf(SEGS))
        m7split.parse(img)
        for what, bad in (
            ("empty", b""),
            ("all zero", bytes(len(img))),
            ("header only, cut", img[:m7split.HEADER_BYTES - 1]),
            ("cut short", img[:-4]),
            ("a header bit", img[:17] + bytes([img[17] ^ 1]) + img[18:]),
            ("a data bit", img[:-9] + bytes([img[-9] ^ 0x80]) + img[-8:]),
            ("another version", reseal(img, [(4, 2)])),
            ("another header size", reseal(img, [(8, 128)])),
            ("no records", reseal(img, [(24, 0)])),
            ("too many records", reseal(img, [(24, 14)])),
            ("a reserved word", reseal(img, [(36, 1)])),
            ("the tail of the header", reseal(img, [(252, 1)])),
            ("an unused record", reseal(img, [(40 + 16 * 12, 0x80001000)])),
            ("a record into the ring", reseal(img, [(40 + 16, 0x81005000)])),
            ("a record over another", reseal(img, [(40 + 32, 0x80000010)])),
            ("a record's bytes outside the blob", reseal(img, [(40 + 16 + 4, len(img))])),
            ("a record's bytes in the header", reseal(img, [(40 + 16 + 4, 64)])),
            ("filesz over memsz", reseal(img, [(40 + 16 + 12, 0x10)])),
            ("the vector table moved", reseal(img, [(40, 0x00000100)])),
        ):
            with self.assertRaises(Refused, msg=what):
                m7split.parse(bad)

    def test_trailing_bytes_are_ignored(self):
        # the loader's segment is the file as written; a reader given more
        # memory than the blob (the Supervisor maps whole pages) takes `total`
        img = m7split.build(make_elf(SEGS))
        self.assertEqual(m7split.place(img + b"\xff" * 4096), m7split.place(img))

    def test_regions_are_the_m7_maps(self):
        with open(os.path.join(HERE, "..", "..", "platform", "fw_imx8mp", "src", "m7_mem.h")) as f:
            text = f.read()
        define = lambda name: int(re.search(r"#define\s+%s\s+(0x[0-9a-fA-F]+)u" % name, text).group(1), 16)
        self.assertEqual(m7split.DDR_BASE, define("M7_CACHEABLE_BASE"))
        self.assertEqual(m7split.DDR_END, define("M7_UNCACHED_BASE"))
        self.assertEqual(m7split.RAMLOG_BASE, define("M7_RAMLOG_ADDR"))
        self.assertEqual(m7split.RAMLOG_SIZE, define("M7_RAMLOG_SIZE"))
        self.assertEqual(define("M7_STATUS_ADDR"), m7split.DDR_END)
        # the console ring ends where the frame ring begins
        self.assertEqual(m7split.RAMLOG_BASE + m7split.RAMLOG_SIZE, define("M7_RING_ADDR"))

    @unittest.skipUnless(os.environ.get("M7_ELF"), "M7_ELF not set")
    def test_real_firmware(self):
        with open(os.environ["M7_ELF"], "rb") as f:
            elf = f.read()
        img = m7split.build(elf, m7split.build_id_beside(os.environ["M7_ELF"]))
        self.assertTrue(m7split.same_placement(img, elf))
        f = m7split.parse(img)
        self.assertTrue(any(d == 0 for d, _o, _f, _m in f["records"]))
        print("\n" + m7split.layout(img), end="")


if __name__ == "__main__":
    unittest.main(verbosity=2)

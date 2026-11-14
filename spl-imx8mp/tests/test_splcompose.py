#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Checks of spl-imx8mp/tools/splcompose.py on images made here.

  python3 -I spl-imx8mp/tests/test_splcompose.py [-v]

No board image is needed: make_image() builds one with the layout of the
Verdin iMX8M Plus boot image (IVT, boot data, an SPL with a devicetree and a
binman symbol table, four firmware files, the CSF area, zeros, a FIT at
0x58000 with uboot, atf and fdt-1). The tests then compose with it and damage
it in the ways a wrong input file can be wrong.
"""
import importlib.util
import os
import struct
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
spec = importlib.util.spec_from_file_location("splcompose", os.path.join(HERE, "..", "tools", "splcompose.py"))
sc = importlib.util.module_from_spec(spec)
spec.loader.exec_module(sc)


def dtb(n=200):
    root = sc.Node("")
    root.set("model", b"x" * n + b"\0")
    return sc.fdt_build(root)


def make_spl(code_len=0x2000, table_at=0x1000, filled=None, fill=0x11):
    """A fake u-boot-spl.bin: branch, size word, a symbol table, a devicetree."""
    code = bytearray([fill]) * code_len
    struct.pack_into("<I", code, 0, 0x1400000A)
    struct.pack_into("<Q", code, 8, 0x40200000)
    struct.pack_into("<Q", code, 0x10, code_len)
    # table: four (size, address) pairs, then the magic
    for k in range(8):
        struct.pack_into("<Q", code, table_at + 8 * k, 0xFFFFFFFFFFFFFFFF)
    struct.pack_into("<Q", code, table_at + 64, 0xFFFFFFFFFFFFFFFF)
    spl = bytes(code) + dtb()
    if filled is not None:
        spl = bytearray(spl)
        # the build's order: 2d_dmem, 2d_imem, 1d_dmem, 1d_imem (size, address)
        for k, name in enumerate(reversed(sc.FW_ORDER)):
            addr, size = filled[name]
            struct.pack_into("<QQ", spl, table_at + 16 * k, size, addr)
        struct.pack_into("<Q", spl, table_at + 64, sc.BSYM)
        spl = bytes(spl)
    return spl


def sym_file(table_at=0x1000):
    lines = []
    for k, name in enumerate(reversed(sc.FW_ORDER)):
        lines.append("%016x l     O .binman_sym\t0000000000000008 _binman_%s_prop_size" % (
            sc.SPL_TEXT_BASE + table_at + 16 * k, name))
        lines.append("%016x l     O .binman_sym\t0000000000000008 _binman_%s_prop_image_pos" % (
            sc.SPL_TEXT_BASE + table_at + 16 * k + 8, name))
    lines.append("%016x l     O .binman_sym\t0000000000000008 _binman_sym_magic" % (sc.SPL_TEXT_BASE + table_at + 64))
    f = tempfile.NamedTemporaryFile("w", suffix=".sym", delete=False)
    f.write("\n".join(lines) + "\n")
    f.close()
    return f.name


FW = {"ddr_1d_imem_fw": b"\xA1" * 32364, "ddr_1d_dmem_fw": b"\xA2" * 1661,
      "ddr_2d_imem_fw": b"\xA3" * 25456, "ddr_2d_dmem_fw": b"\xA4" * 1402}


def make_fit(payload=None, atf=None):
    payload = payload if payload is not None else bytes(range(256)) * 64
    atf = atf if atf is not None else b"\xB1" * 0x5000
    fdt = dtb(100)
    root = sc.Node("")
    root.set("description", b"test\0")
    images = sc.Node("images")
    confs = sc.Node("configurations")
    root.children = [images, confs]
    pos = 0x3000
    for name, data, load in (("uboot", payload, 0x40200000), ("atf", atf, 0x970000), ("fdt-1", fdt, None)):
        n = sc.Node(name)
        n.set("type", b"firmware\0")
        n.set("compression", b"none\0")
        if load is not None:
            n.set("load", struct.pack(">I", load))
        n.set("data-size", struct.pack(">I", len(data)))
        n.set("data-position", struct.pack(">I", pos))
        images.children.append(n)
        pos = sc.align(pos + len(data), 0x1000)
    confs.set("default", b"config-1\0")
    c = sc.Node("config-1")
    c.set("firmware", b"uboot\0")
    c.set("loadables", b"atf\0")
    c.set("fdt", b"fdt-1\0")
    confs.children.append(c)
    hdr = sc.fdt_build(root)
    fit = bytearray(hdr) + bytearray(0x3000 - len(hdr))
    for n, data in zip(images.children, (payload, atf, fdt)):
        p = sc.get_u32(n.prop("data-position"))
        fit.extend(bytes(p - len(fit)))
        fit.extend(data)
    return bytes(fit)


def make_image(spl_raw=None, fit=None):
    """An image as binman and mkimage would make it from spl_raw."""
    spl_raw = spl_raw if spl_raw is not None else make_spl()
    part = bytearray(spl_raw)
    values = {}
    for name in sc.FW_ORDER:
        part.extend(b"\xff" * (sc.align(len(part), 4) - len(part)))
        values[name] = (sc.SPL_TEXT_BASE + len(part), len(FW[name]))
        part.extend(FW[name])
    part.extend(b"\xff" * (sc.align(len(part), 4) - len(part)))
    code_len = struct.unpack_from("<Q", spl_raw, 0x10)[0]
    table_at = 0x1000
    for k, name in enumerate(reversed(sc.FW_ORDER)):
        addr, size = values[name]
        struct.pack_into("<QQ", part, table_at + 16 * k, size, addr)
    struct.pack_into("<Q", part, table_at + 64, sc.BSYM)
    assert table_at + 72 <= code_len
    aligned = sc.align(sc.HDR + len(part), 0x1000)
    self_addr = sc.SPL_TEXT_BASE - sc.HDR
    img = bytearray(sc.FIT_OFFSET)
    struct.pack_into("<8I", img, 0, sc.IVT_TAG, sc.SPL_TEXT_BASE, 0, 0, self_addr + 0x20, self_addr,
                     self_addr + aligned, 0)
    struct.pack_into("<3I", img, 0x20, self_addr, aligned + 0x2000, 0)
    img[sc.HDR:sc.HDR + len(part)] = part
    img.extend(fit if fit is not None else make_fit())
    return bytes(img)


class Compose(unittest.TestCase):
    def setUp(self):
        self.base = make_image()
        self.sym = sym_file()

    def tearDown(self):
        os.unlink(self.sym)

    def test_roundtrip(self):
        """The image's own SPL, extracted, gives the image back."""
        im = sc.Image(self.base)
        self.assertEqual(sc.compose(self.base, bytes(im.spl.blob)), self.base)

    def test_roundtrip_with_trailing_data(self):
        """Bytes behind the FIT's last image (the rest of a partition dump) are kept."""
        base = self.base + bytes(1000) + b"environment" + bytes(500)
        im = sc.Image(base)
        self.assertEqual(sc.compose(base, bytes(im.spl.blob), limit=0), base)

    def test_larger_spl(self):
        """A longer SPL moves the firmware, the table, the CSF pointer and the length."""
        spl = make_spl(code_len=0x4000, fill=0x22)
        out = sc.compose(self.base, spl, self.sym)
        res, base = sc.Image(out), sc.Image(self.base)
        self.assertEqual(bytes(res.spl.blob[:0x1000]), spl[:0x1000])
        self.assertEqual([b for _, b in res.fw], [FW[n] for n in sc.FW_ORDER])
        self.assertEqual(res.spl.fw_values()[0][1], base.spl.fw_values()[0][1] + 0x2000)
        self.assertEqual(res.bd_length, base.bd_length + 0x2000)
        self.assertEqual(res.csf, res.self_addr + res.bd_length - 0x2000)
        self.assertEqual(out[sc.FIT_OFFSET:], self.base[sc.FIT_OFFSET:])
        self.assertEqual(out[res.loaded_end:sc.FIT_OFFSET], bytes(sc.FIT_OFFSET - res.loaded_end))
        # every firmware file is where the table says, from a multiple of 4
        for (name, addr, size) in res.spl.fw_values():
            off = sc.HDR + addr - sc.SPL_TEXT_BASE
            self.assertEqual(addr % 4, 0)
            self.assertEqual(out[off:off + size], FW[name])

    def test_table_order_does_not_matter(self):
        """An extracted SPL's table is read by its values, not by a fixed order."""
        im = sc.Image(self.base)
        self.assertEqual([n for n, _, _ in im.spl.fw_values()], list(sc.FW_ORDER))
        self.assertEqual(sorted(a for _, a, _ in im.spl.fw_values()), [a for _, a, _ in im.spl.fw_values()])

    def test_mark_and_bl31(self):
        payload = bytes(range(256)) * 64
        bl31 = b"\xC7" * 0x4000
        out = sc.compose(self.base, make_spl(fill=0x33), self.sym, bl31=bl31, mark=True)
        res = sc.Image(out)
        node = res.images["uboot"][0]
        self.assertEqual(node.prop("yk,head"), payload[:16])
        self.assertEqual(node.prop("yk,tail"), payload[-16:])
        self.assertEqual(res.payload("atf"), bl31)
        self.assertEqual(res.payload("uboot"), payload)
        self.assertEqual({n: p for n, (_, p, _) in res.images.items()},
                         {n: p for n, (_, p, _) in sc.Image(self.base).images.items()})
        # the old atf's bytes behind the shorter new one are gone
        _, pos, size = res.images["atf"]
        self.assertEqual(out[sc.FIT_OFFSET + pos + size:sc.FIT_OFFSET + pos + 0x5000], bytes(0x1000))

    def test_diff_names_the_parts(self):
        import io
        out = sc.compose(self.base, make_spl(code_len=0x4000, fill=0x44), self.sym)
        buf = io.StringIO()
        changed = sc.diff(self.base, out, buf)
        text = buf.getvalue()
        self.assertRegex(text, r"SPL code and data +16384 bytes, were 8192")
        self.assertRegex(text, r"ddr_1d_imem_fw +same 32364 bytes, moved")
        self.assertRegex(text, r"SPL devicetree +same \d+ bytes, moved")
        self.assertNotIn("FIT header", text)          # nothing from the FIT on changed
        self.assertNotIn("FIT image", text)
        self.assertRegex(text, r"IVT +1 of 32 bytes differ")
        self.assertGreater(changed, 0)
        buf = io.StringIO()
        self.assertEqual(sc.diff(self.base, self.base, buf), 0)
        # a FIT change is named
        out = sc.compose(self.base, make_spl(), self.sym, mark=True)
        buf = io.StringIO()
        sc.diff(self.base, out, buf)
        self.assertIn("FIT header", buf.getvalue())
        self.assertNotIn("FIT image", buf.getvalue())

    # --- inputs that must be refused -------------------------------------------

    def refuse(self, regex, *args, **kw):
        with self.assertRaisesRegex(sc.ImageError, regex):
            sc.compose(*args, **kw)

    def test_refuses_over_limit(self):
        im = sc.Image(self.base)
        self.refuse("over the limit", self.base, bytes(im.spl.blob), limit=len(self.base) - 1)
        self.assertEqual(sc.compose(self.base, bytes(im.spl.blob), limit=len(self.base)), self.base)

    def test_refuses_not_an_image(self):
        spl = make_spl()
        self.refuse("too short", b"", spl, self.sym)
        self.refuse("too short", self.base[:0x1000], spl, self.sym)
        self.refuse("no i.MX IVT", bytes(len(self.base)), spl, self.sym)
        self.refuse("no i.MX IVT", make_fit() + bytes(sc.FIT_OFFSET), spl, self.sym)

    def test_refuses_damaged_header(self):
        spl = make_spl()
        for off, regex in ((0x04, "entry"), (0x0c, "DCD"), (0x10, "boot data pointer"), (0x14, "boot data pointer"),
                           (0x18, "do not belong together"), (0x20, "boot data start"),
                           (0x24, "do not belong together"), (0x28, "plugin")):
            bad = bytearray(self.base)
            struct.pack_into("<I", bad, off, struct.unpack_from("<I", bad, off)[0] + 0x1000)
            self.refuse(regex, bytes(bad), spl, self.sym)

    def test_refuses_base_without_binman_values(self):
        bad = bytearray(self.base)
        struct.pack_into("<Q", bad, sc.HDR + 0x1000 + 64, 0)
        self.refuse("binman symbol tables found", bytes(bad), make_spl(), self.sym)

    def test_refuses_firmware_not_in_sequence(self):
        bad = bytearray(self.base)
        off = sc.HDR + 0x1000 + 16 * 3 + 8            # 1d_imem's address
        struct.pack_into("<Q", bad, off, struct.unpack_from("<Q", bad, off)[0] + 4)
        self.refuse("does not follow", bytes(bad), make_spl(), self.sym)

    def test_refuses_length_not_covering_firmware(self):
        bad = bytearray(self.base)
        struct.pack_into("<I", bad, 0x24, struct.unpack_from("<I", bad, 0x24)[0] - 0x1000)
        struct.pack_into("<I", bad, 0x18, struct.unpack_from("<I", bad, 0x18)[0] - 0x1000)
        self.refuse("does not follow|boot data length", bytes(bad), make_spl(), self.sym)

    def test_refuses_data_in_the_gap(self):
        bad = bytearray(self.base)
        bad[0x50000] = 1
        self.refuse("between its CSF area", bytes(bad), make_spl(), self.sym)

    def test_refuses_damaged_fit(self):
        spl = make_spl()
        bad = bytearray(self.base)
        bad[sc.FIT_OFFSET] = 0
        self.refuse("no devicetree magic", bytes(bad), spl, self.sym)
        bad = bytearray(self.base)
        struct.pack_into(">I", bad, sc.FIT_OFFSET + 4, 0x7FFFFFFF)
        self.refuse("points outside", bytes(bad), spl, self.sym)
        self.refuse("runs past the end", self.base[:-0x2000], spl, self.sym)
        self.refuse("is not a FIT", self.base[:sc.FIT_OFFSET] + dtb() + bytes(0x4000), spl, self.sym)
        bad = bytearray(self.base)
        bad[sc.FIT_OFFSET + 0x60:sc.FIT_OFFSET + 0x80] = b"\xff" * 0x20
        self.refuse("devicetree|FIT", bytes(bad), spl, self.sym)

    def test_refuses_wrong_spl(self):
        self.refuse("too short", self.base, b"", self.sym)
        self.refuse("does not start with a branch", self.base, bytes(0x3000), self.sym)
        self.refuse("does not start with a branch", self.base, self.base, self.sym)   # a whole image
        nodtb = make_spl()[:0x2000] + bytes(64)
        self.refuse("no devicetree behind", self.base, nodtb, self.sym)
        self.refuse("code, data and devicetree", self.base, make_spl()[:-8], self.sym)
        big = bytearray(make_spl())
        struct.pack_into("<Q", big, 0x10, sc.SPL_MAX_SIZE + 8)
        self.refuse("its own size word", self.base, bytes(big), self.sym)
        # an SPL with the firmware still behind it
        im = sc.Image(self.base)
        self.refuse("behind its devicetree", self.base,
                    self.base[sc.HDR:im.loaded_end], None)

    def test_refuses_raw_spl_without_sym(self):
        self.refuse("needs --sym", self.base, make_spl())

    def test_refuses_sym_file_of_another_build(self):
        other = sym_file(table_at=0x8000)             # past this SPL's code
        try:
            self.refuse("outside the new SPL", self.base, make_spl(), other)
        finally:
            os.unlink(other)
        empty = tempfile.NamedTemporaryFile("w", suffix=".sym", delete=False)
        empty.write("nothing\n")
        empty.close()
        try:
            self.refuse("no symbol", self.base, make_spl(), empty.name)
        finally:
            os.unlink(empty.name)

    def test_refuses_spl_reaching_the_fit_or_the_stack(self):
        spl = make_spl(code_len=sc.SPL_MAX_SIZE)
        base = make_image()
        # grow the firmware so that SPL + firmware pass the OCRAM bound
        global FW
        saved = dict(FW)
        try:
            FW["ddr_1d_imem_fw"] = b"\xA1" * 0x14000
            self.refuse("too close to the SPL's stack", make_image(), spl, self.sym)
        finally:
            FW.clear()
            FW.update(saved)
        self.assertEqual(len(sc.compose(base, spl, self.sym)), len(base))

    def test_refuses_bl31_that_does_not_fit(self):
        spl = make_spl()
        self.refuse("has room for", self.base, spl, self.sym, bl31=b"\xC7" * 0x5001)
        self.refuse("is not a BL31", self.base, spl, self.sym, bl31=b"\xC7" * 16)
        sc.compose(self.base, spl, self.sym, bl31=b"\xC7" * 0x5000)

    def test_refuses_mark_on_tiny_payload(self):
        base = make_image(fit=make_fit(payload=b"0123456789"))
        self.refuse("--mark", base, make_spl(), self.sym, mark=True)


if __name__ == "__main__":
    unittest.main()

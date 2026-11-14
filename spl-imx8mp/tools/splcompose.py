#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""splcompose.py -- put another U-Boot SPL into an i.MX8M Plus boot image.

The boot image of the Verdin iMX8M Plus (U-Boot's binman "flash.bin", the
content of the eMMC boot partition from offset 0) is

    0x00000  IVT (0x20 bytes) and boot data (0x0c), 0x40 bytes in all
    0x00040  u-boot-spl.bin: code and data, then the SPL's devicetree
             the four LPDDR4 training firmware files, each from a multiple of
             4 bytes on (padding 0xff); the SPL finds them through eight
             values binman wrote into its .binman_sym section (address and
             size of each) and a ninth, the magic 'BSYM', that says they are
             there
             zeros up to the next 4 KiB, then 8 KiB of zeros (the CSF area)
    0x58000  the FIT with the next stages (uboot, atf, fdt-1); the SPL looks
             for it in what the ROM streams after the part above

The Boot ROM loads "boot data length" bytes from offset 0 to "boot data
start" (0x91ffc0) and jumps to the IVT's entry (0x920000). Replacing the SPL
therefore means: the new SPL at 0x40, the firmware files behind it at their
new addresses, those addresses in the new SPL's .binman_sym, and an IVT and
boot data whose CSF pointer and length follow from the new size
(tools/imx8mimage.c). Everything from the FIT on is copied as it is, so the
tool does not care what the FIT's payload is.

  splcompose.py info    IMAGE
  splcompose.py extract IMAGE -o SPL.bin
  splcompose.py compose --base IMAGE --spl u-boot-spl.bin [--sym u-boot-spl.sym]
                        [--bl31 bl31.bin] [--mark] [--limit BYTES] -o OUT
  splcompose.py diff    A B

compose
  --spl   spl/u-boot-spl.bin of a U-Boot build, or the output of "extract".
  --sym   spl/u-boot-spl.sym of that build (objdump -t): where .binman_sym
          is. Not needed for an SPL that already carries the magic (the
          output of "extract"): there the table is found by it.
  --bl31  replace the FIT's "atf" payload (a BL31 built with another log
          level). It must fit the room the old one had; positions stay.
  --mark  add "yk,head" and "yk,tail" (the payload's first and last sixteen
          bytes) to the FIT's firmware node: what an SPL built with
          SPL_YK_DIRECT_LOAD needs to stream that payload to its load
          address. An SPL without the option ignores them.
  --limit refuse a result larger than this (default 0x3FDE00: the boot
          partition up to U-Boot's environment; 0 = no limit).

Without --bl31 and --mark, composing an image with the SPL extracted from it
gives the image back byte for byte.

Standard library only. No signing: for boards whose HAB is open.
"""
import argparse
import hashlib
import re
import struct
import sys

IVT_TAG = 0x412000D1            # tag 0xD1, length 0x0020, version 0x41
HDR = 0x40                      # sizeof(imx_header_v3_t): IVT, boot data, padding
ALIGN_SIZE = 0x1000             # tools/imx8mimage.c
CSF_SIZE = 0x2000               # tools/imx8mimage.c: "8K region dummy CSF"
FIT_OFFSET = 0x58000            # binman: fit { offset = <0x58000>; }
FDT_MAGIC = 0xD00DFEED
BSYM = 0x4D595342               # include/binman_sym.h BINMAN_SYM_MAGIC_VALUE
SPL_TEXT_BASE = 0x920000        # CONFIG_SPL_TEXT_BASE
SPL_MAX_SIZE = 0x26000          # CONFIG_SPL_MAX_SIZE (code and data, no devicetree)
# The SPL's stack starts at 0x960000 (CONFIG_SPL_STACK) and grows down; below
# it lie the global data and the 16 KiB early malloc pool
# (CONFIG_SPL_SYS_MALLOC_F_LEN). What the ROM loads must end below that:
# 32 KiB are left for the stack, the global data and the pool.
RAM_END_LIMIT = 0x958000
DEFAULT_LIMIT = 0x3FDE00
FW_ORDER = ("ddr_1d_imem_fw", "ddr_1d_dmem_fw", "ddr_2d_imem_fw", "ddr_2d_dmem_fw")
PAD = b"\xff"                   # binman: pad-byte of the u-boot-spl-ddr section
MARK = 16

FDT_BEGIN_NODE, FDT_END_NODE, FDT_PROP, FDT_NOP, FDT_END = 1, 2, 3, 4, 9


class ImageError(ValueError):
    pass


def align(v, a):
    return (v + a - 1) // a * a


def sha(b):
    return hashlib.sha256(b).hexdigest()


# --- a minimal flattened-devicetree reader and writer -------------------------

class Node:
    def __init__(self, name):
        self.name = name
        self.props = []      # [[name, bytes]], in order
        self.children = []

    def prop(self, name):
        for n, v in self.props:
            if n == name:
                return v
        return None

    def set(self, name, value):
        for p in self.props:
            if p[0] == name:
                p[1] = value
                return
        self.props.append([name, value])

    def child(self, name):
        for c in self.children:
            if c.name == name:
                return c
        return None


def fdt_parse(blob):
    if len(blob) < 40:
        raise ImageError("too short for a devicetree header")
    magic, total, off_struct, off_strings = struct.unpack_from(">IIII", blob, 0)
    if magic != FDT_MAGIC:
        raise ImageError("no devicetree magic (0x%08x)" % magic)
    if total > len(blob) or off_struct >= total or off_strings >= total:
        raise ImageError("devicetree header points outside the data (total %d of %d)" % (total, len(blob)))

    def string_at(off):
        start = off_strings + off
        end = blob.find(b"\0", start, total)
        if end < 0:
            raise ImageError("devicetree string table is not terminated")
        return blob[start:end].decode()

    pos = off_struct
    stack, root = [], None
    try:
        while True:
            (tok,) = struct.unpack_from(">I", blob, pos)
            pos += 4
            if tok == FDT_BEGIN_NODE:
                end = blob.index(b"\0", pos)
                node = Node(blob[pos:end].decode())
                pos = (end + 4) & ~3
                if stack:
                    stack[-1].children.append(node)
                elif root is None:
                    root = node
                else:
                    raise ImageError("devicetree has two root nodes")
                stack.append(node)
            elif tok == FDT_END_NODE:
                stack.pop()
            elif tok == FDT_PROP:
                length, nameoff = struct.unpack_from(">II", blob, pos)
                pos += 8
                if pos + length > total:
                    raise ImageError("devicetree property runs past the end")
                stack[-1].props.append([string_at(nameoff), blob[pos:pos + length]])
                pos = (pos + length + 3) & ~3
            elif tok == FDT_NOP:
                continue
            elif tok == FDT_END:
                if stack or root is None:
                    raise ImageError("devicetree ends inside a node")
                return root, total
            else:
                raise ImageError("bad devicetree token %d at 0x%x" % (tok, pos - 4))
    except (struct.error, IndexError, ValueError) as e:
        if isinstance(e, ImageError):
            raise
        raise ImageError("devicetree structure is damaged (%s)" % e)


def fdt_build(root):
    strings, offsets = bytearray(), {}

    def name_off(name):
        if name not in offsets:
            offsets[name] = len(strings)
            strings.extend(name.encode() + b"\0")
        return offsets[name]

    st = bytearray()

    def pad4():
        while len(st) % 4:
            st.append(0)

    def emit(node):
        st.extend(struct.pack(">I", FDT_BEGIN_NODE))
        st.extend(node.name.encode() + b"\0")
        pad4()
        for n, v in node.props:
            st.extend(struct.pack(">III", FDT_PROP, len(v), name_off(n)))
            st.extend(v)
            pad4()
        for c in node.children:
            emit(c)
        st.extend(struct.pack(">I", FDT_END_NODE))

    emit(root)
    st.extend(struct.pack(">I", FDT_END))
    off_rsv = 40
    off_struct = off_rsv + 16                 # one empty reservation entry
    off_strings = off_struct + len(st)
    total = off_strings + len(strings)
    hdr = struct.pack(">10I", FDT_MAGIC, total, off_struct, off_strings,
                      off_rsv, 17, 16, 0, len(strings), len(st))
    return hdr + bytes(16) + bytes(st) + bytes(strings)


def get_u32(v):
    return struct.unpack(">I", v)[0] if v is not None and len(v) == 4 else None


def get_str(v):
    return v.split(b"\0")[0].decode(errors="replace") if v is not None else None


# --- the image -----------------------------------------------------------------

class Spl:
    """A u-boot-spl.bin: code and data, the devicetree, the .binman_sym table."""

    def __init__(self, blob, sym_path=None, what="the SPL"):
        self.what = what
        if len(blob) < 0x40:
            raise ImageError("%s is too short (%d bytes)" % (what, len(blob)))
        # arch/arm/cpu/armv8/start.S: "b reset" at 0, _TEXT_BASE at 8,
        # _end - _start at 0x10.
        if (struct.unpack_from("<I", blob, 0)[0] & 0xFC000000) != 0x14000000:
            raise ImageError("%s does not start with a branch (0x%08x): not an arm64 U-Boot SPL" % (
                what, struct.unpack_from("<I", blob, 0)[0]))
        self.code_len = struct.unpack_from("<Q", blob, 0x10)[0]
        if self.code_len % 4 or not 0x1000 <= self.code_len <= SPL_MAX_SIZE:
            raise ImageError("%s: its own size word says %d bytes of code and data (0x1000 .. 0x%x expected)" % (
                what, self.code_len, SPL_MAX_SIZE))
        if self.code_len + 8 > len(blob):
            raise ImageError("%s: %d bytes, but its code and data alone are %d" % (what, len(blob), self.code_len))
        magic, total = struct.unpack_from(">II", blob, self.code_len)
        if magic != FDT_MAGIC:
            raise ImageError("%s: no devicetree behind its code and data (0x%08x at 0x%x)" % (
                what, magic, self.code_len))
        self.dtb_len = total
        self.length = self.code_len + total
        if self.length > len(blob):
            raise ImageError("%s: %d bytes, but code, data and devicetree are %d" % (what, len(blob), self.length))
        self.blob = bytearray(blob[:self.length])
        self.trailing = bytes(blob[self.length:])
        self.table = self._find_table(sym_path)   # {name: (offset of pos, offset of size)}, "magic": offset

    def _find_table(self, sym_path):
        if sym_path:
            syms = {}
            with open(sym_path) as f:
                for line in f:
                    m = re.match(r"^([0-9a-f]{16}) .{7} \S+\s+[0-9a-f]{16} (?:\.hidden )?(_binman_\S+)$", line.rstrip())
                    if m:
                        syms[m.group(2)] = int(m.group(1), 16) - SPL_TEXT_BASE
            table = {}
            for fw in FW_ORDER:
                try:
                    table[fw] = (syms["_binman_%s_prop_image_pos" % fw], syms["_binman_%s_prop_size" % fw])
                except KeyError as e:
                    raise ImageError("%s: no symbol %s" % (sym_path, e.args[0]))
            if "_binman_sym_magic" not in syms:
                raise ImageError("%s: no symbol _binman_sym_magic" % sym_path)
            table["magic"] = syms["_binman_sym_magic"]
            for off in [table["magic"]] + [o for fw in FW_ORDER for o in table[fw]]:
                if off % 8 or not 0 <= off <= self.code_len - 8:
                    raise ImageError("%s: .binman_sym symbol at 0x%x is outside %s" % (sym_path, off, self.what))
            return table
        # An SPL binman has processed: the magic is there, and the eight
        # values before it are four (size, address) pairs.
        hits = []
        needle = struct.pack("<Q", BSYM)
        i = self.blob.find(needle, 64, self.code_len)
        while i >= 0:
            if i % 8 == 0:
                hits.append(i)
            i = self.blob.find(needle, i + 1, self.code_len)
        if len(hits) != 1:
            raise ImageError("%s: %d binman symbol tables found by their magic; one is needed "
                             "(an SPL straight from a build needs --sym)" % (self.what, len(hits)))
        m = hits[0]
        pairs = []
        for k in range(4):
            size_off, pos_off = m - 64 + 16 * k, m - 56 + 16 * k
            pairs.append((struct.unpack_from("<Q", self.blob, pos_off)[0], pos_off, size_off))
        pairs.sort()                              # by address: the order in the image
        table = {fw: (p[1], p[2]) for fw, p in zip(FW_ORDER, pairs)}
        table["magic"] = m
        return table

    def fw_values(self):
        """[(name, address, size)] as the table has them."""
        return [(fw, struct.unpack_from("<Q", self.blob, self.table[fw][0])[0],
                 struct.unpack_from("<Q", self.blob, self.table[fw][1])[0]) for fw in FW_ORDER]

    def has_magic(self):
        return struct.unpack_from("<Q", self.blob, self.table["magic"])[0] == BSYM

    def set_fw(self, values):
        for fw, addr, size in values:
            struct.pack_into("<Q", self.blob, self.table[fw][0], addr)
            struct.pack_into("<Q", self.blob, self.table[fw][1], size)
        struct.pack_into("<Q", self.blob, self.table["magic"], BSYM)


class Image:
    """A boot image taken apart."""

    def __init__(self, img, what="the image"):
        self.img = img
        self.what = what
        if len(img) < FIT_OFFSET + 40:
            raise ImageError("%s is %d bytes: too short for a boot image (the FIT is at 0x%x)" % (
                what, len(img), FIT_OFFSET))
        ivt = struct.unpack_from("<8I", img, 0)
        if ivt[0] != IVT_TAG:
            raise ImageError("%s: no i.MX IVT at offset 0 (0x%08x)" % (what, ivt[0]))
        self.entry, self.dcd, self.boot_data_ptr, self.self_addr, self.csf = ivt[1], ivt[3], ivt[4], ivt[5], ivt[6]
        if self.boot_data_ptr != self.self_addr + 0x20:
            raise ImageError("%s: boot data pointer 0x%x is not IVT + 0x20 (0x%x)" % (
                what, self.boot_data_ptr, self.self_addr + 0x20))
        if self.entry != self.self_addr + HDR:
            raise ImageError("%s: entry 0x%x is not IVT + 0x%x (0x%x)" % (what, self.entry, HDR, self.self_addr + HDR))
        if self.entry != SPL_TEXT_BASE:
            raise ImageError("%s: entry 0x%x, not the SPL's 0x%x" % (what, self.entry, SPL_TEXT_BASE))
        if self.dcd:
            raise ImageError("%s: the IVT has a DCD pointer (0x%x)" % (what, self.dcd))
        self.bd_start, self.bd_length, self.bd_plugin = struct.unpack_from("<3I", img, 0x20)
        if self.bd_start != self.self_addr or self.bd_plugin:
            raise ImageError("%s: boot data start 0x%x plugin %d (IVT self 0x%x, 0 expected)" % (
                what, self.bd_start, self.bd_plugin, self.self_addr))
        if self.csf != self.self_addr + self.bd_length - CSF_SIZE or self.bd_length % ALIGN_SIZE:
            raise ImageError("%s: boot data length 0x%x and CSF pointer 0x%x do not belong together" % (
                what, self.bd_length, self.csf))
        if self.bd_length > FIT_OFFSET:
            raise ImageError("%s: boot data length 0x%x reaches into the FIT at 0x%x" % (
                what, self.bd_length, FIT_OFFSET))
        self.spl = Spl(img[HDR:self.bd_length - CSF_SIZE], what="the SPL in " + what)
        if not self.spl.has_magic():
            raise ImageError("%s: its SPL has no binman symbol values" % what)
        # the firmware files
        self.fw = []
        expect = align(self.spl.length, 4)
        for fw, addr, size in self.spl.fw_values():
            off = addr - SPL_TEXT_BASE
            if off != expect or size == 0 or off + size > self.bd_length - CSF_SIZE - HDR:
                raise ImageError("%s: %s at 0x%x + %d does not follow what is before it (0x%x expected)" % (
                    what, fw, addr, size, SPL_TEXT_BASE + expect))
            self.fw.append((fw, bytes(img[HDR + off:HDR + off + size])))
            expect = align(off + size, 4)
        self.loaded_end = HDR + expect                # image offset behind the last firmware file
        if self.bd_length != align(self.loaded_end, ALIGN_SIZE) + CSF_SIZE:
            raise ImageError("%s: boot data length 0x%x, but SPL and firmware end at 0x%x" % (
                what, self.bd_length, self.loaded_end))
        self.fit_root, self.fit_size = fdt_parse(img[FIT_OFFSET:])
        images = self.fit_root.child("images")
        confs = self.fit_root.child("configurations")
        if images is None or confs is None:
            raise ImageError("%s: the devicetree at 0x%x is not a FIT" % (what, FIT_OFFSET))
        self.images = {}
        for node in images.children:
            size, pos = get_u32(node.prop("data-size")), get_u32(node.prop("data-position"))
            if size is None or pos is None:
                raise ImageError("%s: FIT image %s has no data-position/data-size" % (what, node.name))
            if FIT_OFFSET + pos + size > len(img):
                raise ImageError("%s: FIT image %s (0x%x + %d) runs past the end" % (what, node.name, pos, size))
            if pos < self.fit_size:
                raise ImageError("%s: FIT image %s at 0x%x lies inside the FIT header" % (what, node.name, pos))
            self.images[node.name] = (node, pos, size)
        conf = confs.child(get_str(confs.prop("default")) or "")
        if conf is None:
            raise ImageError("%s: the FIT has no default configuration" % what)
        self.firmware = get_str(conf.prop("firmware"))
        if self.firmware not in self.images:
            raise ImageError("%s: the FIT's firmware %r is not one of its images" % (what, self.firmware))

    def payload(self, name):
        _, pos, size = self.images[name]
        return self.img[FIT_OFFSET + pos:FIT_OFFSET + pos + size]

    def regions(self):
        """[(start, end, label)] covering the image, for "diff"."""
        r = [(0, 0x20, "IVT"), (0x20, HDR, "boot data"),
             (HDR, HDR + self.spl.code_len, "SPL code and data"),
             (HDR + self.spl.code_len, HDR + self.spl.length, "SPL devicetree")]
        pos = HDR + self.spl.length
        for (fw, addr, size) in self.spl.fw_values():
            off = HDR + addr - SPL_TEXT_BASE
            if off > pos:
                r.append((pos, off, "padding before " + fw))
            r.append((off, off + size, fw))
            pos = off + size
        r.append((pos, self.bd_length - CSF_SIZE, "padding to 4 KiB"))
        r.append((self.bd_length - CSF_SIZE, self.bd_length, "CSF area"))
        r.append((self.bd_length, FIT_OFFSET, "gap before the FIT"))
        r.append((FIT_OFFSET, FIT_OFFSET + self.fit_size, "FIT header"))
        pos = FIT_OFFSET + self.fit_size
        for name, (_, p, size) in sorted(self.images.items(), key=lambda kv: kv[1][1]):
            if FIT_OFFSET + p > pos:
                r.append((pos, FIT_OFFSET + p, "gap before " + name))
            r.append((FIT_OFFSET + p, FIT_OFFSET + p + size, "FIT image " + name))
            pos = FIT_OFFSET + p + size
        if pos < len(self.img):
            r.append((pos, len(self.img), "behind the FIT"))
        return r

    def describe(self, out=sys.stdout):
        p = lambda *a: print(*a, file=out)
        p("%s: %d bytes (0x%x), sha256 %s" % (self.what, len(self.img), len(self.img), sha(self.img)))
        p("  IVT: entry 0x%x self 0x%x boot data 0x%x csf 0x%x" % (
            self.entry, self.self_addr, self.boot_data_ptr, self.csf))
        p("  boot data: start 0x%x length 0x%x (the ROM loads image 0x0 .. 0x%x to 0x%x .. 0x%x)" % (
            self.bd_start, self.bd_length, self.bd_length, self.bd_start, self.bd_start + self.bd_length))
        p("  SPL: %d bytes at 0x%x (code and data %d, devicetree %d), sha256 %s" % (
            self.spl.length, HDR, self.spl.code_len, self.spl.dtb_len, sha(bytes(self.spl.blob))[:16]))
        p("  binman symbols at SPL 0x%x (magic at 0x%x):" % (
            min(min(self.spl.table[fw]) for fw in FW_ORDER), self.spl.table["magic"]))
        for (fw, addr, size), (_, blob) in zip(self.spl.fw_values(), self.fw):
            p("    %-15s 0x%x (image 0x%05x) %5d bytes sha256 %s" % (
                fw, addr, HDR + addr - SPL_TEXT_BASE, size, sha(blob)[:16]))
        p("  SPL and firmware end at image 0x%x, RAM 0x%x; CSF area 0x%x .. 0x%x; then zeros to the FIT" % (
            self.loaded_end, self.self_addr + self.loaded_end, self.bd_length - CSF_SIZE, self.bd_length))
        p("  FIT at 0x%x: header %d bytes, firmware %r" % (FIT_OFFSET, self.fit_size, self.firmware))
        for name, (node, pos, size) in self.images.items():
            load = get_u32(node.prop("load"))
            marks = " yk,head/tail" if node.prop("yk,head") is not None else ""
            p("    %-7s pos 0x%06x (image 0x%06x) size 0x%06x load %s sha256 %s%s" % (
                name, pos, FIT_OFFSET + pos, size, "0x%x" % load if load is not None else "-",
                sha(self.payload(name))[:16], marks))


def compose(base_bytes, spl_bytes, sym_path=None, bl31=None, mark=False, limit=DEFAULT_LIMIT):
    base = Image(base_bytes, "the base image")
    spl = Spl(spl_bytes, sym_path, "the new SPL")
    if spl.trailing.strip(b"\0\xff"):
        raise ImageError("the new SPL has %d bytes behind its devicetree: is it a u-boot-spl-ddr.bin?" % len(spl.trailing))

    # the part the ROM loads
    part = bytearray(spl.blob)
    values = []
    for fw, blob in base.fw:
        part.extend(PAD * (align(len(part), 4) - len(part)))
        values.append((fw, SPL_TEXT_BASE + len(part), len(blob)))
        part.extend(blob)
    part.extend(PAD * (align(len(part), 4) - len(part)))
    spl.set_fw(values)
    part[:spl.length] = spl.blob
    loaded = HDR + len(part)
    aligned = align(loaded, ALIGN_SIZE)
    bd_length = aligned + CSF_SIZE
    self_addr = SPL_TEXT_BASE - HDR
    if self_addr + loaded > RAM_END_LIMIT:
        raise ImageError("SPL and firmware end at 0x%x in the OCRAM, above 0x%x: too close to the SPL's stack "
                         "(0x960000 down) and early malloc pool" % (self_addr + loaded, RAM_END_LIMIT))
    if bd_length > FIT_OFFSET:
        raise ImageError("SPL, firmware and CSF area are 0x%x bytes: they reach the FIT at 0x%x" % (bd_length, FIT_OFFSET))
    if base_bytes[base.bd_length:FIT_OFFSET].strip(b"\0"):
        raise ImageError("the base image has data between its CSF area (0x%x) and the FIT (0x%x): "
                         "not a layout this tool knows" % (base.bd_length, FIT_OFFSET))

    out = bytearray(FIT_OFFSET)
    out[0:HDR] = base_bytes[0:HDR]
    struct.pack_into("<8I", out, 0, IVT_TAG, SPL_TEXT_BASE, 0, 0, self_addr + 0x20, self_addr,
                     self_addr + aligned, 0)
    struct.pack_into("<3I", out, 0x20, self_addr, bd_length, 0)
    out[HDR:HDR + len(part)] = part

    # the FIT and what follows it
    fit = bytearray(base_bytes[FIT_OFFSET:])
    rebuilt = False
    if bl31 is not None:
        if "atf" not in base.images:
            raise ImageError("--bl31: the base image's FIT has no image named atf")
        node, pos, size = base.images["atf"]
        nxt = min([p for (_, p, _) in base.images.values() if p > pos] + [len(fit)])
        if len(bl31) > nxt - pos:
            raise ImageError("--bl31: %d bytes, but the FIT has room for %d at atf's position" % (len(bl31), nxt - pos))
        if len(bl31) < 0x1000:
            raise ImageError("--bl31: %d bytes is not a BL31" % len(bl31))
        fit[pos:pos + max(size, len(bl31))] = bl31 + bytes(max(size, len(bl31)) - len(bl31))
        node.set("data-size", struct.pack(">I", len(bl31)))
        rebuilt = True
    if mark:
        node, pos, size = base.images[base.firmware]
        if size < 2 * MARK:
            raise ImageError("--mark: the firmware payload is %d bytes" % size)
        payload = fit[pos:pos + size]
        node.set("yk,head", bytes(payload[:MARK]))
        node.set("yk,tail", bytes(payload[-MARK:]))
        rebuilt = True
    if rebuilt:
        hdr = fdt_build(base.fit_root)
        first = min(p for (_, p, _) in base.images.values())
        if len(hdr) > first:
            raise ImageError("the FIT header would be %d bytes; the first image is at 0x%x" % (len(hdr), first))
        fit[0:first] = hdr + bytes(first - len(hdr))
    out.extend(fit)
    out = bytes(out)
    if limit and len(out) > limit:
        raise ImageError("the image is %d bytes (0x%x), over the limit 0x%x" % (len(out), len(out), limit))

    verify(out, base, bytes(spl.blob), bl31, mark)
    return out


def verify(out, base, spl_blob, bl31, mark):
    """Read the result back the way the ROM and the SPL will."""
    res = Image(out, "the result")
    def need(cond, msg):
        if not cond:
            raise ImageError("internal: the result fails its check: " + msg)
    need(bytes(res.spl.blob) == spl_blob, "the SPL in the result is not the SPL given")
    need(res.spl.has_magic(), "no binman magic")
    need([b for _, b in res.fw] == [b for _, b in base.fw], "the firmware files changed")
    for (fw, addr, size), (_, blob) in zip(res.spl.fw_values(), res.fw):
        off = HDR + addr - SPL_TEXT_BASE
        need(out[off:off + size] == blob and off + size <= res.bd_length - CSF_SIZE,
             "%s is not where the SPL's table says" % fw)
    need(res.bd_length >= res.loaded_end + CSF_SIZE, "the ROM's length does not cover SPL and firmware")
    need(not out[res.bd_length:FIT_OFFSET].strip(b"\0"), "data between the CSF area and the FIT")
    need(set(res.images) == set(base.images) and res.firmware == base.firmware, "the FIT's images changed")
    for name, (node, pos, size) in res.images.items():
        bnode, bpos, bsize = base.images[name]
        need(pos == bpos, "%s moved" % name)
        if name == "atf" and bl31 is not None:
            need(res.payload(name) == bl31, "atf is not the BL31 given")
        else:
            need(res.payload(name) == base.payload(name), "%s changed" % name)
        for key in ("load", "entry", "type", "os", "arch", "compression"):
            need(node.prop(key) == bnode.prop(key), "%s: %s changed" % (name, key))
    if mark:
        node = res.images[res.firmware][0]
        p = res.payload(res.firmware)
        need(node.prop("yk,head") == p[:MARK] and node.prop("yk,tail") == p[-MARK:], "the marks are wrong")
    if bl31 is None and not mark:
        need(out[FIT_OFFSET:] == base.img[FIT_OFFSET:], "the FIT changed")
    return res


def diff(a, b, out=sys.stdout):
    """What differs between two images, part by part.

    Each part of B (IVT, SPL, each firmware file, the FIT header, each FIT
    image, the gaps) is compared with the part of the same name in A, wherever
    that lies in A: a part that only moved is said to have moved.
    Returns the number of parts whose content differs.
    """
    ia, ib = Image(a, "A"), Image(b, "B")
    ra = {label: (start, end) for start, end, label in ia.regions()}
    changed = 0
    for start, end, label in ib.regions():
        xb = b[start:end]
        if label not in ra:
            print("  0x%06x .. 0x%06x  %-29s only in the second image (%d bytes)" % (start, end, label, end - start),
                  file=out)
            changed += 1
            continue
        sa, ea = ra[label]
        xa = a[sa:ea]
        where = "" if (sa, ea) == (start, end) else " (was at 0x%06x .. 0x%06x)" % (sa, ea)
        if xa == xb:
            if where:
                print("  0x%06x .. 0x%06x  %-29s same %d bytes, moved%s" % (start, end, label, end - start, where),
                      file=out)
            continue
        changed += 1
        fill = set(xa) | set(xb)
        if len(xa) != len(xb) and len(fill) == 1:
            what = "%d bytes of 0x%02x, were %d" % (len(xb), xb[0] if xb else xa[0], len(xa))
        elif len(xa) != len(xb):
            what = "%d bytes, were %d" % (len(xb), len(xa))
        else:
            n = sum(1 for x, y in zip(xa, xb) if x != y)
            first = next(i for i, (x, y) in enumerate(zip(xa, xb)) if x != y)
            last = max(i for i, (x, y) in enumerate(zip(xa, xb)) if x != y)
            what = "%d of %d bytes differ (0x%06x .. 0x%06x)" % (n, len(xb), start + first, start + last + 1)
        print("  0x%06x .. 0x%06x  %-29s %s%s" % (start, end, label, what, where), file=out)
    for label in ra:
        if label not in {r[2] for r in ib.regions()}:
            print("  %-29s only in the first image" % label, file=out)
            changed += 1
    if len(a) != len(b):
        print("  sizes: %d and %d bytes" % (len(a), len(b)), file=out)
    print("  %d parts differ; every part not listed is the same bytes at the same place" % changed, file=out)
    return changed


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)
    p = sub.add_parser("info", help="print the layout of a boot image")
    p.add_argument("image")
    p = sub.add_parser("extract", help="write the image's u-boot-spl.bin (binman's values still in it)")
    p.add_argument("image")
    p.add_argument("-o", "--output", required=True)
    p = sub.add_parser("compose", help="replace the SPL of a boot image")
    p.add_argument("--base", required=True)
    p.add_argument("--spl", required=True)
    p.add_argument("--sym")
    p.add_argument("--bl31")
    p.add_argument("--mark", action="store_true")
    p.add_argument("--limit", type=lambda s: int(s, 0), default=DEFAULT_LIMIT)
    p.add_argument("-o", "--output", required=True)
    p = sub.add_parser("diff", help="name the byte ranges in which two images differ")
    p.add_argument("a")
    p.add_argument("b")
    a = ap.parse_args(argv)
    try:
        if a.cmd == "info":
            Image(open(a.image, "rb").read(), a.image).describe()
        elif a.cmd == "extract":
            im = Image(open(a.image, "rb").read(), a.image)
            with open(a.output, "wb") as f:
                f.write(im.spl.blob)
            print("wrote %s: %d bytes, sha256 %s" % (a.output, len(im.spl.blob), sha(bytes(im.spl.blob))))
        elif a.cmd == "compose":
            base = open(a.base, "rb").read()
            out = compose(base, open(a.spl, "rb").read(), a.sym,
                          open(a.bl31, "rb").read() if a.bl31 else None, a.mark, a.limit)
            with open(a.output, "wb") as f:
                f.write(out)
            Image(out, a.output).describe()
            print("against %s:" % a.base)
            diff(base, out)
        else:
            diff(open(a.a, "rb").read(), open(a.b, "rb").read())
    except ImageError as e:
        print("splcompose: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())

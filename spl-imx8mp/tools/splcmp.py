#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""splcmp.py -- how close is a built U-Boot SPL to the SPL in a boot image?

  splcmp.py --image IMAGE --spl spl/u-boot-spl-nodtb.bin --sym spl/u-boot-spl.sym
            [--dtb spl/u-boot-spl.dtb]

The two were built by different compilers (deps.lock), so the linker placed
the functions and the read-only data at other addresses and every
PC-relative operand differs. The comparison therefore masks what depends on
placement and nothing else:

  b/bl imm26, b.cond/cbz/cbnz imm19, tbz/tbnz imm14, adr/adrp imm21,
  ldr (literal) imm19, and the imm12 of an "add Xd, Xn, #imm" or of a load
  or store "[Xn, #imm]" whose Xn still holds what an adrp (or such an add)
  put there: the low twelve bits of a symbol's address. A register stops
  holding one when an instruction writes it, at a bl (x0 to x18) and at a
  ret.

Each function of the build (the .sym file's FUNC symbols, objdump -t format)
is then searched, masked, in the image's SPL, masked. A function found is
instruction for instruction the same code up to where things are; one not
found is printed with the longest run of its instructions that is found.
Read-only data is compared as the set of strings.

Standard library only.
"""
import argparse
import difflib
import re
import struct
import sys

IVT_TAG = 0x412000D1
HDR = 0x40


def mask_words(code):
    """Return the code with placement-dependent operand bits cleared."""
    n = len(code) // 4
    words = list(struct.unpack("<%dI" % n, code[:n * 4]))
    out = []
    sym = set()                        # registers holding (part of) a symbol's address
    for w in words:
        m = w
        rd, rn = w & 31, (w >> 5) & 31
        if (w & 0x7C000000) == 0x14000000:            # b, bl
            m = w & 0xFC000000
            if w & 0x80000000:                        # bl: x0..x18 are the callee's
                sym = {r for r in sym if r >= 19}
        elif (w & 0xFF000010) == 0x54000000:          # b.cond
            m = w & 0xFF00001F
        elif (w & 0x7E000000) == 0x34000000:          # cbz, cbnz
            m = w & 0xFF00001F
        elif (w & 0x7E000000) == 0x36000000:          # tbz, tbnz
            m = w & 0xFFF8001F
        elif (w & 0x1F000000) == 0x10000000:          # adr, adrp
            m = w & 0x9F00001F
            sym.add(rd)
        elif (w & 0x3B000000) == 0x18000000:          # ldr (literal)
            m = w & 0xFF00001F
            sym.discard(rd)
        elif (w & 0xFFC00000) == 0x91000000:          # add Xd, Xn, #imm12
            if rn in sym:
                m = w & 0xFFC003FF
                sym.add(rd)
            else:
                sym.discard(rd)
        elif (w & 0x3B000000) == 0x39000000:          # ldr/str Rt, [Xn, #imm12 scaled]
            if rn in sym:
                m = w & 0xFFC003FF
            if w & 0x00400000:                        # a load writes Rt
                sym.discard(rd)
        elif w == 0xD65F03C0:                         # ret
            sym.clear()
        else:
            # Anything else that may write a register: its low five bits
            # name the destination in every data-processing and load form.
            sym.discard(rd)
        out.append(m)
    return struct.pack("<%dI" % n, *out)


def functions(sym_path, base, size):
    """[(name, offset, length)] of the FUNC symbols inside the binary."""
    out = []
    for line in open(sym_path):
        m = re.match(r"^([0-9a-f]{16}) (.{7}) (\S+)\s+([0-9a-f]{16}) (?:\.hidden )?(\S+)$", line.rstrip())
        if not m or "F" not in m.group(2):
            continue
        addr, length, name = int(m.group(1), 16), int(m.group(4), 16), m.group(5)
        if length and base <= addr and addr + length <= base + size and addr % 4 == 0:
            out.append((name, addr - base, length & ~3))
    return sorted(set(out), key=lambda f: f[1])


def section_start(sym_path, section, base):
    for line in open(sym_path):
        m = re.match(r"^([0-9a-f]{16}) l    d  (\S+)\s+0+ (\S+)$", line.rstrip())
        if m and m.group(2) == section:
            return int(m.group(1), 16) - base
    return None


def objects(sym_path, base, size):
    """[(name, offset, length)] of the data objects (OBJECT symbols) inside the binary."""
    out = []
    for line in open(sym_path):
        m = re.match(r"^([0-9a-f]{16}) (.{7}) (\S+)\s+([0-9a-f]{16}) (?:\.hidden )?(\S+)$", line.rstrip())
        if not m or "O" not in m.group(2) or m.group(3) in (".bss", ".binman_sym"):
            continue
        addr, length, name = int(m.group(1), 16), int(m.group(4), 16), m.group(5)
        if length and base <= addr and addr + length <= base + size:
            out.append((name, addr - base, length))
    return sorted(set(out), key=lambda f: f[1])


def mask_pointers(blob, base, at=0):
    """Zero every aligned 64-bit word that is an address inside the SPL (base .. base + 256 KiB)."""
    out = bytearray(blob)
    for i in range((-at) % 8, len(out) - 7, 8):
        v = struct.unpack_from("<Q", out, i)[0]
        if base <= v < base + 0x40000:
            struct.pack_into("<Q", out, i, 0)
    return bytes(out)


def strings(blob, minlen=6):
    return set(re.findall(rb"[\x20-\x7e]{%d,}" % minlen, blob))


def longest_run(needle, hay):
    """Longest prefix-anchored-anywhere run of whole words of needle found in hay."""
    best = 0
    n = len(needle) // 4
    i = 0
    while i < n:
        lo, hi = 1, n - i
        if hay.find(needle[i * 4:(i + 1) * 4]) < 0:
            i += 1
            continue
        # grow greedily
        k = 1
        while i + k < n and hay.find(needle[i * 4:(i + k + 1) * 4]) >= 0:
            k += 1
        best = max(best, k)
        i += k
    return best


def main():
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--image", required=True, help="boot image holding the reference SPL")
    ap.add_argument("--spl", required=True, help="the build's spl/u-boot-spl-nodtb.bin")
    ap.add_argument("--sym", required=True, help="the build's spl/u-boot-spl.sym")
    ap.add_argument("--dtb", help="the build's spl/u-boot-spl.dtb")
    ap.add_argument("--base", type=lambda s: int(s, 0), default=0x920000)
    a = ap.parse_args()

    img = open(a.image, "rb").read()
    if struct.unpack_from("<I", img, 0)[0] != IVT_TAG:
        sys.exit("splcmp: no IVT at offset 0 of %s" % a.image)
    ours = open(a.spl, "rb").read()
    # The reference SPL without its devicetree: start.S stores _end - _start
    # at offset 0x10 (_end_ofs), which is where the devicetree is appended.
    ref_len = struct.unpack_from("<Q", img, HDR + 0x10)[0]
    ref = img[HDR:HDR + ref_len]
    print("code and data: image %d bytes, build %d bytes (%+d)" % (len(ref), len(ours), len(ours) - len(ref)))
    if a.dtb:
        dtb = open(a.dtb, "rb").read()
        ref_dtb = img[HDR + ref_len:HDR + ref_len + len(dtb)]
        total = struct.unpack_from(">I", img, HDR + ref_len + 4)[0]
        print("devicetree: image %d bytes, build %d bytes, %s" % (
            total, len(dtb), "identical" if ref_dtb == dtb and total == len(dtb) else "DIFFERENT"))

    mref, mours = mask_words(ref), mask_words(ours)
    funcs = functions(a.sym, a.base, len(ours))
    found = missing_bytes = found_bytes = 0
    missing = []
    for name, off, length in funcs:
        body = mours[off:off + length]
        pos = mref.find(body)
        while pos >= 0 and pos % 4:
            pos = mref.find(body, pos + 1)
        if pos >= 0:
            found += 1
            found_bytes += length
        else:
            missing.append((name, off, length))
            missing_bytes += length
    # The whole .text, named or not (link-time optimisation leaves many
    # functions without a symbol): the longest common subsequence of the
    # masked instruction words.
    text_end = section_start(a.sym, ".rodata", a.base)
    if text_end:
        ref_text_end = text_end + (len(ref) - len(ours)) + 256
        wr = [mref[i:i + 4] for i in range(0, min(len(mref), ref_text_end), 4)]
        wo = [mours[i:i + 4] for i in range(0, text_end, 4)]
        sm = difflib.SequenceMatcher(None, wo, wr, autojunk=False)
        same = sum(b.size for b in sm.get_matching_blocks())
        print(".text: %d of the build's %d instruction words are in the image's SPL in the same order "
              "(%.1f %%)" % (same, len(wo), 100.0 * same / len(wo)))
    print("functions: %d of %d found instruction for instruction in the image's SPL (%d of %d bytes of code)" % (
        found, len(funcs), found_bytes, found_bytes + missing_bytes))
    for name, off, length in missing:
        run = longest_run(mours[off:off + length], mref)
        print("  not found: %-40s %5d bytes at 0x%x; longest run found %d of %d instructions" % (
                name, length, a.base + off, run, length // 4))
    # Data: every object of the build, its pointers into the SPL zeroed
    # (they move with the code), searched in the image's SPL treated alike.
    pref = mask_pointers(ref, a.base)
    objs = objects(a.sym, a.base, len(ours))
    ofound = obytes = oall = 0
    omissing = []
    ddr = [0, 0, 0]
    for name, off, length in objs:
        body = mask_pointers(ours[off:off + length], a.base, off)
        pos = pref.find(body)
        while pos >= 0 and (pos - off) % 8:
            pos = pref.find(body, pos + 1)
        oall += length
        is_ddr = name.startswith("ddr_") or name.startswith("dram_")
        if is_ddr:
            ddr[0] += 1
        if pos >= 0:
            ofound += 1
            obytes += length
            if is_ddr:
                ddr[1] += 1
                ddr[2] += length
        else:
            omissing.append((name, off, length))
    print("data objects: %d of %d found byte for byte in the image's SPL (%d of %d bytes; addresses inside "
          "the SPL are not compared)" % (ofound, len(objs), obytes, oall))
    print("  of them the LPDDR4 tables (ddr_*, dram_*): %d of %d found, %d bytes" % (ddr[1], ddr[0], ddr[2]))
    for name, off, length in omissing:
        print("  not found: %-40s %5d bytes at 0x%x" % (name, length, a.base + off))
    so, sr = strings(ours), strings(ref)
    print("strings (6 printable bytes or more): %d in the image, %d in the build, %d only in the image, %d only in the build" % (
        len(sr), len(so), len(sr - so), len(so - sr)))
    for s in sorted(sr - so):
        print("  only in the image: %r" % s.decode())
    for s in sorted(so - sr):
        print("  only in the build: %r" % s.decode())
    return 0


if __name__ == "__main__":
    sys.exit(main())

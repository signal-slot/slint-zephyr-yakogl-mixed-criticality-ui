#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Split the R5F Zephyr ELF into raw blobs that U-Boot can load with ext4load:
   <out>/r5_tcm.bin   PT_LOAD segment(s) at R5F-local address 0 (BTCM when loczrama=0)
   <out>/r5_ddr.bin   all other segments, one image starting at the lowest DDR address
   <out>/r5_layout.txt  addresses/sizes for the loader
"""
import struct, sys, os

def segments(data):
    assert data[:4] == b"\x7fELF" and data[4] == 1, "32-bit ELF expected"
    e_phoff, = struct.unpack_from("<I", data, 0x1c)
    e_phentsize, e_phnum = struct.unpack_from("<HH", data, 0x2a)
    e_entry, = struct.unpack_from("<I", data, 0x18)
    segs = []
    for i in range(e_phnum):
        p_type, p_offset, p_vaddr, p_paddr, p_filesz, p_memsz = struct.unpack_from("<IIIIII", data, e_phoff + i * e_phentsize)
        if p_type == 1 and p_memsz:
            segs.append((p_paddr, data[p_offset:p_offset + p_filesz] + b"\0" * (p_memsz - p_filesz)))
    return e_entry, segs

def main(elf, out):
    data = open(elf, "rb").read()
    entry, segs = segments(data)
    tcm = [s for s in segs if s[0] < 0x10000000]
    ddr = sorted([s for s in segs if s[0] >= 0x80000000])
    os.makedirs(out, exist_ok=True)
    with open(os.path.join(out, "r5_tcm.bin"), "wb") as f:
        for a, b in tcm:
            f.write(b)
    lo = ddr[0][0]; hi = max(a + len(b) for a, b in ddr)
    img = bytearray(hi - lo)
    for a, b in ddr:
        img[a - lo:a - lo + len(b)] = b
    with open(os.path.join(out, "r5_ddr.bin"), "wb") as f:
        f.write(img)
    with open(os.path.join(out, "r5_layout.txt"), "w") as f:
        f.write("entry=0x%08x\ntcm_da=0x%08x tcm_size=0x%x\nddr_pa=0x%08x ddr_size=0x%x\n" % (entry, tcm[0][0], sum(len(b) for _, b in tcm), lo, len(img)))
    print(open(os.path.join(out, "r5_layout.txt")).read())

if __name__ == "__main__":
    main(sys.argv[1], sys.argv[2])

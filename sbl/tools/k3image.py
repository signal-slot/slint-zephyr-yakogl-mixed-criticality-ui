#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""K3 (AM62Px) boot images for the Verdin AM62P SBL route: build the small
pieces TI's tools do not, assemble the 4 MiB eMMC boot partition, and read
every image back.

  k3image.py bin2elf  --load A [--entry A] <in.bin> <out.elf>
  k3image.py bl33stub --target A <out.bin>
  k3image.py bl32none <out.bin>
  k3image.py fitextract <fit> <image name> <out.bin> [--offset N] [--strip-ti-cert] [--sha256 H]
  k3image.py fitlist <fit> [--offset N]
  k3image.py elfcheck <elf> --base A    (an A53 image entered at A: its lowest
                                         segment starts at A with a branch)
  k3image.py info <file> [--elf CORE=ELF ...]
  k3image.py checkrom <tiboot3> [--sbl-bin B] [--component-sha256 TYPE=H ...]
  k3image.py checkapp <appimage> [--expect-cores 5] [--elf CORE=ELF ...]
  k3image.py bootpart -o <out> --piece NAME=FILE ... [--manifest M]
                      [--stage1-config ti_drivers_config.c] [--stage2-config ...]
  k3image.py checkpart <bootpart> --manifest M

Formats, as TI's MCU+ SDK 12.01.00.28 writes and reads them:
  ROM image (tiboot3): an x509 certificate (DER, tools/boot/signing/
    rom_image_gen.py) whose extension 1.3.6.1.4.1.294.1.9 (ext_boot_info)
    lists the components that follow it in order (SBL, TIFS, TIFS inner
    certificate, board configuration, SBL data), each with type, boot core,
    load address, size and SHA-512.
  Signed appimage: an x509 certificate (appimage_x509_cert_gen.py) whose
    extension 1.3.6.1.4.1.294.1.34 holds the SHA-512 and size of the
    multicore image that follows; that image (MulticoreImageGen.c): "MSTR",
    file count, device id 55, then (core id, offset) per file, then "MEND";
    each file is an RPRC (elf2rprc.js): "RPRC", entry, -, section count,
    version, then per section (address, -, size, -, -) and the data.
    The SBL parses them in drivers/bootloader/bootloader_rprc.c.
Only the standard library and the openssl command (signature check) are used.
"""
import argparse
import hashlib
import json
import os
import re
import struct
import subprocess
import sys
import tempfile

# --- the 4 MiB boot partition (eMMC boot1), and what reads each slot ---------
PART_SIZE = 0x400000
LAYOUT = [
    # name     offset    slot size  read by
    ('tiboot3', 0x000000, 0x080000, 'ROM (boot operation from the partition start)'),
    ('stage2',  0x080000, 0x080000, 'stage1 bootloader1.EMMCAppImageOffset'),
    ('mcu',     0x100000, 0x1C0000, 'stage2 bootloader2.EMMCAppImageOffset (MCU R5F)'),
    ('linux',   0x2C0000, 0x130000, 'stage2 bootloader3.EMMCAppImageOffset (A53)'),
]
STAGE1_OFFSETS = {'CONFIG_BOOTLOADER_EMMC_SBL': 0x080000}
STAGE2_OFFSETS = {'CONFIG_BOOTLOADER_EMMC_MCU': 0x100000, 'CONFIG_BOOTLOADER_EMMC_LINUX': 0x2C0000}

# memory the loading SBL itself occupies while it loads, per loader (an image
# section there would overwrite the loader, its scratch copy of the image
# being parsed, or the magic word and boot timeline stage2 reads)
SBL_RESERVED = {
    'stage1': [  # loads stage2 (stage1 linker.cmd)
        (0x43C00000, 0x43C3C800, 'stage1 vectors, magic word, timeline, code and data (HSM RAM)'),
        (0x84000000, 0x84000000 + 0x800000, 'stage1 appimage scratch (APPIMAGE)'),
    ],
    'stage2': [  # loads the MCU R5F and Linux images (stage2 linker.cmd)
        (0x9CA00000, 0x9CA00000 + 0x1D00000, 'stage2 + DM resident (sbl_emmc_linux_stage2.c:50-51)'),
        (0x84000000, 0x84000000 + 0x1900000, 'stage2 appimage scratch (APPIMAGE)'),
        (0x43C00100, 0x43C00200, 'magic word and boot timeline (HSM RAM)'),
    ],
    'uart': [  # sbl_uart_linux linker.cmd
        (0x43C00000, 0x43C40000, 'UART SBL code and data (HSM RAM)'),
        (0x84000000, 0x84000000 + 0x2000000, 'UART SBL file buffer (APPIMAGE)'),
    ],
}
PIECE_LOADER = {'stage2': 'stage1', 'mcu': 'stage2', 'linux': 'stage2'}
SCRATCH_MAX = {'stage2': 0x800000, 'mcu': 0x1900000, 'linux': 0x1900000}  # stage1 gAppimage, stage2 gAppimage
CORE_NAMES = {0: 'a53ss0-0', 1: 'a53ss0-1', 2: 'a53ss1-0', 3: 'a53ss1-1', 4: 'wkup-r5fss0-0',
              5: 'mcu-r5fss0-0', 6: 'hsm-m4fss0-0', 21: 'load-only'}
OID_EXT_BOOT_INFO = '1.3.6.1.4.1.294.1.9'
OID_IMAGE_INTEGRITY = '1.3.6.1.4.1.294.1.34'
OID_IMAGE_LOAD = '1.3.6.1.4.1.294.1.35'
OID_SWRV = '1.3.6.1.4.1.294.1.3'
SHA_OIDS = {'2.16.840.1.101.3.4.2.1': 'sha256', '2.16.840.1.101.3.4.2.2': 'sha384',
            '2.16.840.1.101.3.4.2.3': 'sha512', '2.16.840.1.101.3.4.2.4': 'sha224'}
ROM_COMP_TYPES = {1: 'SBL', 2: 'TIFS', 3: 'TIFS inner cert', 17: 'SBL data', 18: 'board config'}
SBL_MAGIC = 0x4C425342  # "BSBL", bootloader_soc.h BOOTLOADER_SBL_BOOT_MAGIC_NUM


class Fail(Exception):
    pass


def die(msg):
    raise Fail(msg)


def h(n):
    return f'0x{n:08x}'


# --- DER ---------------------------------------------------------------------
def der_tlv(b, i):
    tag = b[i]
    i += 1
    ln = b[i]
    i += 1
    if ln & 0x80:
        k = ln & 0x7F
        ln = int.from_bytes(b[i:i + k], 'big')
        i += k
    return tag, i, i + ln  # tag, value start, value end


def der_children(b, start, end):
    out = []
    i = start
    while i < end:
        tag, vs, ve = der_tlv(b, i)
        out.append((tag, vs, ve))
        i = ve
    return out


def der_oid(v):
    first = v[0]
    parts = [first // 40, first % 40]
    n = 0
    for c in v[1:]:
        n = (n << 7) | (c & 0x7F)
        if not c & 0x80:
            parts.append(n)
            n = 0
    return '.'.join(map(str, parts))


def der_int(v):
    return int.from_bytes(v, 'big', signed=False)


def x509_length(b, off=0):
    tag, vs, ve = der_tlv(b, off)
    if tag != 0x30:
        die(f'no x509 certificate at {h(off)} (tag 0x{tag:02x})')
    return ve - off


def x509_extensions(b, off=0):
    """{oid: DER value bytes} of the certificate at b[off:]."""
    _, cs, ce = der_tlv(b, off)
    tbs = der_children(b, cs, ce)[0]
    exts = {}
    for tag, vs, ve in der_children(b, tbs[1], tbs[2]):
        if tag != 0xA3:
            continue
        _, ss, se = der_tlv(b, vs)  # SEQUENCE of Extension
        for _, es, ee in der_children(b, ss, se):
            parts = der_children(b, es, ee)
            oid = der_oid(b[parts[0][1]:parts[0][2]])
            val = parts[-1]  # OCTET STRING
            exts[oid] = b[val[1]:val[2]]
    return exts


def x509_sig_ok(cert_der):
    """The certificate's self-signature, checked by openssl (time ignored:
    the ROM and TIFS do not check validity dates)."""
    with tempfile.TemporaryDirectory() as d:
        der = os.path.join(d, 'c.der')
        pem = os.path.join(d, 'c.pem')
        with open(der, 'wb') as f:
            f.write(cert_der)
        subprocess.run(['openssl', 'x509', '-inform', 'DER', '-in', der, '-out', pem], check=True,
                       capture_output=True)
        r = subprocess.run(['openssl', 'verify', '-no_check_time', '-check_ss_sig', '-CAfile', pem, pem],
                           capture_output=True, text=True)
        return r.returncode == 0, (r.stdout + r.stderr).strip()


# --- ROM image ---------------------------------------------------------------
def parse_rom(b):
    clen = x509_length(b)
    exts = x509_extensions(b)
    if OID_EXT_BOOT_INFO not in exts:
        die('not a ROM image: no ext_boot_info (1.3.6.1.4.1.294.1.9) extension')
    v = exts[OID_EXT_BOOT_INFO]
    _, s, e = der_tlv(v, 0)
    items = der_children(v, s, e)
    ext_size = der_int(v[items[0][1]:items[0][2]])
    ncomp = der_int(v[items[1][1]:items[1][2]])
    comps = []
    for tag, cs, ce in items[2:]:
        f = der_children(v, cs, ce)
        comps.append({
            'type': der_int(v[f[0][1]:f[0][2]]),
            'core': der_int(v[f[1][1]:f[1][2]]),
            'opts': der_int(v[f[2][1]:f[2][2]]),
            'load': int.from_bytes(v[f[3][1]:f[3][2]], 'big'),
            'size': der_int(v[f[4][1]:f[4][2]]),
            'sha': SHA_OIDS.get(der_oid(v[f[5][1]:f[5][2]]), '?'),
            'digest': v[f[6][1]:f[6][2]],
        })
    return clen, ext_size, ncomp, comps


def check_rom(path, sbl_bin=None, comp_sha256=None, quiet=False):
    b = open(path, 'rb').read()
    clen, ext_size, ncomp, comps = parse_rom(b)
    out = [f'{path}: ROM image, {len(b)} bytes; x509 certificate {clen} bytes, '
           f'{ncomp} components, extImgSize {ext_size}']
    if ncomp != len(comps):
        die(f'numComp {ncomp} but {len(comps)} components listed')
    off = clen
    sha_of = {}
    for c in comps:
        data = b[off:off + c['size']]
        if len(data) != c['size']:
            die(f'component type {c["type"]} runs past the end of the file')
        dig = hashlib.new(c['sha'], data).digest()
        ok = dig == c['digest']
        sha_of[c['type']] = hashlib.sha256(data).hexdigest()
        out.append(f'  {ROM_COMP_TYPES.get(c["type"], c["type"]):<16} at {h(off)} size {c["size"]:>7} '
                   f'load {h(c["load"])} core {c["core"]:>2} opts {c["opts"]} {c["sha"]} '
                   f'{"ok" if ok else "MISMATCH"}  sha256 {sha_of[c["type"]][:16]}')
        if not ok:
            die(f'{path}: component type {c["type"]}: {c["sha"]} does not match the certificate')
        off += c['size']
    if off != len(b):
        die(f'{path}: {len(b) - off} bytes after the last component')
    if off - clen != ext_size:
        die(f'{path}: components total {off - clen}, certificate says {ext_size}')
    good, msg = x509_sig_ok(b[:clen])
    out.append(f'  certificate self-signature: {"ok" if good else "FAILED: " + msg}')
    if not good:
        die(f'{path}: certificate signature: {msg}')
    if sbl_bin is not None:
        sbl = open(sbl_bin, 'rb').read()
        c = comps[0]
        if c['type'] != 1 or b[clen:clen + c['size']] != sbl:
            die(f'{path}: the SBL component is not {sbl_bin}')
        out.append(f'  SBL component == {sbl_bin}')
    for t, want in (comp_sha256 or {}).items():
        if sha_of.get(t) != want:
            die(f'{path}: component type {t} sha256 {sha_of.get(t)} != pinned {want}')
        out.append(f'  {ROM_COMP_TYPES.get(t, t)} == pinned sha256 {want[:16]}')
    if not quiet:
        print('\n'.join(out))
    return comps


# --- appimage / RPRC -----------------------------------------------------------
def parse_rprc(b, off, end):
    magic, entry, _, nsec, ver = struct.unpack_from('<4sIIII', b, off)
    if magic != b'RPRC':
        die(f'no RPRC at {h(off)}')
    secs = []
    p = off + 20
    for _ in range(nsec):
        addr, _, size, _, _ = struct.unpack_from('<IIIII', b, p)
        p += 20
        secs.append((addr, size, b[p:p + size]))
        if p + size > end:
            die(f'RPRC at {h(off)}: section {h(addr)} runs past its file')
        p += size
    if p != end:
        die(f'RPRC at {h(off)}: {end - p} bytes after the last section')
    return entry, ver, secs


def parse_multicore(b, base=0):
    magic, nfiles, devid, _ = struct.unpack_from('<IIII', b, base)
    if magic != 0x5254534D:
        die(f'no MSTR multicore header at {h(base)}')
    files = []
    for i in range(nfiles):
        core, off = struct.unpack_from('<II', b, base + 16 + 8 * i)
        files.append([core, off])
    _, mend = struct.unpack_from('<II', b, base + 16 + 8 * nfiles)
    if mend != 0x444E454D:
        die('no MEND after the multicore header')
    hdr_end = 16 + 8 * nfiles + 8
    if nfiles and files[0][1] != hdr_end:
        die(f'first file at {files[0][1]}, header ends at {hdr_end}')
    return devid, files


def elf_loads(path):
    e = open(path, 'rb').read()
    if e[:4] != b'\x7fELF':
        die(f'{path}: not an ELF file')
    is64 = e[4] == 2
    if is64:
        phoff, = struct.unpack_from('<Q', e, 0x20)
        phentsize, phnum = struct.unpack_from('<HH', e, 0x36)
    else:
        phoff, = struct.unpack_from('<I', e, 0x1C)
        phentsize, phnum = struct.unpack_from('<HH', e, 0x2A)
    loads = []
    for i in range(phnum):
        p = phoff + i * phentsize
        if is64:
            ptype, _, off, vaddr, paddr, filesz, memsz, _ = struct.unpack_from('<IIQQQQQQ', e, p)
        else:
            ptype, off, vaddr, paddr, filesz, memsz, _, _ = struct.unpack_from('<IIIIIIII', e, p)
        if filesz:  # as elf2rprc.js: every program header with file data
            loads.append((paddr, e[off:off + filesz], vaddr, memsz))
    return loads


def check_app(path, expect_cores=None, elfs=None, quiet=False, scratch_max=None, loader=None):
    b = open(path, 'rb').read()
    out = []
    base = 0
    signed = b[:2] == b'\x30\x82'
    if signed:
        clen = x509_length(b)
        exts = x509_extensions(b)
        if OID_IMAGE_INTEGRITY not in exts:
            die(f'{path}: certificate without the image integrity extension')
        v = exts[OID_IMAGE_INTEGRITY]
        _, s, e = der_tlv(v, 0)
        f = der_children(v, s, e)
        sha = SHA_OIDS.get(der_oid(v[f[0][1]:f[0][2]]), '?')
        digest = v[f[1][1]:f[1][2]]
        size = der_int(v[f[2][1]:f[2][2]])
        body = b[clen:]
        if len(body) != size:
            die(f'{path}: certificate says {size} bytes, {len(body)} follow')
        if hashlib.new(sha, body).digest() != digest:
            die(f'{path}: {sha} of the image does not match the certificate')
        load = ''
        if OID_IMAGE_LOAD in exts:
            lv = exts[OID_IMAGE_LOAD]
            _, s2, e2 = der_tlv(lv, 0)
            g = der_children(lv, s2, e2)
            load = (f', load {h(int.from_bytes(lv[g[0][1]:g[0][2]], "big"))} '
                    f'authtype {der_int(lv[g[1][1]:g[1][2]])}')
        good, msg = x509_sig_ok(b[:clen])
        if not good:
            die(f'{path}: certificate signature: {msg}')
        out.append(f'{path}: signed appimage, {len(b)} bytes; certificate {clen} bytes, {sha} of '
                   f'{size} bytes ok, self-signature ok{load}')
        base = clen
    else:
        out.append(f'{path}: appimage (unsigned), {len(b)} bytes')
    img = b[base:]
    if scratch_max is not None and len(b) > scratch_max:
        die(f'{path}: {len(b)} bytes, the SBL scratch buffer holds {scratch_max}')
    devid, files = parse_multicore(img)
    out.append(f'  multicore header: device id {devid}, {len(files)} file(s)')
    if devid != 55:
        die(f'{path}: device id {devid}, the SBL wants 55 (BOOTLOADER_DEVICE_ID)')
    cores = []
    all_secs = []
    for i, (core, off) in enumerate(files):
        end = files[i + 1][1] if i + 1 < len(files) else len(img)
        entry, ver, secs = parse_rprc(img, off, end)
        cores.append(core)
        out.append(f'  [{i}] core {core} ({CORE_NAMES.get(core, "?")}) RPRC at +{h(off)}, {end - off} bytes, '
                   f'entry {h(entry)}, version {h(ver)}, {len(secs)} section(s)')
        for addr, size, data in secs:
            bad = [why for lo, hi, why in SBL_RESERVED.get(loader, []) if addr < hi and addr + size > lo]
            out.append(f'        {h(addr)}..{h(addr + size)} {size:>8} bytes  sha256 '
                       f'{hashlib.sha256(data).hexdigest()[:16]}{"  OVERLAPS " + "; ".join(bad) if bad else ""}')
            if bad:
                die(f'{path}: section {h(addr)}+{size} overlaps {bad[0]}')
            all_secs.append((core, addr, size, data))
    # two sections of one core on the same bytes must carry the same bytes
    # there (elf2rprc.js keeps every program header with file data, so
    # PT_ARM_EXIDX repeats a slice of the PT_LOAD that holds .ARM.exidx)
    spans = sorted((a, a + s, c, d) for c, a, s, d in all_secs)
    for i, (a0, e0, c0, d0) in enumerate(spans):
        for a1, e1, c1, d1 in spans[i + 1:]:
            if a1 >= e0:
                break
            if c0 != c1 and c0 in (4, 5) and c1 in (4, 5):
                continue  # core-local TCM addresses of different cores
            lo, hi = a1, min(e0, e1)
            if d0[lo - a0:hi - a0] != d1[lo - a1:hi - a1]:
                die(f'{path}: sections {h(a0)}..{h(e0)} and {h(a1)}..{h(e1)} overlap with different bytes')
            out.append(f'  note: {h(a1)}..{h(e1)} repeats bytes of {h(a0)}..{h(e0)} (identical)')
    if expect_cores is not None and cores != expect_cores:
        die(f'{path}: cores {cores}, expected {expect_cores}')
    for core, elf in (elfs or {}).items():
        mine = {a: d for c, a, s, d in all_secs if c == core}
        for paddr, data, vaddr, memsz in elf_loads(elf):
            got = mine.get(paddr)
            pad = data + b'\0' * ((-len(data)) % 4)
            if got != pad:
                die(f'{path}: core {core}: ELF segment {h(paddr)} ({len(data)} bytes) of {elf} '
                    f'{"missing" if got is None else "differs"} in the RPRC')
            out.append(f'  core {core}: ELF {os.path.basename(elf)} segment {h(paddr)} {len(data)} bytes == RPRC')
        if len(mine) != len(elf_loads(elf)):
            die(f'{path}: core {core}: {len(mine)} sections, the ELF has {len(elf_loads(elf))} loadable segments')
    if not quiet:
        print('\n'.join(out))
    return files, all_secs


# --- small builders ------------------------------------------------------------
def bin2elf(data, load, entry):
    """A minimal ELF64 AArch64 executable: one PT_LOAD (p_paddr = p_vaddr =
    load) and its .data section, what `ld -b binary --section-start=.data=<load>`
    gives elf2rprc.js in TI's flow (tools/boot/linuxAppimageGen/makefile).
    elf2rprc.js's parser (elf-tools) needs the section headers too."""
    ehsize, phsize, shsize = 64, 56, 64
    off = 0x1000
    shstr = b'\0.data\0.shstrtab\0'
    stroff = off + len(data)
    shoff = (stroff + len(shstr) + 7) & ~7
    eh = struct.pack('<4sBBBBB7sHHIQQQIHHHHHH', b'\x7fELF', 2, 1, 1, 0, 0, b'\0' * 7,
                     2, 183, 1, entry, ehsize, shoff, 0, ehsize, phsize, 1, shsize, 3, 2)
    ph = struct.pack('<IIQQQQQQ', 1, 7, off, load, load, len(data), len(data), 0x1000)
    sh = (b'\0' * shsize +
          struct.pack('<IIQQQQIIQQ', 1, 1, 3, load, off, len(data), 0, 0, 16, 0) +    # .data: PROGBITS, WA
          struct.pack('<IIQQQQIIQQ', 7, 3, 0, 0, stroff, len(shstr), 0, 0, 1, 0))      # .shstrtab
    body = eh + ph + b'\0' * (off - ehsize - phsize) + data + shstr
    return body + b'\0' * (shoff - len(body)) + sh


A53_PARK = struct.pack('<II', 0xD503207F, 0x17FFFFFF)  # wfi; b .-4 (bootloader_soc.c gSOC_a53WhileLoop)


def bl33stub(target):
    """ldr x16, 1f; br x16; 1: .quad target (16 bytes)."""
    ldr_x16_pc8 = 0x58000000 | (2 << 5) | 16  # LDR (literal), imm19 = 8 / 4
    br_x16 = 0xD61F0000 | (16 << 5)
    return struct.pack('<IIQ', ldr_x16_pc8, br_x16, target)


# The secure payload (BL32) of a chain that has no use for a trusted OS. TF-A's
# OP-TEE dispatcher (services/spd/opteed) enters BL32 once at boot and waits
# for its SMC TEESMC_OPTEED_RETURN_ENTRY_DONE (0xbe000000) with the address of
# OP-TEE's entry vectors in x1. With x1 = 0 it registers no power-management
# hook and no interrupt handler ("if (optee_vector_table) {...}",
# opteed_main.c; the same branch in Toradex's bl31.bin, cbz x21 after the
# store) and goes on to BL33: TF-A then runs as it does without a trusted OS.
# An SMC of the trusted-OS range from the normal world must not be made.
BL32_NONE = struct.pack('<IIII',
                        0x52B7C000,   # mov  w0, #0xbe000000
                        0xD2800001,   # mov  x1, #0
                        0xD4000003,   # smc  #0
                        0x14000000)   # b    .


# --- FIT (U-Boot) --------------------------------------------------------------
def fdt_nodes(b):
    """{path: {prop: bytes}} of a flattened device tree."""
    magic, total, off_struct, off_strings = struct.unpack_from('>IIII', b, 0)
    if magic != 0xD00DFEED:
        die('not a flattened device tree (FIT)')
    p = off_struct
    stack, nodes = [], {}
    while True:
        tok, = struct.unpack_from('>I', b, p)
        p += 4
        if tok == 1:
            e = b.index(b'\0', p)
            stack.append(b[p:e].decode())
            nodes['/'.join(stack)] = {}
            p = (e + 4) & ~3
        elif tok == 2:
            stack.pop()
        elif tok == 3:
            ln, nameoff = struct.unpack_from('>II', b, p)
            p += 8
            e = b.index(b'\0', off_strings + nameoff)
            nodes['/'.join(stack)][b[off_strings + nameoff:e].decode()] = b[p:p + ln]
            p = (p + ln + 3) & ~3
        elif tok == 4:
            continue
        elif tok == 9:
            break
        else:
            die(f'FDT: token {tok}')
    return nodes, total


def fit_images(b):
    nodes, total = fdt_nodes(b)
    imgs = {}
    for path, props in nodes.items():
        parts = path.split('/')
        if len(parts) == 3 and parts[1] == 'images':
            if 'data' in props:
                data = props['data']
            elif 'data-position' in props or 'data-offset' in props:
                if 'data-position' in props:
                    pos = struct.unpack('>I', props['data-position'])[0]
                else:
                    pos = ((total + 3) & ~3) + struct.unpack('>I', props['data-offset'])[0]
                data = b[pos:pos + struct.unpack('>I', props['data-size'])[0]]
            else:
                continue
            load = struct.unpack('>I', props['load'][-4:])[0] if 'load' in props else None
            imgs[parts[2]] = (data, load, props.get('description', b'').rstrip(b'\0').decode())
    return imgs


def strip_ti_cert(data):
    if data[:2] != b'\x30\x82':
        return data
    return data[x509_length(data):]


# --- boot partition ------------------------------------------------------------
def generated_offsets(path):
    """{CONFIG_NAME: appImageOffset} from a SysConfig ti_drivers_config.c."""
    txt = open(path).read()
    names = re.findall(r'#define\s+(CONFIG_BOOTLOADER_\w+)\s+\((\d+)U?\)', open(
        os.path.join(os.path.dirname(path), 'ti_drivers_config.h')).read())
    args = re.findall(r'\.appImageOffset\s*=\s*(0x[0-9A-Fa-f]+|\d+)', txt)
    idx = {int(i): n for n, i in names if not n.endswith('NUM_INSTANCES')}
    return {idx[i]: int(v, 0) for i, v in enumerate(args) if i in idx}


def cmd_bootpart(a):
    pieces = dict(p.split('=', 1) for p in a.piece)
    names = [n for n, *_ in LAYOUT]
    for n in pieces:
        if n not in names:
            die(f'unknown piece {n}; the layout has {names}')
    for n in names:
        if n not in pieces:
            die(f'piece {n} missing')
    for cfg, want in ((a.stage1_config, STAGE1_OFFSETS), (a.stage2_config, STAGE2_OFFSETS)):
        if cfg:
            got = generated_offsets(cfg)
            for k, v in want.items():
                if got.get(k) != v:
                    die(f'{cfg}: {k} offset {got.get(k)} != layout {h(v)}')
            print(f'{cfg}: offsets {", ".join(f"{k} {h(v)}" for k, v in sorted(got.items()))} == layout')
    img = bytearray(PART_SIZE)
    manifest = {'size': PART_SIZE, 'pieces': []}
    for name, off, slot, reader in LAYOUT:
        data = open(pieces[name], 'rb').read()
        if len(data) > slot:
            die(f'{name}: {len(data)} bytes, its slot at {h(off)} has {slot}')
        if name in SCRATCH_MAX and len(data) > SCRATCH_MAX[name]:
            die(f'{name}: {len(data)} bytes, the SBL scratch buffer holds {SCRATCH_MAX[name]}')
        img[off:off + len(data)] = data
        sha = hashlib.sha256(data).hexdigest()
        manifest['pieces'].append({'name': name, 'file': os.path.basename(pieces[name]), 'offset': off,
                                   'slot': slot, 'size': len(data), 'sha256': sha, 'read_by': reader})
        print(f'{name:<8} {h(off)} slot {slot:>8} size {len(data):>8} free {slot - len(data):>8}  '
              f'sha256 {sha[:16]}  {reader}')
    manifest['sha256'] = hashlib.sha256(img).hexdigest()
    with open(a.o, 'wb') as f:
        f.write(img)
    if a.manifest:
        with open(a.manifest, 'w') as f:
            json.dump(manifest, f, indent=1)
            f.write('\n')
    print(f'{a.o}: {PART_SIZE} bytes, sha256 {manifest["sha256"]}')
    check_part(a.o, manifest)


def check_part(path, manifest):
    b = open(path, 'rb').read()
    if len(b) != manifest['size']:
        die(f'{path}: {len(b)} bytes, manifest says {manifest["size"]}')
    if hashlib.sha256(b).hexdigest() != manifest['sha256']:
        die(f'{path}: sha256 differs from the manifest')
    used = []
    for p in manifest['pieces']:
        lay = [x for x in LAYOUT if x[0] == p['name']]
        if not lay or lay[0][1] != p['offset'] or lay[0][2] != p['slot']:
            die(f'{p["name"]}: manifest offset/slot is not the layout')
        piece = b[p['offset']:p['offset'] + p['size']]
        if hashlib.sha256(piece).hexdigest() != p['sha256']:
            die(f'{path}: {p["name"]} at {h(p["offset"])}: sha256 differs')
        if any(b[p['offset'] + p['size']:p['offset'] + p['slot']]):
            die(f'{path}: {p["name"]}: non-zero bytes after the piece in its slot')
        used.append((p['offset'], p['offset'] + p['slot']))
    used.sort()
    for (a0, e0), (a1, e1) in zip(used, used[1:]):
        if a1 < e0:
            die('slots overlap')
    if any(b[used[-1][1]:]):
        die(f'{path}: non-zero bytes after the last slot')
    # read every piece back from the partition image itself
    with tempfile.TemporaryDirectory() as d:
        for p in manifest['pieces']:
            f = os.path.join(d, p['name'])
            with open(f, 'wb') as o:
                o.write(b[p['offset']:p['offset'] + p['size']])
            if p['name'] == 'tiboot3':
                check_rom(f, quiet=True)
            else:
                check_app(f, quiet=True, scratch_max=SCRATCH_MAX.get(p['name']), loader=PIECE_LOADER[p['name']])
    print(f'{path}: every piece at its offset, hash ok, slot padding zero, every image parses and verifies')


def main():
    ap = argparse.ArgumentParser(description=__doc__.split('\n\n')[0])
    sp = ap.add_subparsers(dest='cmd', required=True)
    p = sp.add_parser('bin2elf')
    p.add_argument('--load', type=lambda x: int(x, 0), required=True)
    p.add_argument('--entry', type=lambda x: int(x, 0))
    p.add_argument('inp')
    p.add_argument('out')
    p = sp.add_parser('bl33stub')
    p.add_argument('--target', type=lambda x: int(x, 0))
    p.add_argument('--park', action='store_true', help='wfi; b .-4 in place of the jump (the A53 parks)')
    p.add_argument('out')
    p = sp.add_parser('bl32none', help='a BL32 that hands straight back to TF-A (no trusted OS)')
    p.add_argument('out')
    p = sp.add_parser('fitlist')
    p.add_argument('fit')
    p.add_argument('--offset', type=lambda x: int(x, 0), default=0)
    p = sp.add_parser('fitextract')
    p.add_argument('fit')
    p.add_argument('--offset', type=lambda x: int(x, 0), default=0)
    p.add_argument('name')
    p.add_argument('out')
    p.add_argument('--strip-ti-cert', action='store_true')
    p.add_argument('--sha256')
    p = sp.add_parser('elfcheck')
    p.add_argument('elf')
    p.add_argument('--base', type=lambda x: int(x, 0), required=True)
    p = sp.add_parser('info')
    p.add_argument('file')
    p.add_argument('--elf', action='append', default=[])
    p = sp.add_parser('checkrom')
    p.add_argument('file')
    p.add_argument('--sbl-bin')
    p.add_argument('--component-sha256', action='append', default=[])
    p = sp.add_parser('checkapp')
    p.add_argument('file')
    p.add_argument('--expect-cores')
    p.add_argument('--elf', action='append', default=[])
    p.add_argument('--scratch', choices=sorted(SCRATCH_MAX))
    p.add_argument('--loader', choices=sorted(SBL_RESERVED), help='who loads it: its memory must stay free')
    p = sp.add_parser('bootpart')
    p.add_argument('-o', required=True)
    p.add_argument('--piece', action='append', default=[])
    p.add_argument('--manifest')
    p.add_argument('--stage1-config')
    p.add_argument('--stage2-config')
    p = sp.add_parser('checkpart')
    p.add_argument('file')
    p.add_argument('--manifest', required=True)
    p = sp.add_parser('magicword')
    p.add_argument('bin', help='an SBL .bin linked at 0x43C00000 (objcopy -O binary)')
    p.add_argument('--base', type=lambda x: int(x, 0), default=0x43C00000)
    a = ap.parse_args()

    def elfmap(lst):
        return {int(k): v for k, v in (x.split('=', 1) for x in lst)}

    try:
        if a.cmd == 'bin2elf':
            data = open(a.inp, 'rb').read()
            with open(a.out, 'wb') as f:
                f.write(bin2elf(data, a.load, a.entry if a.entry is not None else a.load))
        elif a.cmd == 'bl33stub':
            if a.park == (a.target is not None):
                die('bl33stub: give --target or --park')
            with open(a.out, 'wb') as f:
                f.write(A53_PARK if a.park else bl33stub(a.target))
        elif a.cmd == 'bl32none':
            with open(a.out, 'wb') as f:
                f.write(BL32_NONE)
        elif a.cmd == 'fitlist':
            for n, (data, load, desc) in fit_images(open(a.fit, 'rb').read()[a.offset:]).items():
                body = strip_ti_cert(data)
                print(f'{n:<14} {len(data):>8} bytes (TI cert {len(data) - len(body)}), '
                      f'load {h(load) if load is not None else "-"}, sha256(payload) '
                      f'{hashlib.sha256(body).hexdigest()[:16]}  "{desc}"')
        elif a.cmd == 'fitextract':
            imgs = fit_images(open(a.fit, 'rb').read()[a.offset:])
            if a.name not in imgs:
                die(f'{a.fit}: no image "{a.name}" (has {sorted(imgs)})')
            data = imgs[a.name][0]
            if a.strip_ti_cert:
                data = strip_ti_cert(data)
            sha = hashlib.sha256(data).hexdigest()
            if a.sha256 and sha != a.sha256:
                die(f'{a.fit}: {a.name}: sha256 {sha} != pinned {a.sha256}')
            with open(a.out, 'wb') as f:
                f.write(data)
            print(f'{a.out}: {len(data)} bytes, sha256 {sha}{" == pinned" if a.sha256 else ""}')
        elif a.cmd == 'elfcheck':
            loads = sorted(elf_loads(a.elf))
            base, data = loads[0][0], loads[0][1]
            w, = struct.unpack_from('<I', data, 0)
            if base != a.base:
                die(f'{a.elf}: lowest segment at {h(base)}, not {h(a.base)}')
            if (w >> 26) != 0b000101:
                die(f'{a.elf}: the word at {h(base)} is {h(w)}, not a B (branch) instruction')
            tgt = base + (((w & 0x3FFFFFF) ^ 0x2000000) - 0x2000000) * 4
            print(f'{a.elf}: {len(loads)} segment(s) from {h(base)}; first word {h(w)} = b {h(tgt)}')
        elif a.cmd == 'info':
            b = open(a.file, 'rb').read(4096)
            if b[:2] == b'\x30\x82' and OID_EXT_BOOT_INFO in x509_extensions(b + open(a.file, 'rb').read()):
                check_rom(a.file)
            else:
                check_app(a.file, elfs=elfmap(a.elf))
        elif a.cmd == 'checkrom':
            check_rom(a.file, a.sbl_bin, {int(k): v for k, v in (x.split('=', 1) for x in a.component_sha256)})
        elif a.cmd == 'checkapp':
            cores = [int(x) for x in a.expect_cores.split(',')] if a.expect_cores else None
            check_app(a.file, cores, elfmap(a.elf), scratch_max=SCRATCH_MAX.get(a.scratch), loader=a.loader)
        elif a.cmd == 'bootpart':
            cmd_bootpart(a)
        elif a.cmd == 'checkpart':
            check_part(a.file, json.load(open(a.manifest)))
        elif a.cmd == 'magicword':
            b = open(a.bin, 'rb').read()
            off = 0x43C00100 - a.base
            w, = struct.unpack_from('<I', b, off) if off + 4 <= len(b) else (0,)
            print(f'{a.bin}: word at 0x43C00100 = {h(w)}{" == BSBL!" if w == SBL_MAGIC else " (not the BSBL magic)"}')
            if w == SBL_MAGIC:
                die('the image would make stage2 boot from eMMC')
    except Fail as e:
        print(f'k3image: {e}', file=sys.stderr)
        sys.exit(1)


main()

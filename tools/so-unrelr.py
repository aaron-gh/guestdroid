#!/usr/bin/env python3
"""Fold DT_ANDROID_RELR / DT_RELR relative relocations of an AArch64 ELF64 library into its
Android packed relocation table (APS2), for linkers older than Android 9 that ignore RELR.
The new table is written over the old packed table and the RELR table.
Usage: so-unrelr.py IN OUT"""
import struct, sys

DT_NULL, DT_RELA, DT_RELASZ, DT_RELR, DT_RELRSZ, DT_RELRENT = 0, 7, 8, 36, 35, 37
DT_ANDROID_RELA, DT_ANDROID_RELASZ = 0x60000011, 0x60000012
DT_ANDROID_RELR, DT_ANDROID_RELRSZ, DT_ANDROID_RELRENT = 0x6FFFE000, 0x6FFFE001, 0x6FFFE003
R_AARCH64_RELATIVE = 1027
GROUPED_BY_INFO, GROUPED_BY_OFFSET_DELTA, GROUPED_BY_ADDEND, GROUP_HAS_ADDEND = 1, 2, 4, 8

data = bytearray(open(sys.argv[1], "rb").read())
phoff, = struct.unpack_from("<Q", data, 0x20)
phentsize, phnum = struct.unpack_from("<HH", data, 0x36)
loads, dyn_off = [], None
for i in range(phnum):
    typ, flags, off, vaddr, paddr, filesz, memsz, align = struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
    if typ == 1: loads.append((vaddr, off, filesz))
    if typ == 2: dyn_off, dyn_size = off, filesz

def foff(va):
    for vaddr, off, filesz in loads:
        if vaddr <= va < vaddr + filesz: return off + va - vaddr
    raise ValueError(hex(va))

dyn = []
for i in range(dyn_size // 16):
    tag, val = struct.unpack_from("<qQ", data, dyn_off + 16 * i)
    dyn.append([tag, val])
    if tag == DT_NULL: break
d = {t: v for t, v in dyn}

def sleb_decode(buf, pos):
    result = shift = 0
    while True:
        b = buf[pos]; pos += 1
        result |= (b & 0x7F) << shift; shift += 7
        if not b & 0x80:
            if b & 0x40: result -= 1 << shift
            return result, pos

def sleb(v):
    out = bytearray()
    while True:
        b = v & 0x7F; v >>= 7
        if (v == 0 and not b & 0x40) or (v == -1 and b & 0x40):
            out.append(b); return out
        out.append(b | 0x80)

relocs = []
pk_start, pk_size = d.get(DT_ANDROID_RELA), d.get(DT_ANDROID_RELASZ)
if pk_start is not None:
    p = foff(pk_start)
    assert data[p:p + 4] == b"APS2", "packed table is not APS2"
    pos = p + 4
    n, pos = sleb_decode(data, pos)
    off, pos = sleb_decode(data, pos)
    info = addend = 0
    while len(relocs) < n:
        size, pos = sleb_decode(data, pos)
        flags, pos = sleb_decode(data, pos)
        if flags & GROUPED_BY_OFFSET_DELTA: odelta, pos = sleb_decode(data, pos)
        if flags & GROUPED_BY_INFO: info, pos = sleb_decode(data, pos)
        if flags & GROUP_HAS_ADDEND and flags & GROUPED_BY_ADDEND:
            ad, pos = sleb_decode(data, pos); addend += ad
        if not flags & GROUP_HAS_ADDEND: addend = 0
        for _ in range(size):
            if flags & GROUPED_BY_OFFSET_DELTA: off += odelta
            else:
                od, pos = sleb_decode(data, pos); off += od
            if not flags & GROUPED_BY_INFO: info, pos = sleb_decode(data, pos)
            if flags & GROUP_HAS_ADDEND and not flags & GROUPED_BY_ADDEND:
                ad, pos = sleb_decode(data, pos); addend += ad
            relocs.append((off & (2**64 - 1), info, addend))

rr_start = d.get(DT_ANDROID_RELR, d.get(DT_RELR))
rr_size = d.get(DT_ANDROID_RELRSZ, d.get(DT_RELRSZ, 0))
relr = []
if rr_start is not None:
    p = foff(rr_start)
    base = 0
    for i in range(rr_size // 8):
        e, = struct.unpack_from("<Q", data, p + 8 * i)
        if not e & 1:
            relr.append(e); base = e + 8
        else:
            bits, j = e >> 1, 0
            while bits:
                if bits & 1: relr.append(base + 8 * j)
                bits >>= 1; j += 1
            base += 63 * 8
for va in relr:
    stored, = struct.unpack_from("<q", data, foff(va))
    relocs.append((va, R_AARCH64_RELATIVE, stored))
print(f"{len(relocs) - len(relr)} packed + {len(relr)} RELR relocations")
if not relr:
    open(sys.argv[2], "wb").write(data)
    sys.exit(0)

# Encode: relative relocations sorted, in runs with one offset delta; others one group each run of same info.
rel = sorted(r for r in relocs if r[1] == R_AARCH64_RELATIVE)
other = [r for r in relocs if r[1] != R_AARCH64_RELATIVE]
out = bytearray(b"APS2") + sleb(len(relocs)) + sleb(0)
cur_off = cur_add = 0
i = 0
while i < len(rel):
    j = i + 1
    delta = rel[i][0] - cur_off
    if j < len(rel):
        step = rel[j][0] - rel[i][0]
        while j < len(rel) and rel[j][0] - rel[j - 1][0] == step: j += 1
    if j - i >= 3:
        # first one alone (its delta differs), then the run with a common delta
        out += sleb(1) + sleb(GROUPED_BY_INFO | GROUP_HAS_ADDEND) + sleb(R_AARCH64_RELATIVE)
        out += sleb(delta) + sleb(rel[i][2] - cur_add)
        cur_off, cur_add = rel[i][0], rel[i][2]
        out += sleb(j - i - 1) + sleb(GROUPED_BY_INFO | GROUPED_BY_OFFSET_DELTA | GROUP_HAS_ADDEND) + sleb(step) + sleb(R_AARCH64_RELATIVE)
        for k in range(i + 1, j):
            out += sleb(rel[k][2] - cur_add); cur_add = rel[k][2]
        cur_off = rel[j - 1][0]
    else:
        out += sleb(j - i) + sleb(GROUPED_BY_INFO | GROUP_HAS_ADDEND) + sleb(R_AARCH64_RELATIVE)
        for k in range(i, j):
            out += sleb(rel[k][0] - cur_off) + sleb(rel[k][2] - cur_add)
            cur_off, cur_add = rel[k][0], rel[k][2]
    i = j
if other:
    out += sleb(len(other)) + sleb(GROUP_HAS_ADDEND)
    for o, inf, ad in other:
        out += sleb(o - cur_off) + sleb(inf) + sleb(ad - cur_add)
        cur_off, cur_add = o, ad

# Space: the old packed table through the end of the RELR table; when the new table is larger,
# a new read-only segment at the end of the file, in the program header slot of PT_NOTE.
start = pk_start if pk_start is not None else rr_start
end = max((pk_start or 0) + (pk_size or 0), rr_start + rr_size)
room = end - start
print(f"new table {len(out)} bytes, room {room}")
if len(out) <= room:
    p = foff(start)
    data[p:p + room] = bytes(out) + bytes(room - len(out))
else:
    slot = None
    top = 0
    for i in range(phnum):
        typ, flags, off, vaddr, paddr, filesz, memsz, align = struct.unpack_from("<IIQQQQQQ", data, phoff + i * phentsize)
        if typ == 4 and slot is None: slot = i
        if typ == 1: top = max(top, vaddr + memsz)
    if slot is None: sys.exit("no PT_NOTE slot for a new segment")
    fpos = (len(data) + 0xFFF) & ~0xFFF
    vpos = (top + 0xFFF) & ~0xFFF
    data += bytes(fpos - len(data)) + out
    struct.pack_into("<IIQQQQQQ", data, phoff + slot * phentsize, 1, 4, fpos, vpos, vpos, len(out), len(out), 0x1000)
    start = vpos
    print(f"table in a new segment at {vpos:#x}")
newdyn = []
for t, v in dyn:
    if t in (DT_ANDROID_RELR, DT_ANDROID_RELRSZ, DT_ANDROID_RELRENT, DT_RELR, DT_RELRSZ, DT_RELRENT): continue
    if t == DT_ANDROID_RELA: v = start
    if t == DT_ANDROID_RELASZ: v = len(out)
    newdyn.append((t, v))
if pk_start is None:
    newdyn.insert(0, (DT_ANDROID_RELASZ, len(out))); newdyn.insert(0, (DT_ANDROID_RELA, start))
while len(newdyn) < len(dyn): newdyn.append((DT_NULL, 0))
for i, (t, v) in enumerate(newdyn):
    struct.pack_into("<qQ", data, dyn_off + 16 * i, t, v)
open(sys.argv[2], "wb").write(data)

#!/usr/bin/env python3
"""Rename a library inside ELF64 .dynstr sections (DT_NEEDED and DT_SONAME strings).
Usage: so-rename-lib.py OLD NEW FILE...   (OLD and NEW must have the same length)"""
import struct, sys

old, new = sys.argv[1].encode() + b"\0", sys.argv[2].encode() + b"\0"
assert len(old) == len(new), "names must have the same length"
for path in sys.argv[3:]:
    data = bytearray(open(path, "rb").read())
    assert data[:4] == b"\x7fELF" and data[4] == 2, path + ": not ELF64"
    shoff, = struct.unpack_from("<Q", data, 0x28)
    shentsize, shnum, shstrndx = struct.unpack_from("<HHH", data, 0x3A)
    def sh(i):
        return struct.unpack_from("<IIQQQQIIQQ", data, shoff + i * shentsize)
    names = sh(shstrndx)
    count = 0
    for i in range(shnum):
        name, typ, _, _, off, size = sh(i)[:6]
        end = data.index(b"\0", names[4] + name)
        if bytes(data[names[4] + name:end]) != b".dynstr":
            continue
        pos = off
        while True:
            pos = data.find(old, pos, off + size)
            if pos < 0:
                break
            if pos == off or data[pos - 1] == 0:
                data[pos:pos + len(new)] = new
                count += 1
            pos += len(old)
    open(path, "wb").write(data)
    print(f"{path}: {count} renamed")

#!/usr/bin/env python3
"""Copy a PE32+ file, pointing its import directory past the end of its image."""
import struct
import sys

src, dst = sys.argv[1:]
with open(src, "rb") as f:
    pe = bytearray(f.read())
opt = struct.unpack_from("<I", pe, 0x3C)[0] + 24
if struct.unpack_from("<H", pe, opt)[0] != 0x20B:
    sys.exit(f"{src}: not a PE32+ file")
size_of_image = struct.unpack_from("<I", pe, opt + 56)[0]
struct.pack_into("<II", pe, opt + 112 + 8, size_of_image - 16, 40)
with open(dst, "wb") as f:
    f.write(pe)

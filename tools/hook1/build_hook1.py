#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Splice hook1.S into a copy of the stock KC.
usage: build_hook1.py <stock.macho> <out.macho>
Only two places change: the unused tail of __TEXT_BOOT_EXEC and the 2nd instruction
of its entry stub (`cmp x0,#4` -> `b hook_main`)."""
import struct, subprocess, sys, os, hashlib, tempfile

LLVM = "/opt/homebrew/Cellar/llvm/23.1.4/bin"
LLD = "/opt/homebrew/opt/lld/bin/ld.lld"
src, out = sys.argv[1], sys.argv[2]
here = os.path.dirname(os.path.abspath(__file__))

data = bytearray(open(src, "rb").read())
n = struct.unpack_from("<I", data, 16)[0]
off = 32
bx = None
for _ in range(n):
    c, cs = struct.unpack_from("<II", data, off)
    if c == 0x19 and data[off + 8:off + 24].rstrip(b"\0") == b"__TEXT_BOOT_EXEC":
        vm, vs, fo, fs = struct.unpack_from("<4Q", data, off + 24)
        bx = (vm, vs, fo, fs)
    off += cs
    if c == 0x80000035:
        break
assert bx, "no __TEXT_BOOT_EXEC"
vm, vs, fo, fs = bx
MAIN = 0x6b00                         # code, must stay below 0x7000
VEC = 0x7000                          # 2 KiB aligned vector table (+ handler)
assert data[fo + MAIN:fo + vs] == bytes(vs - MAIN), "target area is not free"
assert struct.unpack_from("<I", data, fo + 4)[0] == 0xF100101F, "stub[1] is not cmp x0,#4"
assert struct.unpack_from("<I", data, fo + 0)[0] == 0xD503245F, "stub[0] is not bti c"

with tempfile.TemporaryDirectory() as td:
    o = os.path.join(td, "h.o"); e = os.path.join(td, "h.elf"); b = os.path.join(td, "h.bin")
    ld = os.path.join(td, "h.ld")
    open(ld, "w").write(f"""SECTIONS {{
  . = {vm + MAIN:#x}; .text.main : {{ *(.text.main) }}
  . = {vm + VEC:#x}; .text.vec : {{ *(.text.vec) }}
}}""")
    subprocess.check_call([f"{LLVM}/clang", "--target=aarch64-none-elf", "-march=armv8.2-a",
                           "-c", os.path.join(here, "hook1.S"), "-o", o])
    subprocess.check_call([LLD, "-T", ld, f"--defsym=stub_cont={vm + 8:#x}", "-o", e, o])
    subprocess.check_call([f"{LLVM}/llvm-objcopy", "-O", "binary", "--gap-fill=0", e, b])
    blob = open(b, "rb").read()
    syms = subprocess.check_output([f"{LLVM}/llvm-nm", e]).decode()
    hm = int([l.split()[0] for l in syms.splitlines() if l.endswith(" hook_main")][0], 16)
assert hm == vm + MAIN
assert len(blob) <= vs - MAIN, "hook does not fit"
data[fo + MAIN:fo + MAIN + len(blob)] = blob
# b hook_main from stub+4
rel = (vm + MAIN - (vm + 4)) >> 2
assert rel < (1 << 25)
struct.pack_into("<I", data, fo + 4, 0x14000000 | rel)
open(out, "wb").write(data)
print(f"wrote {out}  md5={hashlib.md5(data).hexdigest()}  hook={len(blob):#x} bytes at bx+{MAIN:#x}")

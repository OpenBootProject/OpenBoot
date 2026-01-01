#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: The Asahi Linux Contributors
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Portions derived from m1n1, MIT, see openboot/LICENSE.MIT
import sys, pathlib
sys.path.append(str(pathlib.Path(__file__).resolve().parents[1]))
sys.path.append(str(pathlib.Path(__file__).resolve().parent))  # chainplan.py, also under python3 -I

import argparse, pathlib, time

parser = argparse.ArgumentParser(description='Mach-O loader for m1n1')
parser.add_argument('-q', '--quiet', action="store_true", help="Disable framebuffer")
parser.add_argument('-n', '--no-sepfw', action="store_true", help="Do not preserve SEPFW")
parser.add_argument('-c', '--call', action="store_true", help="Use call mode")
parser.add_argument('-r', '--raw', action="store_true", help="Image is raw")
parser.add_argument('-E', '--entry-point', action="store", type=int, help="Entry point for the raw image", default=0x800)
parser.add_argument('-x', '--xnu', action="store_true", help="Set up for chainloading XNU")
parser.add_argument('--xnu-virt-base', type=lambda v: int(v, 0), default=0xfffffe0010000000,
                    help="Kernel virtual base used with --xnu (a protocol constant of the XNU boot ABI, same as upstream m1n1's chainload.py)")
parser.add_argument('--inplace', action="store_true", help="Raw object of the running size: copy it over the running one, leave iBoot's data and boot args in place, -b edits only the command line")
parser.add_argument('payload', type=pathlib.Path)
parser.add_argument('boot_args', default=[], nargs="*")
args = parser.parse_args()
if args.inplace and (args.xnu or not args.raw):
    parser.error("--inplace needs --raw and does not combine with --xnu")

from m1n1.setup import *
from m1n1.tgtypes import BootArgs_r1, BootArgs_r2, BootArgs_r3
from m1n1.macho import MachO
from m1n1 import asm
from m1n1.bootmem import BOOT_BLOBS, copy_boot_blobs
from chainplan import plan
from construct import Array, Int64ul

new_base = u.base

if args.raw:
    image = args.payload.read_bytes()
    if not args.inplace:
        image += b"\x00\x00\x00\x00"
    entry = new_base + args.entry_point
else:
    macho = MachO(args.payload.read_bytes())
    image, _ = macho.prepare_image()
    image += b"\x00\x00\x00\x00"
    entry = macho.entry
    entry -= macho.vmin
    entry += new_base

if args.quiet:
    p.iodev_set_usage(IODEV.FB, 0)

if args.no_sepfw:
    blob_names = tuple(name for name in BOOT_BLOBS if name != "SEPFW")
else:
    blob_names = BOOT_BLOBS
memory_map = u.adt["chosen"]["memory-map"]._properties
try:
    cp = plan(new_base, memory_map, memory_map["BootArgs"][0], len(image), args.inplace, blob_names)
except ValueError as e:
    sys.exit("chainload2: refused before anything was written: %s" % e)
blobs, image_size, bootargs_off = cp.get("blobs", []), cp["copy_len"], cp.get("bootargs_off")

print(f"Total region size: 0x{image_size:x} bytes")
image_addr = u.malloc(image_size + (0x4000 if args.inplace else 0))  # in-place: room for the stub behind the staged object

copy_boot_blobs(p, [(name, src, size, image_addr + off) for name, src, size, off in blobs])

print(f"Loading kernel image (0x{len(image):x} bytes)...")
u.compressed_writemem(image_addr, image, True)
p.dc_cvau(image_addr, len(image))

if not args.inplace:
    print("Adjusting addresses in ADT...")
    for name, src, size, off in blobs:
        mm = u.adt["chosen"]["memory-map"]
        mm._properties[name] = (new_base + off, size)
        mm._types[name] = (Array(2, Int64ul), False)
    u.adt["chosen"]["memory-map"].BootArgs = (cp["bootargs"], 0x4000)

if args.xnu:
    def remove_oslog(node):
        names = node.segment_names.split(";")
        try:
            idx = names.index("__OS_LOG")
        except ValueError:
            return
        print(f"Removing __OS_LOG from {node.name}")
        names = names[:idx] + names[idx + 1:]
        node.segment_names = ";".join(names)
        node.segment_ranges = node.segment_ranges[:idx * 32] + node.segment_ranges[32 + idx * 32: ]

    for node in u.adt["/arm-io"]:
        if hasattr(node, "segment_names"):
            remove_oslog(node)

        for nub in node:
            if hasattr(nub, "segment_names"):
                remove_oslog(nub)

rvbar = entry & ~0xfff
if rvbar != u.base:
    print("Setting secondary CPU RVBARs...")

    for cpu in u.adt["cpus"]:
        if cpu.state == "running":
            continue
        addr, size = cpu.cpu_impl_reg
        print(f"  {cpu.name}: [0x{addr:x}] = 0x{rvbar:x}")
        p.write64(addr, rvbar)

if not args.inplace:
    u.push_adt()

print("Setting up bootargs...")
tba = u.ba.copy()

if not args.inplace:
    tba.top_of_kernel_data = new_base + image_size

if len(args.boot_args) > 0:
    boot_args = " ".join(args.boot_args)
    if not args.inplace:
        if "-v" in boot_args.split():
            tba.video.display = 0
        else:
            tba.video.display = 1
    print(f"Setting boot arguments to {boot_args!r}")
    tba.cmdline = boot_args

if args.xnu:
    # Fix virt_base, since we often install m1n1 with it set to 0 which xnu does not like
    tba.virt_base = args.xnu_virt_base + (tba.phys_base & (32 * 1024 * 1024 - 1))
    tba.devtree = u.ba.devtree - u.ba.virt_base + tba.virt_base

bootargs_struct = BootArgs_r1 if tba.revision <= 1 else {2: BootArgs_r2, 3: BootArgs_r3}.get(tba.revision)
if args.inplace:
    # only the command line inside iBoot's page; everything else in it stays as iBoot left it
    if len(args.boot_args) > 0:
        off = 0
        for sc in bootargs_struct.subcons:
            if sc.name == "cmdline":
                break
            off += sc.sizeof()
        iface.writemem(cp["bootargs"] + off, sc.build(tba.cmdline))
elif bootargs_struct:
    iface.writemem(image_addr + bootargs_off, bootargs_struct.build(tba))

print(f"Copying stub...")

STUB = bytes.fromhex("e60302aa2414c1a8441400a9227b0bd522750bd542400091634000d143ffffb5c100209120001fd6")  # preassembled: copy x1->x2/x3 bytes with per-line cache op, then br base+0x800 (x6 kept)
class _Stub:
    addr = image_addr + image_size
    data = STUB
    len = len(STUB)
stub = _Stub()

iface.writemem(stub.addr, stub.data)
p.dc_cvau(stub.addr, stub.len)
p.ic_ivau(stub.addr, stub.len)

print(f"Entry point: 0x{entry:x}")

if args.xnu and p.display_is_external():
    if p.display_start_dcp() >= 0:
        p.display_shutdown(0)

if args.call:
    print(f"Shutting down MMU...")
    try:
        p.mmu_shutdown()
    except ProxyCommandError:
        pass
    print(f"Jumping to stub at 0x{stub.addr:x}")
    p.call(stub.addr, cp["bootargs"], image_addr, new_base, image_size, reboot=True)
else:
    print(f"Reloading into stub at 0x{stub.addr:x}")
    p.reload(stub.addr, cp["bootargs"], image_addr, new_base, image_size)

iface.nop()
print("Proxy is alive again")

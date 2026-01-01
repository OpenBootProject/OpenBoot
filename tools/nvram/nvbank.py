#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""NVRAM bank tool for OpenBoot's settings reader. python3 stdlib only; run with `python3 -I`.

  extract <adt-full.txt|adt.bin> -o bank.bin   the /chosen nvram-proxy-data value (one v3 bank)
  list bank.bin                                header and one line per record; never prints a value
  sanitize bank.bin -o out.bin                 every value byte of every record becomes 0x5A except boot-volume,
                                               auto-boot and boot-args; CRCs recomputed; names and layout kept
  add bank.bin --guid G --name N --value V -o out.bin   append a present record (test fixtures only)

The bank of a real machine holds private records (Find My token, network, Bluetooth): a real bank never goes into the
repository, only the output of `sanitize`.
"""
import argparse
import struct
import sys
import zlib

BANK_SIZE = 0x10000
HDR = 24
REC_HDR = 36
MAGIC = 0x55AA
KEEP = (b"auto-boot", b"boot-args")  # values kept as they are; boot-volume is replaced by SYNTHETIC_BOOT_VOLUME's GUIDs (they name the maintainer's volumes)
SYNTHETIC_GUIDS = (b"AAAAAAAA-1111-2222-3333-444444444444", b"BBBBBBBB-5555-6666-7777-888888888888", b"CCCCCCCC-9999-AAAA-BBBB-CCCCCCCCCCCC")
SYS_GUID = bytes.fromhex("40a0ddd277f84392b4a31e7304206516")
COM_GUID = bytes.fromhex("7c436110ab2a4bbba880fe41995c9f82")


class Err(Exception):
    pass


def guid_text(g):
    h = g.hex().upper()
    return "-".join((h[:8], h[8:12], h[12:16], h[16:20], h[20:]))


def guid_bytes(t):
    h = t.replace("-", "")
    if len(h) != 32 or t.count("-") != 4:
        raise Err("bad guid text: %r" % t)
    try:
        return bytes.fromhex(h)
    except ValueError:
        raise Err("bad guid text: %r" % t)


def check_header(b):
    if len(b) < HDR or b[:4] != b"3VVN":
        raise Err("not a v3 bank (no 3VVN magic)")
    size, gen = struct.unpack_from("<II", b, 4)
    if size < HDR or size > len(b):
        raise Err("bank size field 0x%x does not fit the file (0x%x bytes)" % (size, len(b)))
    return size, gen


def records(b):
    """Yield dicts for every record; Err on a record that does not parse."""
    size, _ = check_header(b)
    off = HDR
    while off + 2 <= size:
        magic = struct.unpack_from("<H", b, off)[0]
        if magic in (0xFFFF, 0):
            return
        if magic != MAGIC or off + REC_HDR > size:
            raise Err("bad record at 0x%x" % off)
        state = b[off + 2]
        nsize, dsize = struct.unpack_from("<II", b, off + 8)
        if not nsize or off + REC_HDR + nsize + dsize > size:
            raise Err("record at 0x%x does not fit" % off)
        guid = bytes(b[off + 16:off + 32])
        crc = struct.unpack_from("<I", b, off + 32)[0]
        n0 = off + REC_HDR
        name = bytes(b[n0:n0 + nsize]).rstrip(b"\0")
        d0 = n0 + nsize
        yield {"off": off, "state": state, "guid": guid, "name": name, "d0": d0, "dlen": dsize, "crc": crc,
               "crc_ok": zlib.crc32(bytes(b[d0:d0 + dsize])) == crc, "end": d0 + dsize}
        off = d0 + dsize


def cls(guid):
    return "system" if guid[:4] == SYS_GUID[:4] else "common"


def adt_walk(b, off=0, path=""):
    """Yield (path, prop name, value) of a binary ADT."""
    nprops, nchildren = struct.unpack_from("<II", b, off)
    off += 8
    name = b""
    props = []
    for _ in range(nprops):
        pname = bytes(b[off:off + 32]).rstrip(b"\0").decode("latin1")
        plen = struct.unpack_from("<I", b, off + 32)[0] & 0x7FFFFFFF
        val = bytes(b[off + 36:off + 36 + plen])
        off += 36 + ((plen + 3) & ~3)
        props.append((pname, val))
        if pname == "name":
            name = val.rstrip(b"\0")
    here = path + "/" + name.decode("latin1") if path else "/" + name.decode("latin1")
    for pname, val in props:
        yield here, pname, val
    for _ in range(nchildren):
        sub = yield from adt_walk(b, off, here)
        off = sub
    return off


def extract(data):
    if data.startswith(b"/device-tree"):
        want, in_node = False, False
        for line in data.decode("ascii", "replace").split("\n"):
            if line and not line.startswith(" "):
                in_node = line.strip() == "/device-tree/chosen"
                continue
            if in_node and line.strip().startswith("nvram-proxy-data:"):
                h = line.split("hex=", 1)[1].split("|")[0].strip()
                return bytes.fromhex(h)
        raise Err("no /chosen nvram-proxy-data in the text dump")
    for path, pname, val in adt_walk(data):
        if path.endswith("/chosen") and path.count("/") == 2 and pname == "nvram-proxy-data":
            return val
    raise Err("no /chosen nvram-proxy-data in the ADT")


def cmd_extract(a):
    bank = extract(open(a.input, "rb").read())
    check_header(bank)
    open(a.o, "wb").write(bank)
    print("extract: %d bytes" % len(bank))


def cmd_list(a):
    b = open(a.input, "rb").read()
    size, gen = check_header(b)
    state, flags, ver = b[12], b[13], b[14]
    ssz, csz = struct.unpack_from("<II", b, 16)
    recs = list(records(b))
    present = sum(1 for r in recs if r["state"] == 0x7F)
    crc_bad = sum(1 for r in recs if not r["crc_ok"])
    print("bank: v3 size=0x%x gen=%d state=0x%02x flags=0x%02x version=%d system_size=0x%x common_size=0x%x" %
          (size, gen, state, flags, ver, ssz, csz))
    for r in recs:
        print("0x%04x state=0x%02x %s %s %s len=%d crc=%s" % (
            r["off"], r["state"], cls(r["guid"]), guid_text(r["guid"]), r["name"].decode("latin1"), r["dlen"],
            "ok" if r["crc_ok"] else "BAD"))
    end = recs[-1]["end"] if recs else HDR
    print("records=%d present=%d crc_bad=%d end=0x%x" % (len(recs), present, crc_bad, end))


def cmd_sanitize(a):
    b = bytearray(open(a.input, "rb").read())
    n = 0
    for r in records(b):
        if r["name"] in KEEP:
            continue
        for i in range(r["d0"], r["d0"] + r["dlen"]):
            b[i] = 0x5A
        if r["name"] == b"boot-volume":
            # a value of the real shape (three GUIDs) carrying synthetic ones; anything else stays Z-filled
            syn = b":".join(SYNTHETIC_GUIDS)
            if r["dlen"] in (len(syn), len(syn) + 1):
                b[r["d0"]:r["d0"] + len(syn)] = syn
        struct.pack_into("<I", b, r["off"] + 32, zlib.crc32(bytes(b[r["d0"]:r["d0"] + r["dlen"]])))
        n += 1
    open(a.o, "wb").write(b)
    print("sanitize: %d records overwritten" % n)


def cmd_add(a):
    b = bytearray(open(a.input, "rb").read())
    size, _ = check_header(b)
    recs = list(records(b))
    off = recs[-1]["end"] if recs else HDR
    name = a.name.encode() + b"\0"
    val = a.value.encode()
    if off + REC_HDR + len(name) + len(val) > size:
        raise Err("the bank is full")
    r = bytearray(REC_HDR)
    struct.pack_into("<H", r, 0, MAGIC)
    r[2] = 0x7F
    struct.pack_into("<II", r, 8, len(name), len(val))
    r[16:32] = guid_bytes(a.guid)
    struct.pack_into("<I", r, 32, zlib.crc32(val))
    b[off:off + REC_HDR + len(name) + len(val)] = bytes(r) + name + val
    open(a.o, "wb").write(b)
    print("add: %s at 0x%x" % (a.name, off))


def main(argv):
    p = argparse.ArgumentParser(description=__doc__.split("\n")[0])
    sub = p.add_subparsers(dest="cmd", required=True)
    s = sub.add_parser("extract")
    s.add_argument("input")
    s.add_argument("-o", required=True)
    s.set_defaults(fn=cmd_extract)
    s = sub.add_parser("list")
    s.add_argument("input")
    s.set_defaults(fn=cmd_list)
    s = sub.add_parser("sanitize")
    s.add_argument("input")
    s.add_argument("-o", required=True)
    s.set_defaults(fn=cmd_sanitize)
    s = sub.add_parser("add")
    s.add_argument("input")
    s.add_argument("--guid", required=True)
    s.add_argument("--name", required=True)
    s.add_argument("--value", required=True)
    s.add_argument("-o", required=True)
    s.set_defaults(fn=cmd_add)
    a = p.parse_args(argv)
    try:
        a.fn(a)
    except (Err, OSError, struct.error) as e:
        print("nvbank: %s" % e, file=sys.stderr)
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

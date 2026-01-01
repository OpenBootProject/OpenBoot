#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""mkslot: build an install slot (openboot/src/obslot.h) from a GPT dump and the install's identity.

  mkslot.py --from-gpt <dump> --vgid <uuid> --area <first>:<last> [--log-guid <guid>] [--tp <blob>] [--nguid <hex>] [--eui64 <hex>]
            --install-id random|<hex> [--sealed-by <text>] -o slot.bin
  mkslot.py --from-cfg openboot/src/nvme_window_cfg.h --from-gpt <dump> --vgid <uuid> ... -o slot.bin     (migration M0 and dual enforcement only:
            the area and the log GUID come from the compiled constants, and the dump's disk GUID must be the cfg's)

<dump>: the 11 GPT blocks of the disk (gptmodel.load_raw). The Apple entries are every used entry that does not touch the area, in table order,
except the log entry, which is the one with --log-guid (mode 2 when found, mode 1 without --log-guid). Nothing is read from a live disk here.
"""
import argparse
import os
import re
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import gptmodel as G  # noqa: E402
import obslot  # noqa: E402

SEALED_BY = "mkslot 1"


class MkslotError(Exception):
    pass


def guid_arg(s):
    return uuid.UUID(s).bytes_le


def hexbytes(s, n):
    b = bytes.fromhex(s)
    if len(b) != n:
        raise MkslotError("%r is not %d bytes" % (s, n))
    return b


def parse_cfg(path):
    """first, last, disk_guid, scratch_guid from nvme_window_cfg.h (the byte initialisers are on-disk byte order)."""
    text = open(path).read()

    def num(name):
        m = re.search(r"#define\s+%s\s+(\d+|0x[0-9a-fA-F]+)ull" % name, text)
        if not m:
            raise MkslotError("%s not in %s" % (name, path))
        return int(m.group(1), 0)

    def guid(name):
        m = re.search(r"#define\s+%s\s+\{([^}]*)\}" % name, text)
        if not m:
            raise MkslotError("%s not in %s" % (name, path))
        b = bytes(int(x, 16) for x in m.group(1).split(","))
        if len(b) != 16:
            raise MkslotError("%s is not 16 bytes" % name)
        return b

    return num("NVME_WINDOW_FIRST"), num("NVME_WINDOW_LAST"), guid("NVME_WINDOW_DISK_GUID"), guid("NVME_WINDOW_SCRATCH_GUID")


def used_entries(arr):
    out = []
    for i in range(G.ENTRY_COUNT):
        e = arr[i * G.ENTRY_SIZE:(i + 1) * G.ENTRY_SIZE]
        if e[:16] != bytes(16):
            out.append(e)
    return out


def build(dump, vgid, area, log_guid=None, tp=None, nguid=None, eui64=None, install_id=None, sealed_by=SEALED_BY, disk_guid_check=None, no_nguid=False):
    """nguid and eui64 are the namespace identity the slot binds to: give both, or say no_nguid=True (recorded in sealed_by) for a disk that reports neither."""
    import struct
    if not no_nguid and (nguid is None or eui64 is None):
        raise MkslotError("NGUID and EUI-64 are required (--nguid, --eui64), or --no-nguid to bind to neither (recorded in the slot)")
    if no_nguid:
        if nguid is not None or eui64 is not None:
            raise MkslotError("--no-nguid excludes --nguid and --eui64")
        sealed_by = (sealed_by + " no-nguid")[:31]
    if vgid == bytes(16):
        raise MkslotError("the volume group id must not be all zero")
    view, nsze = G.load_raw(dump)
    disk_guid = view.pri_hdr[56:72]
    if disk_guid_check is not None and disk_guid != disk_guid_check:
        raise MkslotError("the dump's disk GUID is not the cfg's")
    af, al = area
    if af > al:
        raise MkslotError("area first is above last")
    ents = used_entries(view.pri_entries)
    apple, log = [], None
    for e in ents:
        f, l = struct.unpack_from("<QQ", e, 32)
        if not (l < af or f > al):
            continue                      # touches the area: Windows' (derive refuses anything that straddles)
        if log_guid is not None and e[16:32] == log_guid:
            log = (f, l)
        else:
            apple.append(e)
    fields = dict(install_id=install_id or os.urandom(16), vgid=vgid, disk_guid=disk_guid, nguid=nguid if nguid is not None else bytes(16), eui64=eui64 if eui64 is not None else bytes(8),
                  nsze=nsze, lba_bytes=4096, mode=1, area_first=af, area_last=al, apple_entries=apple, sealed_by=sealed_by)
    if log_guid is not None and log is not None:
        fields.update(mode=2, log_guid=log_guid, log_first=log[0], log_last=log[1])
    if tp:
        fields["tp"] = tp
    return obslot.pack(fields)


def main(argv=None):
    ap = argparse.ArgumentParser(prog="mkslot")
    ap.add_argument("--from-gpt", required=True)
    ap.add_argument("--from-cfg")
    ap.add_argument("--vgid", required=True)
    ap.add_argument("--area")
    ap.add_argument("--log-guid")
    ap.add_argument("--tp")
    ap.add_argument("--nguid")
    ap.add_argument("--eui64")
    ap.add_argument("--no-nguid", action="store_true", help="bind to neither NGUID nor EUI-64 (recorded in sealed_by)")
    ap.add_argument("--install-id", required=True)
    ap.add_argument("--sealed-by", default=SEALED_BY)
    ap.add_argument("-o", "--output", required=True)
    a = ap.parse_args(argv)
    try:
        cfg_disk = None
        if a.from_cfg:
            first, last, cfg_disk, scratch = parse_cfg(a.from_cfg)
            area = (first, last)
            log = scratch if a.log_guid is None else guid_arg(a.log_guid)
        else:
            if not a.area:
                raise MkslotError("--area <first>:<last> or --from-cfg is required")
            f, l = a.area.split(":")
            area = (int(f, 0), int(l, 0))
            log = guid_arg(a.log_guid) if a.log_guid else None
        iid = os.urandom(16) if a.install_id == "random" else hexbytes(a.install_id, 16)
        data = build(open(a.from_gpt, "rb").read(), guid_arg(a.vgid), area, log, open(a.tp, "rb").read() if a.tp else None,
                     hexbytes(a.nguid, 16) if a.nguid else None, hexbytes(a.eui64, 8) if a.eui64 else None, iid, a.sealed_by, cfg_disk, a.no_nguid)
    except (MkslotError, ValueError, OSError) as e:
        print("mkslot: FAIL %s" % e, file=sys.stderr)
        return 1
    with open(a.output, "wb") as f:
        f.write(data[:obslot._u32(data, "size")])  # the region behind `size` is zero: obpack fill-slot pads it
    print("mkslot: wrote %s (%d bytes)" % (a.output, obslot._u32(data, "size")))
    return 0


if __name__ == "__main__":
    sys.exit(main())

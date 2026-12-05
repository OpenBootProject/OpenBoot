#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Handoff extension ABI table: the record sizes and versions of OpenBootHandoff.h.

The EL2 object (the sender) and the FD (the validator) are built separately and shipped together. A record whose size or version
changed in the header makes an FD built before the change refuse the whole handoff (SEC: "invalid handoff"), so the object would not start
UEFI at all. FinalizeFirmware.py stamps this table into OpenBootHandoff.json next to OPENBOOT.fd; every build that embeds an FD checks the
stamp against the header it is built from:

  handoff_abi.py table [--header H]            print the table of the header
  handoff_abi.py check --fd OPENBOOT.fd [--header H]    refuse (exit 1) unless OpenBootHandoff.json next to the FD carries the same table
"""
import argparse
import json
import re
import sys
from pathlib import Path

HEADER = Path(__file__).resolve().parent.parent / "Include" / "OpenBootHandoff.h"


def read_header(path):
    """The header's text plus OpenBootHandoffSize.h next to it (OPENBOOT_HANDOFF_HEADER_SIZE)."""
    path = Path(path)
    size_h = path.with_name("OpenBootHandoffSize.h")
    return path.read_text() + (size_h.read_text() if size_h.is_file() else "")


def table(header_text):
    """{"WLAN": {"size": 104, "version": 2}, ...}: every STATIC_ASSERT (sizeof (OPENBOOT_<X>_EXTENSION) == N) with its OPENBOOT_<X>_VERSION."""
    out = {}
    versions = {m.group(1): int(m.group(2)) for m in re.finditer(r"#define\s+OPENBOOT_(\w+?)_VERSION\s+(\d+)U", header_text)}
    for m in re.finditer(r"STATIC_ASSERT\s*\(\s*sizeof\s*\(\s*OPENBOOT_(\w+?)_EXTENSION\s*\)\s*==\s*(\d+)\s*,", header_text):
        name = m.group(1)
        out[name] = {"size": int(m.group(2)), "version": versions.get(name)}
    core = re.search(r"STATIC_ASSERT\s*\(\s*sizeof\s*\(\s*OPENBOOT_UEFI_HANDOFF\s*\)\s*==\s*OPENBOOT_HANDOFF_HEADER_SIZE", header_text)
    hsz = re.search(r"#define\s+OPENBOOT_HANDOFF_HEADER_SIZE\s+(\d+)", header_text)
    if core and hsz:
        out["HANDOFF"] = {"size": int(hsz.group(1)), "version": versions.get("UEFI_HANDOFF")}
    return out


def check(fd, header):
    want = table(read_header(header))
    if not want or "WLAN" not in want:
        return "no extension table could be read from %s" % header
    manifest = Path(fd).with_name("OpenBootHandoff.json")
    if not manifest.is_file():
        return "%s is missing: cannot prove the FD's handoff ABI" % manifest
    have = json.loads(manifest.read_text()).get("ext_abi")
    if have is None:
        return ("%s has no ext_abi: the FD was built before the handoff ABI stamp and its validator may refuse the records this tree sends "
                "(rebuild it with uefi/build.sh from this tree)" % manifest)
    bad = ["%s: FD %s, header %s" % (k, have.get(k), want.get(k)) for k in sorted(set(want) | set(have)) if have.get(k) != want.get(k)]
    return ("the FD's handoff ABI differs from this tree's header (an EL2 object from this tree cannot start that FD): " + "; ".join(bad)) if bad else None


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("cmd", choices=("table", "check"))
    ap.add_argument("--fd")
    ap.add_argument("--header", default=str(HEADER))
    a = ap.parse_args()
    if a.cmd == "table":
        print(json.dumps(table(read_header(a.header)), indent=1, sort_keys=True))
        return 0
    if not a.fd:
        ap.error("check needs --fd")
    err = check(a.fd, a.header)
    if err:
        print("handoff_abi: REFUSED: " + err, file=sys.stderr)
        return 1
    print("handoff_abi: OK, the FD's handoff ABI equals the header's (%d records)" % len(table(read_header(a.header))))
    return 0


if __name__ == "__main__":
    sys.exit(main())

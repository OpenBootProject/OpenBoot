#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fail a release when vendor firmware could be inside it.

usage: scan_no_firmware.py [--deny-sha256 FILE] PATH...   (files, directories, tar/zip archives; nested archives too)

Exit 0: nothing found. Exit 1: at least one hit (listed as `HIT <path>: <reason>`). Exit 2: usage or read error.
Detects by content and name: Apple `ftab` containers (the Wi-Fi/Bluetooth firmware set), IMG4/IM4P/IM4M DER containers,
Mach-O and ARM firmware names, and, with --deny-sha256, any file or archive member whose sha256 is listed (one hex digest
per line, `#` comments). It is a tripwire, not a proof: it cannot recognise firmware in an unknown encoding.
"""
import argparse
import hashlib
import io
import os
import re
import sys
import tarfile
import zipfile

MAX_DEPTH = 4
MAX_MEMBER = 512 << 20

# DER IA5String "IM4P"/"IM4M"/"IMG4" as the first elements of the container, and the ftab magic.
CONTENT_PATTERNS = [
    # a DER SEQUENCE header (1 to 4 length bytes) directly followed by the IA5String tag; a bare 6-byte constant in a
    # parser (as in our own payload loader) does not match
    (re.compile(rb"\x30(?:\x81.|\x82..|\x83...|\x84....)\x16\x04(?:IM4P|IM4M|IMG4)", re.S), "IMG4/IM4P/IM4M container"),
    (re.compile(rb"rkosftab"), "Apple ftab container"),
]
NAME_PATTERNS = [
    (re.compile(r"(^|/)n1-[0-9a-f]{16}\.bin$"), "N1 firmware file name"),
    (re.compile(r"(^|/)n1-firmware\.bin$"), "N1 firmware file name"),
    (re.compile(r"\.(im4p|im4m|img4|ftab)$", re.I), "firmware container extension"),
    (re.compile(r"(^|/)[A-Za-z0-9]+_Multitouch[^/]*$"), "Multitouch firmware name"),
    (re.compile(r"(^|/)ftab[^/]*\.bin$", re.I), "ftab file name"),
]
SCAN_WINDOW = 64 << 20


def load_deny(path):
    out = set()
    with open(path) as f:
        for ln in f:
            ln = ln.split("#", 1)[0].strip().lower()
            if ln:
                if not re.fullmatch(r"[0-9a-f]{64}", ln):
                    raise ValueError("bad digest line: %r" % ln)
                out.add(ln)
    return out


def check_bytes(name, data, deny, hits):
    for rx, why in NAME_PATTERNS:
        if rx.search(name):
            hits.append((name, why))
    for rx, why in CONTENT_PATTERNS:
        if rx.search(data[:SCAN_WINDOW]) or (len(data) > SCAN_WINDOW and rx.search(data[SCAN_WINDOW:])):
            hits.append((name, why))
    if deny and hashlib.sha256(data).hexdigest() in deny:
        hits.append((name, "sha256 on the deny list"))


def scan_blob(name, data, deny, hits, depth):
    check_bytes(name, data, deny, hits)
    if depth >= MAX_DEPTH:
        return
    bio = io.BytesIO(data)
    if zipfile.is_zipfile(bio):
        with zipfile.ZipFile(bio) as z:
            for i in z.infolist():
                if not i.is_dir() and i.file_size <= MAX_MEMBER:
                    scan_blob("%s!%s" % (name, i.filename), z.read(i), deny, hits, depth + 1)
        return
    bio.seek(0)
    try:
        with tarfile.open(fileobj=bio) as t:
            for m in t:
                if m.isfile() and m.size <= MAX_MEMBER:
                    f = t.extractfile(m)
                    scan_blob("%s!%s" % (name, m.name), f.read(), deny, hits, depth + 1)
    except tarfile.TarError:
        pass


def scan_path(path, deny, hits):
    if os.path.isdir(path):
        for root, dirs, files in os.walk(path):
            dirs.sort()
            for fn in sorted(files):
                scan_path(os.path.join(root, fn), deny, hits)
        return
    if os.path.islink(path) or not os.path.isfile(path):
        return
    with open(path, "rb") as f:
        scan_blob(path, f.read(), deny, hits, 0)


def main(argv):
    ap = argparse.ArgumentParser(prog="scan_no_firmware")
    ap.add_argument("--deny-sha256")
    ap.add_argument("paths", nargs="+")
    a = ap.parse_args(argv)
    try:
        deny = load_deny(a.deny_sha256) if a.deny_sha256 else set()
        hits = []
        for p in a.paths:
            if not os.path.exists(p):
                print("error: no such path: %s" % p, file=sys.stderr)
                return 2
            scan_path(p, deny, hits)
    except (OSError, ValueError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 2
    for n, why in hits:
        print("HIT %s: %s" % (n, why))
    if hits:
        return 1
    print("no firmware found in %d path(s)" % len(a.paths))
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

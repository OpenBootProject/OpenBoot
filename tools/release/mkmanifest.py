#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Write a canonical release manifest.json for every file under DIR.

usage: mkmanifest.py --dir DIR --release VER --commit SHA --seq N --expires YYYY-MM-DDTHH:MM:SSZ -o OUT
         [--bundle NAME] [--obans-pkg NAME] [--firmware-allow FILE.json] [--extra FILE.json]

Canonical form: sorted keys, no spaces, UTF-8, trailing newline. Each file entry is
{"md5","name","sha256","size"}. firmware_allow holds digests only, never firmware.
"""
import argparse
import hashlib
import json
import os
import re
import sys

EXPIRES_RE = re.compile(r"^\d{4}-\d{2}-\d{2}T\d{2}:\d{2}:\d{2}Z$")
NAME_RE = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._/-]*$")
HEX64 = re.compile(r"^[0-9a-f]{64}$")
SKIP = {"manifest.json", "manifest.json.sig"}


def die(msg):
    print("mkmanifest: " + msg, file=sys.stderr)
    sys.exit(2)


def digest(path):
    m, s, n = hashlib.md5(), hashlib.sha256(), 0
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            m.update(b)
            s.update(b)
            n += len(b)
    return m.hexdigest(), s.hexdigest(), n


LAB_HOLD = b"ob-lab-hold: 1"
OWN_PIN = b"ob-sideload-own-pin: 1"   # OB_SIDELOAD_OWN_PIN=1 (owner decision 2026-12-06): a sideloaded development image, never published


def has_marker(path, marker):
    """True when the file carries the marker (read in 1 MiB blocks with an overlap, so a marker across a block edge is found)."""
    keep = b""
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            if marker in keep + b:
                return True
            keep = b[-(len(marker) - 1):]
    return False


def has_lab_hold(path):
    """True when the file carries the lab-hold marker (an object built with the unauthenticated USB hold)."""
    return has_marker(path, LAB_HOLD)


def check_allow(a):
    if not isinstance(a, dict):
        die("firmware_allow must be an object")
    for build, kinds in a.items():
        if not isinstance(kinds, dict):
            die("firmware_allow[%s] must be an object" % build)
        for k, lst in kinds.items():
            if not isinstance(lst, list) or not all(isinstance(x, str) and HEX64.match(x) for x in lst):
                die("firmware_allow[%s][%s] must be a list of sha256 hex digests" % (build, k))


def build(args):
    if args.seq < 1:
        die("seq must be >= 1")
    if not EXPIRES_RE.match(args.expires):
        die("expires must be YYYY-MM-DDTHH:MM:SSZ (UTC)")
    files = []
    for root, _, names in os.walk(args.dir):
        for n in names:
            p = os.path.join(root, n)
            rel = os.path.relpath(p, args.dir).replace(os.sep, "/")
            if rel in SKIP or os.path.islink(p):
                continue
            if not NAME_RE.match(rel) or ".." in rel.split("/"):
                die("unsafe file name: " + rel)
            if has_lab_hold(p):
                die("refusing %s: it carries the lab-hold marker (the USB hold must not be published)" % rel)
            if has_marker(p, OWN_PIN):
                die("refusing %s: it carries the own-pin marker (OB_SIDELOAD_OWN_PIN=1, a development image, must not be published)" % rel)
            md5, sha, size = digest(p)
            files.append({"md5": md5, "name": rel, "sha256": sha, "size": size})
    if not files:
        die("no files")
    files.sort(key=lambda e: e["name"])
    by = {e["name"]: e for e in files}
    m = {}
    if args.extra:
        m.update(json.load(open(args.extra)))
    m.update({"schema": 1, "release": args.release, "commit": args.commit,
              "release_seq": args.seq, "expires": args.expires, "files": files})
    if args.bundle:
        if args.bundle not in by:
            die("bundle not among files")
        m["bundle"] = args.bundle
    if args.obans_pkg:
        if args.obans_pkg not in by:
            die("obans package not among files")
        m["obans_pkg"] = by[args.obans_pkg]["sha256"]
    if args.firmware_allow:
        a = json.load(open(args.firmware_allow))
        check_allow(a)
        m["firmware_allow"] = a
    return (json.dumps(m, sort_keys=True, separators=(",", ":"), ensure_ascii=False) + "\n").encode()


def main(argv=None):
    ap = argparse.ArgumentParser(prog="mkmanifest.py")
    ap.add_argument("--dir", required=True)
    ap.add_argument("--release", required=True)
    ap.add_argument("--commit", required=True)
    ap.add_argument("--seq", required=True, type=int)
    ap.add_argument("--expires", required=True)
    ap.add_argument("--bundle")
    ap.add_argument("--obans-pkg")
    ap.add_argument("--firmware-allow")
    ap.add_argument("--extra")
    ap.add_argument("-o", "--out", required=True)
    a = ap.parse_args(argv)
    data = build(a)
    with open(a.out, "wb") as f:
        f.write(data)
    return 0


if __name__ == "__main__":
    sys.exit(main())

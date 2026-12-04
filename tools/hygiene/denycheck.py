#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fail when the tracked tree carries numbers of a private deny list (the geometry of a real disk).

usage: denycheck.py [--root DIR] [--require]

The list is never in the repository. Put it in the environment variable OB_HYGIENE_DENY, either as the list itself (a CI
secret) or as the path of a file. One integer per line, decimal or 0x hex; '#' starts a comment. Each number is searched in
every tracked file in these forms:

  text    decimal, and hex in any case with any run of leading zeros ("0x" prefixes and zero padding included), for the number
          itself and for the number times 8, 512 and 4096 (sector, block and byte offsets of the same LBA)
  binary  the number as little-endian 8 bytes, and as 4 bytes when it fits

Exit 0: no hit, or no list set (skipped, unless --require). Exit 1: a hit (the file and the form are printed, never the number).
Exit 2: unusable list or root.
"""
import argparse
import os
import re
import struct
import subprocess
import sys

MULTIPLIERS = (1, 8, 512, 4096)


def parse_list(text):
    nums = []
    for ln in text.splitlines():
        ln = ln.split("#", 1)[0].strip()
        if not ln:
            continue
        try:
            n = int(ln, 0)
        except ValueError:
            raise ValueError("not an integer: %r" % ln[:12])
        if n < 0 or n >= 1 << 64:
            raise ValueError("out of range")
        nums.append(n)
    return nums


def load_env(value):
    if os.path.isfile(value):
        return parse_list(open(value).read())
    return parse_list(value)


def text_patterns(nums):
    pats = []
    for i, n in enumerate(nums):
        for m in MULTIPLIERS:
            v = n * m
            if v >= 1 << 64:
                continue
            if v >= 4096:  # a smaller value is too common to be a finding by itself
                pats.append(((i, m, "dec"), re.compile(r"(?<![0-9])%d(?![0-9])" % v)))
                pats.append(((i, m, "hex"), re.compile(r"(?<![0-9a-f])0*%x(?![0-9a-f])" % v, re.I)))
    return pats


def binary_patterns(nums):
    pats = []
    for i, n in enumerate(nums):
        for m in MULTIPLIERS:
            v = n * m
            if v < 1 << 32 and v >= 1 << 16:
                pats.append(((i, m, "le32"), struct.pack("<I", v)))
            if v >= 1 << 16 and v < 1 << 64:
                pats.append(((i, m, "le64"), struct.pack("<Q", v)))
    return pats


def tracked(root):
    if os.path.isdir(os.path.join(root, ".git")) or os.path.isfile(os.path.join(root, ".git")):
        r = subprocess.run(["git", "-C", root, "ls-files", "-z"], capture_output=True)
        if r.returncode == 0:
            return [os.path.join(root, p.decode()) for p in r.stdout.split(b"\0") if p]
    out = []
    for d, dirs, files in os.walk(root):
        dirs[:] = [x for x in dirs if x != ".git"]
        out += [os.path.join(d, f) for f in files]
    return out


def scan(root, nums):
    tp, bp = text_patterns(nums), binary_patterns(nums)
    hits = []
    for p in tracked(root):
        if os.path.islink(p) or not os.path.isfile(p):
            continue
        try:
            data = open(p, "rb").read()
        except OSError:
            continue
        rel = os.path.relpath(p, root)
        if b"\0" not in data[:8192]:
            text = data.decode("utf-8", "replace")
            for key, rx in tp:
                if rx.search(text):
                    hits.append((rel, key))
        for key, pat in bp:
            if pat in data:
                hits.append((rel, key))
    return hits


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", default=".")
    ap.add_argument("--require", action="store_true", help="fail when no list is set")
    a = ap.parse_args(argv)
    val = os.environ.get("OB_HYGIENE_DENY", "")
    if not val.strip():
        print("denycheck: no deny list set (OB_HYGIENE_DENY): %s" % ("FAIL" if a.require else "skipped"))
        return 2 if a.require else 0
    try:
        nums = load_env(val)
    except ValueError as e:
        print("denycheck: unusable list: %s" % e)
        return 2
    if not nums:
        print("denycheck: the list is empty")
        return 2
    hits = scan(a.root, nums)
    for rel, (i, m, form) in hits:
        print("denycheck: HIT %s: entry %d x%d as %s" % (rel, i + 1, m, form))
    print("denycheck: %d numbers, %d hits" % (len(nums), len(hits)))
    return 1 if hits else 0


if __name__ == "__main__":
    sys.exit(main())

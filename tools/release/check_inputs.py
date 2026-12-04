#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Check the ceremony-signed release inputs against release-inputs.lock.

usage: check_inputs.py LOCK DIR

For every line `<name> <sha256> <signer-sha256>` of the lock, DIR must hold the file <name> and <name>.signer-sha256 (one
hex digest, produced by the offline signing step). Refused (exit 1): a lock value UNSET, a missing file, a file digest that
differs, a signer fingerprint that differs from the lock (this is how a lab-signed package is refused). Exit 2: usage error.
"""
import hashlib
import os
import re
import sys

HEX64 = re.compile(r"^[0-9a-f]{64}$")


def sha256(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for chunk in iter(lambda: f.read(1 << 20), b""):
            h.update(chunk)
    return h.hexdigest()


def parse_lock(path):
    rows = []
    with open(path) as f:
        for n, ln in enumerate(f, 1):
            ln = ln.split("#", 1)[0].strip()
            if not ln:
                continue
            parts = ln.split()
            if len(parts) != 3:
                raise ValueError("%s:%d: want 3 fields" % (path, n))
            rows.append(tuple(parts))
    if not rows:
        raise ValueError("lock has no entries")
    return rows


def check(lock, d):
    problems = []
    for name, want, want_signer in parse_lock(lock):
        if "/" in name or name.startswith("."):
            problems.append("%s: bad name" % name)
            continue
        if want == "UNSET" or want_signer == "UNSET":
            problems.append("%s: lock value UNSET (key ceremony not run)" % name)
            continue
        if not (HEX64.match(want) and HEX64.match(want_signer)):
            problems.append("%s: lock value is not a sha256" % name)
            continue
        p = os.path.join(d, name)
        sp = p + ".signer-sha256"
        if not os.path.isfile(p):
            problems.append("%s: input missing" % name)
            continue
        if not os.path.isfile(sp):
            problems.append("%s: signer fingerprint file missing" % name)
            continue
        if sha256(p) != want:
            problems.append("%s: sha256 differs from the lock" % name)
        with open(sp) as f:
            got = f.read().strip().lower()
        if got != want_signer:
            problems.append("%s: signer differs from the lock (lab-signed or wrong key)" % name)
    return problems


def main(argv):
    if len(argv) != 2:
        print("usage: check_inputs.py LOCK DIR", file=sys.stderr)
        return 2
    try:
        problems = check(argv[0], argv[1])
    except (OSError, ValueError) as e:
        print("error: %s" % e, file=sys.stderr)
        return 2
    for p in problems:
        print("REFUSED %s" % p)
    if problems:
        return 1
    print("release inputs match the lock")
    return 0


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

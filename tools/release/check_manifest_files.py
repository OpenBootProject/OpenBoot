#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""check_manifest_files.py <manifest.json> <dir>

Refuses (exit 2) unless the manifest's files list is exactly the regular files under <dir> (manifest.json and manifest.json.sig
excepted) with equal sha256, md5 and size. sign-release.sh runs it on the owner's local rebuild before signing, and the publish job
runs it on the artefact it uploads, so the signature binds the bytes that are published and not what a CI runner wrote into the manifest.
"""
import hashlib
import json
import os
import sys

SKIP = {"manifest.json", "manifest.json.sig"}


def digest(path):
    m, s, n = hashlib.md5(), hashlib.sha256(), 0
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            m.update(b)
            s.update(b)
            n += len(b)
    return m.hexdigest(), s.hexdigest(), n


def check(manifest, d):
    """Returns a list of problems (empty = the manifest matches the directory)."""
    bad = []
    try:
        m = json.load(open(manifest, "rb"))
        entries = m["files"]
        by = {}
        for e in entries:
            if e["name"] in by:
                bad.append("duplicate manifest entry " + e["name"])
            by[e["name"]] = e
    except (OSError, ValueError, KeyError, TypeError) as ex:
        return ["unreadable manifest: %s" % ex]
    have = set()
    for root, _, names in os.walk(d):
        for n in names:
            p = os.path.join(root, n)
            rel = os.path.relpath(p, d).replace(os.sep, "/")
            if rel in SKIP:
                continue
            if os.path.islink(p):
                bad.append("symlink in the artefact: " + rel)
                continue
            have.add(rel)
    for n in sorted(have - set(by)):
        bad.append("file not in the manifest: " + n)
    for n in sorted(set(by) - have):
        bad.append("manifest entry without a file: " + n)
    for n in sorted(have & set(by)):
        md5, sha, size = digest(os.path.join(d, n))
        e = by[n]
        if (e.get("sha256"), e.get("md5"), e.get("size")) != (sha, md5, size):
            bad.append("digest differs from the manifest: " + n)
    return bad


def main(argv):
    if len(argv) != 3:
        print("usage: check_manifest_files.py <manifest.json> <dir>", file=sys.stderr)
        return 64
    bad = check(argv[1], argv[2])
    for b in bad:
        print("REFUSED: " + b, file=sys.stderr)
    return 2 if bad else 0


if __name__ == "__main__":
    sys.exit(main(sys.argv))

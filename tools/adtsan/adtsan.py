#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ADT sanitiser: an allowlist, not a denylist.

sanitize IN OUT [--manifest FILE] [--allow FILE]  keep every node, keep only allowlisted properties, list the rest
check FILE [--allow FILE]                         exit 1 if a property outside the allowlist is present
verify IN OUT [--allow FILE] [--benign FILE]      exit 1 if a dropped value of IN occurs anywhere in OUT
audit FILE [--allow FILE]                         print every kept property with its full value in hex

The allowlist is the protection. No heuristic (MAC or serial look-alikes) is used and none is claimed.
Allowlist file: one rule per line, `name-glob` (any path) or `path-glob:name-glob`; `#` starts a comment.
"""
import fnmatch
import os
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import adtlib  # noqa: E402


class Allowlist:
    def __init__(self, names=(), scoped=()):
        self.names = list(names)
        self.scoped = list(scoped)  # (path glob, name glob)

    def allows(self, path, name):
        if any(fnmatch.fnmatchcase(name, g) for g in self.names):
            return True
        return any(fnmatch.fnmatchcase(path, pg) and fnmatch.fnmatchcase(name, ng) for pg, ng in self.scoped)

    @classmethod
    def load(cls, filename):
        a = cls()
        with open(filename) as f:
            for line in f:
                line = line.split("#", 1)[0].strip()
                if not line:
                    continue
                if ":" in line:
                    p, n = line.split(":", 1)
                    a.scoped.append((p.strip(), n.strip()))
                else:
                    a.names.append(line)
        return a


# (c). The tail of the name list is the
# configuration numbers the older trimmed fixture (devices/t6050/j716s/adt-min.bin) keeps; none is an identifier.
DEFAULT_ALLOW = Allowlist(
    names=["name", "compatible", "device_type", "reg", "ranges", "#address-cells", "#size-cells", "chip-id",
           "board-id", "dram-base", "dram-size", "cluster-id", "AAPL,phandle", "interrupts",
           "cluster-core-id", "cluster-type", "max_cpus", "cpu-cluster-count", "#main-cpus"],
    scoped=[("/chosen/carveout-memory-map", "region-id-*"), ("/chosen/carveout-memory-map", "region-name-id-*"),
            ("/arm-io/aic", "aic-*")])


def sanitize(root, allow):
    """Return (trimmed copy, manifest). The manifest lists (path, name, length) of every dropped property."""
    manifest = []

    def rec(node, path):
        out = adtlib.Node()
        for p in node.props:
            if allow.allows(path, p.name):
                out.props.append(adtlib.Prop(p.name, p.value, p.flags))
            else:
                manifest.append((path, p.name, len(p.value)))
        for c in node.children:
            cp = (path if path != "/" else "") + "/" + c.name
            out.children.append(rec(c, cp))
        return out

    return rec(root, "/"), manifest


def check(root, allow):
    """Return the (path, name, length) of every property outside the allowlist."""
    return [(p, pr.name, len(pr.value)) for p, n in root.walk() for pr in n.props if not allow.allows(p, pr.name)]


def _sensitive(v):
    # a value of 4 bytes or more with at least 4 distinct bytes; shorter or flatter values (0, 1, 0x0c000000,
    # a repeated byte) occur in every tree and would match anywhere
    return len(v) >= 4 and len(set(v)) >= 4


def load_benign(filename):
    """Name globs of dropped properties whose values are known not to identify anything (addresses, model names)
    and that occur in the output by coincidence. A human reviews this list; it never contains an identifier name."""
    with open(filename) as f:
        return [ln.split("#", 1)[0].strip() for ln in f if ln.split("#", 1)[0].strip()]


def verify(src, out_bytes, allow, benign=()):
    """Return (path, name, length) of every dropped value of src that occurs in out_bytes, except values of
    properties named in `benign`."""
    hits = []
    for p, n in src.walk():
        for pr in n.props:
            if allow.allows(p, pr.name) or not _sensitive(pr.value):
                continue
            if any(fnmatch.fnmatchcase(pr.name, g) for g in benign):
                continue
            if pr.value in out_bytes:
                hits.append((p, pr.name, len(pr.value)))
    return hits


def audit(root, allow):
    for p, n in root.walk():
        for pr in n.props:
            if allow.allows(p, pr.name):
                print("%s\t%s\t%d\t%s" % (p, pr.name, len(pr.value), pr.value.hex()))


def _opt(args, flag):
    if flag in args:
        i = args.index(flag)
        v = args[i + 1]
        del args[i:i + 2]
        return v
    return None


def main(argv):
    args = list(argv)
    if not args:
        print(__doc__)
        return 2
    cmd = args.pop(0)
    allow_file = _opt(args, "--allow")
    manifest_file = _opt(args, "--manifest")
    benign_file = _opt(args, "--benign")
    allow = Allowlist.load(allow_file) if allow_file else DEFAULT_ALLOW
    try:
        if cmd == "sanitize" and len(args) == 2:
            with open(args[0], "rb") as f:
                src = adtlib.parse(f.read())
            out, man = sanitize(src, allow)
            data = adtlib.emit(out)
            with open(args[1], "wb") as f:
                f.write(data)
            if manifest_file:
                with open(manifest_file, "w") as f:
                    for row in man:
                        f.write("%s\t%s\t%d\n" % row)
            nodes = sum(1 for _ in out.walk())
            print("sanitize: %d nodes kept, %d properties dropped, %d bytes written" % (nodes, len(man), len(data)))
            return 0
        if cmd == "check" and len(args) == 1:
            with open(args[0], "rb") as f:
                bad = check(adtlib.parse(f.read()), allow)
            for row in bad[:20]:
                print("check: %s: property %s (%d bytes) is not allowlisted" % (args[0], row[1], row[2]) + " at " + row[0])
            if bad:
                print("check: FAIL %s: %d properties outside the allowlist" % (args[0], len(bad)))
                return 1
            print("check: PASS %s" % args[0])
            return 0
        if cmd == "verify" and len(args) == 2:
            with open(args[0], "rb") as f:
                src = adtlib.parse(f.read())
            with open(args[1], "rb") as f:
                outb = f.read()
            hits = verify(src, outb, allow, load_benign(benign_file) if benign_file else ())
            for row in hits[:20]:
                print("verify: dropped value of %s %s (%d bytes) occurs in %s" % (row[0], row[1], row[2], args[1]))
            if hits:
                print("verify: FAIL %d dropped values occur in the output" % len(hits))
                return 1
            print("verify: PASS no dropped value of 4 bytes or more with 4 distinct bytes occurs in %s" % args[1])
            return 0
        if cmd == "audit" and len(args) == 1:
            with open(args[0], "rb") as f:
                audit(adtlib.parse(f.read()), allow)
            return 0
    except (adtlib.AdtError, OSError) as e:
        print("adtsan: %s" % e, file=sys.stderr)
        return 2
    print(__doc__)
    return 2


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

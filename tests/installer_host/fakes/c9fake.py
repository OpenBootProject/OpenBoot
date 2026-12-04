# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Fake `diskutil` and `nvram` of the C9 gate test (tests/installer_host/test_c9_gate.sh). State lives in $C9_DIR across calls:
dump.bin (GPT head+tail as gptread.encode writes it), meta.json (renumbering epoch and GUID counter), nvram.txt (name<TAB>value).
No real tool is reached. Fault switches (environment): C9_MISPLACE=n shifts a new partition by n LBAs; C9_NOERASE=1 makes
eraseVolume do nothing; C9_ERASE_FAIL=1 makes it fail with rc 1; C9_ERASE_TAMPER=1 makes eraseVolume also rename the container entry."""
import json
import os
import plistlib
import sys
import uuid

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import gptfake  # noqa: E402
from gptfake import FakeDisk, gptread  # noqa: E402

D = os.environ["C9_DIR"]


def log(s):
    with open(os.path.join(D, "log"), "a") as f:
        f.write(s + "\n")


def load():
    g = gptread.parse_dump(open(os.path.join(D, "dump.bin"), "rb").read())
    fd = FakeDisk(g, misplace=int(os.environ.get("C9_MISPLACE") or "0"))
    m = json.load(open(os.path.join(D, "meta.json")))
    fd.epoch, fd.counter = m["epoch"], m["counter"]
    return fd


def save(fd):
    open(os.path.join(D, "dump.bin"), "wb").write(gptread.encode(fd.g))
    json.dump({"epoch": fd.epoch, "counter": fd.counter}, open(os.path.join(D, "meta.json"), "w"))


def diskutil(a):
    log("diskutil " + " ".join(a))
    fd = load()
    if a[:2] == ["info", "-plist"] and a[2] == "disk0":
        sys.stdout.buffer.write(plistlib.dumps({"DeviceBlockSize": 4096, "TotalSize": fd.g.nsze * 4096}))
        return 0
    if a[:2] == ["info", "-plist"]:
        r = fd(("diskutil",) + tuple(a))
        sys.stdout.buffer.write(r.stdout)
        return r.returncode
    if a[0] == "addPartition":
        r = fd(("diskutil",) + tuple(a))
        save(fd)
        return r.returncode
    if a[:3] == ["eraseVolume", "free", "free"]:
        e = fd._by_dev(a[3])
        if e is None:
            return 1
        if os.environ.get("C9_ERASE_FAIL"):
            print("Error: -69888: the volume is in use", file=sys.stderr)
            return 1
        if os.environ.get("C9_NOERASE"):
            return 0
        ents = [x for x in fd.g.entries if x is not e]
        if os.environ.get("C9_ERASE_TAMPER"):
            ents = [gptfake.Entry(x.index, x.raw[:56] + b"X\0" + x.raw[58:]) if x.first == gptfake.CONTAINER[0] else x for x in ents]
        fd._set(ents)
        fd._wrote()
        save(fd)
        return 0
    print("diskutil: unexpected %s" % a, file=sys.stderr)
    return 1


def nvram(a):
    log("nvram " + " ".join(a))
    p = os.path.join(D, "nvram.txt")
    cur = {}
    if os.path.exists(p):
        for ln in open(p):
            k, _, v = ln.rstrip("\n").partition("\t")
            cur[k] = v
    if a[0] == "-d":
        cur.pop(a[1], None)
    elif a[0] in cur:
        name = a[0].partition(":")[2]
        print("%s\t%s" % (name, cur[a[0]]))
        return 0
    else:
        print("nvram: Error getting variable - '%s': (iokit/common) data was not found" % a[0], file=sys.stderr)
        return 1
    open(p, "w").write("".join("%s\t%s\n" % kv for kv in cur.items()))
    return 0


if __name__ == "__main__":
    tool, args = sys.argv[1], sys.argv[2:]
    sys.exit({"diskutil": diskutil, "nvram": nvram}[tool](args))

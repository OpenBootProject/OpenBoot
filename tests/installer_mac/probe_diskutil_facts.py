#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Measures what diskutil really does on a DISK IMAGE (never a real disk): placement rule, size syntax, GUID lookup,
type handling, names. Prints one line per fact. Python 3.9 compatible (stock macOS). Usage: probe_diskutil_facts.py"""
import os, types, plistlib, re, struct, subprocess, sys, tempfile, uuid, shutil

def sh(*a):
    r = subprocess.run(list(a), capture_output=True)
    return r.returncode, r.stdout, r.stderr

def info(dev):
    rc, o, _ = sh("diskutil", "info", "-plist", dev)
    return plistlib.loads(o) if rc == 0 and o else {}

def require_image(dev):
    d = info(dev)
    if d.get("VirtualOrPhysical") != "Virtual" or d.get("BusProtocol") != "Disk Image" or d.get("Internal") not in (False, True):
        sys.exit("REFUSED: %s is not a disk image (BusProtocol=%r Virtual=%r)" % (dev, d.get("BusProtocol"), d.get("VirtualOrPhysical")))
    return d

def whole(dev):
    return re.match(r"^(/dev/)?r?(disk\d+)", dev).group(2)

def dump(disk):
    d = require_image("/dev/" + disk)
    bs = d["DeviceBlockSize"]
    p = subprocess.run(["dd", "if=/dev/r" + disk, "bs=%d" % bs, "count=%d" % (2 + 16384 // bs)], capture_output=True).stdout
    h = p[bs:2 * bs]
    elba, n, esz = struct.unpack_from("<QII", h, 72)
    out = []
    for i in range(n):
        e = p[elba * bs + i * esz: elba * bs + (i + 1) * esz]
        if e[:16] == b"\0" * 16:
            continue
        f, l = struct.unpack_from("<QQ", e, 32)
        out.append((i, str(uuid.UUID(bytes_le=e[16:32])).upper(), str(uuid.UUID(bytes_le=e[:16])).upper(), f, l,
                    e[56:128].decode("utf-16-le").rstrip("\0")))
    return bs, out

def slice_of(disk, guid):
    d = info(guid)
    return d.get("DeviceIdentifier"), d

def run_w(disk, *argv, allow=()):
    """every write command: re-verify the target is an image first."""
    require_image("/dev/" + disk)
    for t in argv:
        if re.match(r"^(/dev/)?r?disk\d+", str(t)) and whole(t) != disk and t not in allow:
            sys.exit("REFUSED: %s is not the test image %s" % (t, disk))
    rc, o, e = sh(*argv)
    return types.SimpleNamespace(returncode=rc, stdout=o, stderr=e)

def main():
    w = tempfile.mkdtemp(prefix="obpart.")
    disk = None
    try:
        img = os.path.join(w, "t.sparseimage")
        rc, o, e = sh("hdiutil", "create", "-size", "8g", "-layout", "NONE", "-type", "SPARSE", img)
        assert rc == 0, e
        rc, o, e = sh("hdiutil", "attach", "-nomount", "-noverify", img)
        assert rc == 0, e
        disk = o.decode().split()[0].replace("/dev/", "")
        d = require_image("/dev/" + disk)
        bs = d["DeviceBlockSize"]
        MIB = (1 << 20) // bs
        print("FACT image: BusProtocol=%s Virtual=%s Internal=%s DeviceBlockSize=%s TotalSize=%s" % (
            d["BusProtocol"], d["VirtualOrPhysical"], d.get("Internal"), d["DeviceBlockSize"], d["TotalSize"]))
        r = run_w(disk, "diskutil", "partitionDisk", "/dev/" + disk, "GPT", "APFS", "Base", "1500M", "Free Space", "gapA", "1200M",
                  "JHFS+", "Mid", "300M", "Free Space", "gapB", "800M", "APFS", "Tail", "R")
        print("partitionDisk rc=%d" % r.returncode)
        key = lambda t: [x[1:] for x in t]
        T0 = dump(disk)[1]
        for x in T0: print("  T0", x)
        APFS = "7C3457EF-0000-11AA-AA11-00306543ECAC"; HFS = "48465300-0000-11AA-AA11-00306543ECAC"
        ESP = "C12A7328-F81F-11D2-BA4B-00A0C93EC93B"; BAS = "EBD0A0A2-B9E5-4433-87C0-68B6B72699C7"
        base = next(x for x in T0 if x[2] == APFS)
        mid = next(x for x in T0 if x[2] == HFS)

        def add(anchor, t, size, name="%noformat%"):
            pre = dump(disk)[1]
            s = slice_of(disk, anchor[1])[0]
            r = run_w(disk, "diskutil", "addPartition", s, t, name, size)
            post = dump(disk)[1]
            new = [x for x in post if x[1] not in {y[1] for y in pre}]
            oldsame = all(y[1:] in [z[1:] for z in post] for y in pre)
            print("ADD anchor.end+1=%d(mod1MiB=%d) req=%s rc=%d -> %s oldsame=%s %s" % (
                anchor[4] + 1, (anchor[4] + 1) % MIB, size, r.returncode,
                [("first", x[3], "dfirst", x[3] - (anchor[4] + 1), "mod", x[3] % MIB, "len", x[4] - x[3] + 1, "lenB", (x[4] - x[3] + 1) * bs, "end+1mod", (x[4] + 1) % MIB, "name", x[5]) for x in new],
                oldsame, ("ERR " + (r.stdout + r.stderr).decode().strip().splitlines()[-1]) if r.returncode else ""))
            return new[0] if new else None

        MB = 1 << 20
        # gapA after Base: free extent [3339328 .. 5273439]; Base end+1 mod 1MiB = 1472
        x1 = add(base, "%" + BAS + "%", "%dB" % (100 * MB))                 # exact MiB
        x2 = add(x1, "%" + BAS + "%", "%dB" % (100 * MB + 4096))           # +4 KiB
        x3 = add(x2, "%" + BAS + "%", "%dB" % (100 * MB - 4096))           # -4 KiB
        x4 = add(x3, "%" + ESP + "%", "%dB" % (50 * MB))
        x5 = add(x4, "APFS", "%dB" % (60 * MB), "OpenBoot")                 # APFS container: extra entries?
        x6 = add(x5, "%" + BAS + "%", "%dB" % (7 * MB + 512 * 3))
        # a different anchor: Mid (HFS) into gapB
        y1 = add(mid, "%" + BAS + "%", "%dB" % (100 * MB))
        # too big for the extent after Mid: truncation or failure?
        pre = dump(disk)[1]
        y2 = add(y1, "%" + BAS + "%", "%dB" % (2000 * MB))
        cur = dump(disk)[1]
        print("TABLE after adds:", [(x[0], x[2][:8], x[3], x[4], x[5]) for x in cur])
        rc, o, _ = sh("diskutil", "list", "/dev/" + disk); print(o.decode())
        # GUID lookups
        for x in cur[:3] + cur[-3:]:
            d = info(x[1])
            print("A6 guid=%s -> dev=%s DiskUUID=%s Parent=%s TotalSize=%s Content=%s" % (x[1], d.get("DeviceIdentifier"), d.get("DiskUUID"), d.get("ParentWholeDisk"), d.get("TotalSize"), d.get("Content")))
        # volume UUID of the APFS container (synthesized) vs store
        rc, o, _ = sh("diskutil", "apfs", "list", "-plist")
        ap = plistlib.loads(o) if rc == 0 and o else {}
        mine = [c for c in ap.get("Containers", []) if disk in str(c.get("DesignatedPhysicalStore", ""))]
        for c in mine:
            print("A5 container ref=%s store=%s volumes=%d" % (c.get("ContainerReference"), c.get("DesignatedPhysicalStore"), len(c.get("Volumes", []))))
        # resizeContainer by slice
        pre = dump(disk)[1]
        s = slice_of(disk, base[1])[0]
        r = run_w(disk, "diskutil", "apfs", "resizeContainer", s, "1073741824B")
        post = dump(disk)[1]
        ch = [(x, y) for x in pre for y in post if x[1] == y[1] and x[1:] != y[1:]]
        print("A8 rc=%d changed=%s added=%d lenB=%s" % (r.returncode, [(a[4], b[4]) for a, b in ch], len(post) - len(pre), [(b[4] - b[3] + 1) * bs for a, b in ch]))
        # newfs_msdos on a planned ESP (x4)
        pre = dump(disk)[1]
        s = slice_of(disk, x4[1])[0]
        run_w(disk, "diskutil", "unmount", s)
        r = run_w(disk, "newfs_msdos", "-F", "32", "-v", "EFI", "/dev/r" + s)
        print("A9 newfs rc=%d %s" % (r.returncode, (r.stdout + r.stderr).decode().strip().splitlines()[-2:]))
        r2 = run_w(disk, "fsck_msdos", "-n", "/dev/r" + s)
        print("A9 fsck rc=%d table_unchanged=%s" % (r2.returncode, key(dump(disk)[1]) == key(pre)))
        # eraseVolume free free on x3
        pre = dump(disk)[1]
        s = slice_of(disk, x3[1])[0]
        r = run_w(disk, "diskutil", "eraseVolume", "free", "free", s)
        post = dump(disk)[1]
        print("A10 rc=%d gone=%s others_identical=%s" % (r.returncode, [x[1] for x in pre if x[1:] not in key(post)],
              all(x[1:] in key(post) for x in pre if x[1] != x3[1])))
        # deleteContainer: the container made in x5
        pre = dump(disk)[1]
        rc, o, _ = sh("diskutil", "apfs", "list", "-plist")
        cs = [c for c in plistlib.loads(o).get("Containers", []) if slice_of(disk, x5[1])[0] == str(c.get("DesignatedPhysicalStore"))]
        print("A11 containers on x5:", [(c.get("ContainerReference"), c.get("DesignatedPhysicalStore")) for c in cs])
        if cs:
            r = run_w(disk, "diskutil", "apfs", "deleteContainer", cs[0]["ContainerReference"], allow=(cs[0]["ContainerReference"],))
            post = dump(disk)[1]
            print("A11 rc=%d out=%s" % (r.returncode, (r.stdout + r.stderr).decode().strip().splitlines()[-1:]))
            print("A11 before:", [x[1:] for x in pre if x[1] == x5[1]], "after:", [x[1:] for x in post if x[3] == x5[3]], "count", len(pre), len(post))
        # ---- placement matrix: every anchor ends unaligned, each followed by a 300M free gap
        sh("hdiutil", "detach", "/dev/" + disk, "-force")
        os.remove(img)
        rc, o, e = sh("hdiutil", "create", "-size", "8g", "-layout", "NONE", "-type", "SPARSE", img)
        rc, o, e = sh("hdiutil", "attach", "-nomount", "-noverify", img)
        disk = o.decode().split()[0].replace("/dev/", "")
        require_image("/dev/" + disk)
        spec = []
        for i in range(8):
            spec += ["APFS", "a%d" % i, "400M", "Free Space", "g%d" % i, "300M"]
        spec[-3:] = ["APFS", "z", "R"]
        r = run_w(disk, "diskutil", "partitionDisk", "/dev/" + disk, "GPT", *spec)
        print("MATRIX partitionDisk rc=%d %s" % (r.returncode, (r.stdout + r.stderr).decode().strip()[-300:]))
        T = dump(disk)[1]
        anchors = [x for x in T if x[2] == APFS]
        print('MATRIX anchors', [(x[3], x[4]) for x in T])
        MSR = "E3C9E316-0B5C-4DB8-817D-F92DF00215AE"; WRE = "DE94BBA4-06D1-4D40-A16A-BFD50179D6AC"
        cases = [("ESP 100MiB", "%" + ESP + "%", 100 * MB),
                 ("ESP 100003840", "%" + ESP + "%", 100003840),
                 ("MSR 16MiB", "%" + MSR + "%", 16 * MB),
                 ("WinRE 100MiB", "%" + WRE + "%", 100 * MB),
                 ("Basic 128MiB", "%" + BAS + "%", 128 * MB),
                 ("APFS 128MiB", "APFS", 128 * MB)]
        for (label, t, n), a in zip(cases, anchors):
            print("CASE", label)
            add(a, t, "%dB" % n, "OpenBoot" if t == "APFS" else "%noformat%")
        a = anchors[6]
        first = -(-(a[4] + 1) // MIB) * MIB
        want = 128 * MB
        n = want + (first - (a[4] + 1)) * bs
        print("CASE Basic slack-size want first=%d len=%d send=%d" % (first, want // bs, n))
        add(a, "%" + BAS + "%", "%dB" % n)
        a = anchors[7]
        print("CASE Basic 4097 bytes over MiB")
        add(a, "%" + BAS + "%", "%dB" % (64 * MB + 4096))
    finally:
        if disk:
            require_image("/dev/" + disk)
            sh("hdiutil", "detach", "/dev/" + disk, "-force")
        shutil.rmtree(w, ignore_errors=True)

main()

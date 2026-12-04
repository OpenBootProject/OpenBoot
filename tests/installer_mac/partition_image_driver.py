#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Runs the REAL stage 1 code (plan, predict gate, persist, apply with real diskutil, recheck, the resize, the stub volumes, the
ESP content, step 2 staging) and `remove --stub-only` on a DISK IMAGE. Every disk-writing command is checked first: its target must be a slice, container or disk of the
test image (diskutil: Virtual, Disk Image), otherwise the driver aborts. Needs OB_TEST_IMAGE=1 (512-byte LBAs: hdiutil
cannot make 4096-byte images). Python 3.9 compatible. Usage: partition_image_driver.py <repo-root>"""
import contextlib
import hashlib
import os
import plistlib
import re
import shutil
import subprocess
import sys
import tempfile

ROOT = sys.argv[1]
os.environ["OB_TEST_IMAGE"] = "1"
for sub in ("tools/obinstall/src", "tools/slot"):
    sys.path.insert(0, os.path.join(ROOT, sub))
import accept  # noqa: E402
import gptread  # noqa: E402
import hooks  # noqa: E402
import resize  # noqa: E402
import step2gen  # noqa: E402
import stub  # noqa: E402
import winprep  # noqa: E402
import partition  # noqa: E402
import remove  # noqa: E402
import stage1  # noqa: E402
import state  # noqa: E402

MB = 1 << 20
FAILS = []


def check(cond, msg):
    print(("ok   " if cond else "FAIL ") + msg)
    if not cond:
        FAILS.append(msg)


def sh(*a):
    r = subprocess.run(list(a), capture_output=True)
    return r.returncode, r.stdout, r.stderr


def info(tok):
    rc, o, _ = sh("diskutil", "info", "-plist", tok)
    return plistlib.loads(o) if rc == 0 and o else {}


def is_image_disk(whole):
    d = info(whole)
    return d.get("VirtualOrPhysical") == "Virtual" and d.get("BusProtocol") == "Disk Image"


def on_image(tok, disk):
    """True when `tok` (slice, container reference, disk, /dev/ or /dev/r form) belongs to the test image `disk`."""
    t = re.sub(r"^/dev/r?", "", str(tok))
    d = info(t)
    if not d:
        return False
    if is_image_disk(disk) is False:
        return False
    stores = d.get("APFSPhysicalStores") or []
    if stores:  # a synthesized container: its physical stores must be slices of the image
        return all(info(x["APFSPhysicalStore"]).get("ParentWholeDisk") == disk for x in stores)
    return d.get("ParentWholeDisk", d.get("DeviceIdentifier")) == disk


def mount_of(path):
    """The mount point that holds `path` (diskutil answers for mount points, not for files)."""
    p = os.path.realpath(path)
    while not os.path.ismount(p):
        p = os.path.dirname(p)
    return p


class Guard:
    """Runner for the code under test: lets reads through, refuses any write whose target is not on the image."""

    def __init__(self, disk):
        self.disk = disk
        self.writes = []

    def __call__(self, argv, **kw):
        a = list(argv)
        tok = None
        if a[:2] == ["diskutil", "addPartition"]:
            tok = a[2]
        elif a[:3] == ["diskutil", "apfs", "resizeContainer"] and a[4:5] == ["limits"]:
            tok = None  # read only
        elif a[:3] == ["diskutil", "apfs", "resizeContainer"] or a[:3] == ["diskutil", "apfs", "deleteContainer"]:
            tok = a[3]
        elif a[:3] in (["diskutil", "apfs", "addVolume"], ["diskutil", "apfs", "changeVolumeRole"]):
            tok = a[3]
        elif a[:2] == ["diskutil", "rename"]:
            tok = a[2]
        elif a[:2] == ["diskutil", "mount"]:
            tok = a[-1]
        elif a[:2] == ["diskutil", "unmount"]:
            tok = a[2]
        elif a[0] == "chflags":
            # `schg` needs root; the test runs as a normal user, so the user flag stands in for it, on a path of the image only
            if not on_image(mount_of(a[-1]), self.disk):
                sys.exit("REFUSED: chflags target %s is not on the test disk image" % a[-1])
            self.writes.append(a)
            return subprocess.run(["chflags", "uchg" if a[1] == "schg" else a[1], a[-1]], **kw)
        elif a[:2] == ["diskutil", "eraseVolume"]:
            tok = a[4]
        elif a[0] == "newfs_msdos":
            tok = a[-1]
        elif a[:2] == ["bless", "--getBoot"]:
            pass  # read only
        elif a[0] in ("bless", "nvram", "rm", "bputil", "kmutil"):
            sys.exit("REFUSED: the image driver never runs %s" % a[0])
        elif a[0] == "diskutil" and a[1] not in ("info", "list", "apfs") or a[:2] == ["diskutil", "apfs"] and a[2] not in ("list", "resizeContainer"):
            sys.exit("REFUSED: unexpected diskutil verb %s" % a[1])
        if tok is not None:
            if not on_image(tok, self.disk):
                sys.exit("REFUSED: %s is not on the test disk image %s" % (tok, self.disk))
            self.writes.append(a)
        return subprocess.run(a, **kw)


@contextlib.contextmanager
def image(layout):
    w = tempfile.mkdtemp(prefix="obpart.")
    disk = None
    try:
        img = os.path.join(w, "t.sparseimage")
        rc, o, e = sh("hdiutil", "create", "-size", "8g", "-layout", "NONE", "-type", "SPARSE", img)
        assert rc == 0, e
        rc, o, e = sh("hdiutil", "attach", "-nomount", "-noverify", img)
        assert rc == 0, e
        disk = o.decode().split()[0].replace("/dev/", "")
        d = info(disk)
        assert d.get("VirtualOrPhysical") == "Virtual" and d.get("BusProtocol") == "Disk Image", "not an image"
        assert d.get("DeviceBlockSize") == 512
        rc, o, e = sh("diskutil", "partitionDisk", "/dev/" + disk, "GPT", *layout)
        assert rc == 0, e
        yield disk, w
    finally:
        if disk and info(disk).get("BusProtocol") == "Disk Image":
            sh("hdiutil", "detach", "/dev/" + disk, "-force")
        shutil.rmtree(w, ignore_errors=True)


def table(disk):
    g = accept.read_gpt(subprocess.run, disk)
    return g, {e.unique.hex(): e.raw.hex() for e in g.entries}


def ask_yes(prompt):
    return "remove"


# two gaps, the owner's shape: Apple ESP + container, a free gap, an HFS "middle" partition, a second gap, a tail container
TWO_GAPS = ["APFS", "Base", "1500M", "Free Space", "gapA", "1200M", "JHFS+", "Mid", "300M", "Free Space", "gapB", "800M",
            "APFS", "Tail", "R"]


def run_stage1(disk, w, opts, slots=()):
    g = Guard(disk)
    path = os.path.join(w, "state.json")
    env = stage1.Env(lambda: accept.read_gpt(subprocess.run, disk), lambda: list(slots), None, None, disk, predict=False)
    out = []
    rc = stage1.run_partition(g, env, path, opts, out.append)
    for o in out:
        print("   |", o)
    return rc, g, path


def scenario_cycle():
    print("== A: plan -> apply -> recheck -> remove --stub-only on an image with two gaps")
    with image(TWO_GAPS) as (disk, w):
        g0, t0 = table(disk)
        rc, guard, path = run_stage1(disk, w, {"stub_bytes": 500 * MB, "esp_bytes": 300 * MB, "stub_only": True, "no_log": True})
        check(rc == 0, "stage 1 returned 0")
        st = state.load(path)["partition"]
        check(st["status"] == "complete" and sorted(st["created"]) == ["esp", "stub"], "state records stub and ESP")
        g1, t1 = table(disk)
        pp = partition.PartPlan.from_dict(st["plan"])
        for p in pp.parts:
            e = [x for x in g1.entries if x.first == p.first and x.last == p.last and x.type_guid == p.type_guid]
            check(len(e) == 1, "%s is at the planned LBAs %d-%d" % (p.name, p.first, p.last))
        check(all(t1.get(k) == v for k, v in t0.items()), "every entry that was there before is byte-identical")
        check(len(t1) == len(t0) + 2, "exactly two new entries")
        rc2, out = None, []
        raw_reader = lambda: accept.read_gpt(subprocess.run, disk)  # noqa: E731
        inst = remove.install_record(state.load(path))
        rc2 = remove.run_remove(Guard(disk), ask_yes, out.append, inst, stub_only=True, predict=lambda: "window",
                                raw_reader=raw_reader, disk=disk)
        for o in out:
            print("   |", o)
        check(rc2 == 0, "remove --stub-only returned 0")
        g2, t2 = table(disk)
        check(t2 == t0, "the table is back to the entries it had before (byte-identical by GUID)")
        # second stage 1 run on the completed state: nothing happens
        rc3, g3, _ = run_stage1(disk, w, {"stub_bytes": 500 * MB, "esp_bytes": 300 * MB, "stub_only": True, "no_log": True})
        check(rc3 == 0 and not g3.writes, "a completed state is not partitioned again")


def scenario_resize():
    print("== B: resizeContainer of the first container, then stub + ESP + Windows area, then rollback")
    with image(TWO_GAPS) as (disk, w):
        g0, t0 = table(disk)
        cont = [e for e in g0.entries if e.type_guid == partition.tguid(partition.APFS_T)][0]
        opts = {"stub_bytes": 400 * MB, "esp_bytes": 300 * MB, "basic_bytes": 600 * MB, "msr_bytes": 16 * MB,
                "winre_bytes": 300 * MB, "no_log": False,
                "resize": {"container_guid": cont.unique.hex(), "new_bytes": 1024 * MB, "min_bytes": 400 * MB}}
        rc, guard, path = run_stage1(disk, w, opts)
        check(rc == 0, "stage 1 with resize returned 0")
        g1, t1 = table(disk)
        changed = [k for k in t0 if t1.get(k) != t0[k]]
        check(changed == [cont.unique.hex()], "only the resized container's entry changed")
        e1 = g1.by_unique(cont.unique)
        check((e1.last - e1.first + 1) * 512 == 1024 * MB, "the container is exactly 1 GiB")
        check(guard.writes[0][:3] == ["diskutil", "apfs", "resizeContainer"], "resize ran first")
        st = state.load(path)["partition"]
        check(len(st["created"]) >= 5, "all created partitions recorded (%d)" % len(st["created"]))


def scenario_interrupt_resume():
    print("== C: kill after the first command, resume from the stored plan")
    with image(TWO_GAPS) as (disk, w):
        g0, t0 = table(disk)
        path = os.path.join(w, "state.json")
        guard = Guard(disk)
        n = []

        def run(argv, **kw):
            r = guard(argv, **kw)
            if list(argv[:2]) == ["diskutil", "addPartition"]:
                n.append(1)
                if len(n) == 1:
                    raise KeyboardInterrupt("simulated crash right after the first write")
            return r
        env = stage1.Env(lambda: accept.read_gpt(subprocess.run, disk), lambda: [], None, None, disk, predict=False)
        opts = {"stub_bytes": 500 * MB, "esp_bytes": 300 * MB, "stub_only": True, "no_log": True}
        out = []
        try:
            stage1.run_partition(run, env, path, opts, out.append)
        except KeyboardInterrupt:
            pass
        st = state.load(path)["partition"]
        check(st["status"] in ("applying",) and list(st["created"]) in (["stub"], []), "state after the crash: plan stored, stub %s" % list(st["created"]))
        rc = stage1.run_partition(Guard(disk), env, path, dict(opts, stub_bytes=200 * MB), out.append)
        check(rc == 0, "resume finished")
        g1, t1 = table(disk)
        check(len(t1) == len(t0) + 2, "exactly two new entries after the resume (nothing added twice)")
        st = state.load(path)["partition"]
        check(sorted(st["created"]) == ["esp", "stub"], "both recorded")
        out = []
        rc = remove.run_remove(Guard(disk), ask_yes, out.append, remove.install_record(state.load(path)), stub_only=True,
                               predict=lambda: "window", raw_reader=lambda: accept.read_gpt(subprocess.run, disk), disk=disk)
        check(rc == 0 and table(disk)[1] == t0, "rollback returns the image to its original entries")


def scenario_protected_tail():
    print("== D (F1 regression): another install's area extends 1 GiB past its last entry; nothing may be written into it")
    with image(TWO_GAPS) as (disk, w):
        g0, t0 = table(disk)
        mid = [e for e in g0.entries if e.type_guid == bytes.fromhex("005346480000aa11aa1100306543ecac")][0]
        slot = dict(area_first=mid.first, area_last=mid.last + (1024 * MB) // 512, log_first=None, log_last=None)
        rc, guard, path = run_stage1(disk, w, {"stub_bytes": 500 * MB, "esp_bytes": 300 * MB, "stub_only": True, "no_log": True},
                                     slots=[("other", slot)])
        g1, t1 = table(disk)
        for e in g1.entries:
            if e.unique.hex() not in t0:
                check(not (slot["area_first"] <= e.first <= slot["area_last"] or slot["area_first"] <= e.last <= slot["area_last"]),
                      "new entry %d-%d is outside the other install's area" % (e.first, e.last))
        check(rc in (0, 2), "stage 1 either refused or completed (rc %d)" % rc)


def guarded_fsctl(disk):
    """The VolBootable call of MacOps, allowed only on a path of the test image."""
    import ctypes

    def call(path, val):
        if not on_image(mount_of(path), disk):
            sys.exit("REFUSED: fsctl target %s is not on the test disk image" % path)
        lib = ctypes.CDLL("libSystem.B.dylib", use_errno=True)
        fn = lib.fsctl
        fn.restype = ctypes.c_int
        fn.argtypes = (ctypes.c_char_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_int), ctypes.c_uint)
        v = ctypes.c_int(val)
        if fn(os.fsencode(path), stub.MacOps.APFSIOC_VOL_BOOTABLE, ctypes.byref(v), 0) == -1:
            if ctypes.get_errno() == 1 and os.geteuid() != 0:  # EPERM: the flag needs root; this test runs as a normal user
                print("SKIP VolBootable fsctl: needs root (EPERM as uid %d); the call itself is made on a path of the image" % os.geteuid())
                return None
            raise stub.StubError("VolBootable fsctl failed, errno %d" % ctypes.get_errno())
        back = ctypes.c_int(0)
        fn(os.fsencode(path), stub.MacOps.APFSIOC_VOL_BOOTABLE, ctypes.byref(back), 0)
        return back.value
    return call


def scenario_full_stage1():
    print("== E: the whole of stage 1 on an image: resize, partitions, stub volumes, sealed object, ESP, step 2, then rollback")
    import getpass
    import hashlib
    from types import SimpleNamespace
    with image(TWO_GAPS) as (disk, w):
        g0, t0 = table(disk)
        guard = Guard(disk)
        user = getpass.getuser()
        # inputs (synthetic): bundle with a BaseSystem member, admin info, a release object, firmware bytes
        bundle = os.path.join(w, "bundle")
        os.makedirs(os.path.join(bundle, "BaseSystem"))
        with open(os.path.join(bundle, "BaseSystem", "arm64eBaseSystem.dmg"), "wb") as f:
            f.write(b"base system " * 100)
        with open(os.path.join(bundle, "stub-bundle.json"), "w") as f:
            f.write('{"build": "TESTBUILD", "version": "26.3", "members": {"BaseSystem/arm64eBaseSystem.dmg": "x"}}')
        obj = bytearray(step2gen.KC_SIZE)
        obj[step2gen.PKG_OFF:step2gen.PKG_OFF + 8] = b"OBFDPKG1"
        n1 = b"synthetic n1 " * 50

        def sealer(prep, gpt, vgid, area, log, esp):
            sealed = bytearray(prep.obj)
            sealed[accept.OBJECT_SLOT_OFF:accept.OBJECT_SLOT_OFF + 8] = b"OBSLOT01"  # the slot logic is host-tested at 4096 bytes/LBA
            sealed = bytes(sealed)
            return sealed, dict(install_id8="a1b2c3d4", md5=hashlib.md5(sealed).hexdigest(), sha256=hashlib.sha256(sealed).hexdigest(),
                                window_line="window=synthetic", n1_sha256=hashlib.sha256(prep.n1).hexdigest(), mode=1, vgid=vgid)
        st_path = os.path.join(w, "state.json")
        other = SimpleNamespace(vgid="EEEEEEEE-0000-0000-0000-0000000000AA", coih=True)  # keeps nvram out of the test
        ctx = hooks.Ctx(run=guard, state_path=st_path, out=print, disk=disk, board="tboard", work_dir=os.path.join(w, "work"),
                        groups=[other], ops=stub.MacOps(guard, fsctl=guarded_fsctl(disk)), esp_ops=winprep.DiskutilOps(guard), sealer=sealer,
                        repair_dir=None, read_gpt=lambda: accept.read_gpt(subprocess.run, disk))
        ctx.prepared = hooks.Prepared(bytes(obj), b"synthetic tp", n1, bundle, "TESTBUILD", "26.3",
                                      stub.AdminInfo(user, plistlib.dumps({user: {"UserName": user}})), "synthetic-keyset", {}, b"")
        # the shrink request through the real `limits` of diskutil
        conts = diskutil_mod.parse_containers(sh("diskutil", "apfs", "list", "-plist")[1])
        base = [c for c in conts if c.store and info(c.store).get("ParentWholeDisk") == disk][0]
        grp = SimpleNamespace(vgid="AAAAAAAA-0000-0000-0000-0000000000BB", container=base.ref)
        rz = resize.request(subprocess.run, conts, grp.vgid, "min", [grp], "MinimumSizeNoGuard")
        check(rz["new_bytes"] <= rz["cur_bytes"] and rz["min_bytes"] > 0, "limits read: min %d, current %d" % (rz["min_bytes"], rz["cur_bytes"]))
        want = ((rz["min_bytes"] // MB) + 100) * MB
        rz = resize.request(subprocess.run, conts, grp.vgid, "%dB" % want, [grp], "MinimumSizeNoGuard")
        # a container holds one volume per 512 MiB: 4 volumes (D/S/B/R) need >= 2048 MiB (the real stub is 2.5 GB)
        opts = {"stub_bytes": 2200 * MB, "esp_bytes": 300 * MB, "stub_only": True, "no_log": True, "resize": {k: rz[k] for k in ("container_guid", "new_bytes", "min_bytes")}}
        env = stage1.Env(ctx.read_gpt, lambda: [], None, None, disk, predict=False)
        out = []
        rc = stage1.run_partition(guard, env, st_path, opts, out.append)
        check(rc == 0, "partitioning with the shrink returned 0 (%s)" % (out[-1] if out else ""))
        h = hooks.make_hooks(ctx)
        s = h["ob:build-stub"](None)
        check(bool(s.vgid), "stub built, VGID %s" % s.vgid)
        stub_guid = hooks._created_guid(state.load(st_path)["partition"], "stub")
        cref = hooks.container_of_store(guard, disk, stub_guid)
        vols = ctx.ops.container_volumes(cref)
        roles = sorted(r for v in vols for r in v.get("Roles", []))
        check(roles == ["Data", "Preboot", "Recovery", "System"] and len(vols) == 4, "four volumes D/S/B/R, none left over: %s" % roles)
        sysdev, datadev = hooks.find_stub_volumes(guard, s.vgid, cref)
        check(bool(sysdev and datadev), "System and Data volumes found by VGID alone (%s, %s)" % (sysdev, datadev))
        s2 = h["ob:build-stub"](None)
        check(s2.vgid == s.vgid and len(ctx.ops.container_volumes(cref)) == 4, "a second run resumes and builds nothing new")
        h["ob:fill-slot"](None)
        h["ob:winprep"](None)
        h["ob:write-step2"](None)
        sysmp = ctx.ops.volume(sysdev).path
        obj_path = os.path.join(sysmp, "OpenBoot", step2gen.OBJ)
        md5, _ = step2gen.check_object(obj_path)
        stt = state.load(st_path)
        check(md5 == stt["object_md5"], "sealed object staged on the System volume, md5 %s" % md5)
        check(os.path.isfile(os.path.join(sysmp, "Finish Installation.app", "Contents", "Resources", "step2.sh")), "step2.sh written")
        check(os.path.isfile(os.path.join(sysmp, ".IAPhysicalMedia")), ".IAPhysicalMedia written")
        check(all(stt.get(k) for k in state.STAGES), "every stage recorded in the state")
        esp_guid = hooks._created_guid(stt["partition"], "esp")
        mp = winprep.DiskutilOps(guard)
        m = mp.mount(hooks.devmap.resolve(esp_guid, guard, disk))
        try:
            fw = os.listdir(os.path.join(m, "EFI", "OpenBoot", "fw"))
            check(fw == ["n1-%s.bin" % hashlib.sha256(n1).hexdigest()[:16]], "ESP fw dir: %s" % fw)
            check("seal.json" in os.listdir(os.path.join(m, "EFI", "OpenBoot", "install")), "seal.json on the ESP")
        finally:
            mp.unmount(m)
        out = []
        rc2 = remove.run_remove(guard, ask_yes, out.append, remove.install_record(stt), stub_only=True, predict=lambda: "window",
                                raw_reader=lambda: accept.read_gpt(subprocess.run, disk), disk=disk)
        for o in out:
            print("   |", o)
        check(rc2 == 0, "remove --stub-only returned 0")


import diskutil as diskutil_mod  # noqa: E402


for f in (scenario_cycle, scenario_resize, scenario_interrupt_resume, scenario_protected_tail, scenario_full_stage1):
    f()
print("RESULT: %s" % ("PASS" if not FAILS else "FAIL (%d)" % len(FAILS)))
sys.exit(1 if FAILS else 0)

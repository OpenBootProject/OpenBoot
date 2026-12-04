#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Runs the REAL adopt stage 1 (partition plan for the stub alone, real diskutil, the stub volumes, the slot rebind, the read-only ESP
check, the H5-shaped rollback object, step 2 staging) and then `remove --stub-only` on a DISK IMAGE that holds a fake legacy install
(an Apple container, a gap, a Windows area with a real FAT ESP, a log, a second gap). The table must come back byte-identical.
Every disk-writing command is checked first: its target must be on the test image (imgtools.Guard). 512-byte LBAs (OB_TEST_IMAGE=1);
the derive model refuses them, so the seal's window verdict is the one stand-in (see `with_window_stub`); the slot logic itself is
host-tested at 4096 bytes. No NVRAM, bless or bputil is ever run. Python 3.9 compatible. Usage: adopt_image_driver.py <repo-root>"""
import contextlib
import getpass
import hashlib
import os
import plistlib
import subprocess
import sys
import uuid
from types import SimpleNamespace

ROOT = sys.argv[1]
os.environ["OB_TEST_IMAGE"] = "1"
for sub in ("tools/obinstall/src", "tools/slot", "tools"):
    sys.path.insert(0, os.path.join(ROOT, sub))
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
from imgtools import Guard, guarded_fsctl, image, info, make_bundle, table, CHIP_ID, BOARD_ID  # noqa: E402
import accept  # noqa: E402
import devmap  # noqa: E402
import fwrefresh  # noqa: E402
import hooks  # noqa: E402
import obslot  # noqa: E402
import osenum  # noqa: E402
import partition  # noqa: E402
import planner  # noqa: E402
import remove  # noqa: E402
import seal  # noqa: E402
import stage1  # noqa: E402
import state  # noqa: E402
import step2gen  # noqa: E402
import stub  # noqa: E402
import winprep  # noqa: E402

MB = 1 << 20
FAILS = []
VGL = "2F853319-3E0B-43BA-9252-AF2200000001"  # synthetic legacy group
OLD_ID = b"\x77" * 16
TP = b"synthetic trackpad blob" * 7
N1 = b"synthetic n1 firmware" * 5
COIH = "1a2b3c4d5e"
KCSUB = os.path.join("boot", "h", "System", "Library", "Caches", "com.apple.kernelcaches")
HFS_T = bytes.fromhex("005346480000aa11aa1100306543ecac")  # Apple HFS+, the "Mid" anchor

# Base container, gap A (the stub goes here), an anchor, then the Windows area and the log are added behind the anchor with
# diskutil (the same carving rule the installer relies on), a small gap B and a tail container
LAYOUT = ["APFS", "Base", "1000M", "Free Space", "gapA", "2600M", "JHFS+", "Mid", "20M", "Free Space", "gapB", "1000M", "APFS", "Tail", "R"]
# diskutil on macOS 26.5 silently adds no MSR entry right behind an ESP (rc 0), so the area is ESP, Basic, MSR, WinRE
AREA_PARTS = [("esp", partition.ESP_T, "100m"), ("basic", partition.BASIC_T, "300m"), ("msr", partition.MSR_T, "16m"),
              ("winre", partition.WINRE_T, "100m")]


def check(cond, msg):
    print(("ok   " if cond else "FAIL ") + msg)
    if not cond:
        FAILS.append(msg)


def ask_yes(prompt):
    return "remove"


@contextlib.contextmanager
def with_window_stub():
    """The derive model (seal.verdict, window_line) knows 4096-byte disks only; for the 512-byte image the window is the slot's own."""
    v, w = seal.verdict, seal.window_line
    seal.verdict = lambda slot, gpt: "window"
    seal.window_line = lambda slot, gpt: "window=%d-%d+%d-%d" % (slot["area_first"], slot["area_last"], slot["log_first"], slot["log_last"])
    try:
        yield
    finally:
        seal.verdict, seal.window_line = v, w


class RecOps(winprep.DiskutilOps):
    """DiskutilOps that records what was mounted: (GPT unique GUID of the slice, read-only?)."""

    def __init__(self, run):
        super().__init__(run)
        self.mounts = []

    def mount(self, dev, readonly=False):
        self.mounts.append((info(dev).get("DiskUUID", "").upper(), bool(readonly)))
        return super().mount(dev, readonly)


def raw_md5(disk, first_blocks=None, tail_blocks=None, dev=None):
    """md5 of the head and the tail of the raw device (the GPT copies), or of a whole raw slice."""
    if dev:
        r = subprocess.run(["dd", "if=/dev/r" + dev, "bs=65536"], capture_output=True)
        return hashlib.md5(r.stdout).hexdigest()
    size = int(info(disk)["TotalSize"])
    nsze = size // 512
    h = subprocess.run(["dd", "if=/dev/r" + disk, "bs=512", "count=%d" % first_blocks], capture_output=True).stdout
    t = subprocess.run(["dd", "if=/dev/r" + disk, "bs=512", "skip=%d" % (nsze - tail_blocks), "count=%d" % tail_blocks],
                       capture_output=True).stdout
    return hashlib.md5(h).hexdigest(), hashlib.md5(t).hexdigest()


def build_area(disk, guard):
    """ESP, MSR, Basic, WinRE and a log behind the 'Mid' anchor, made by diskutil like the real ones; returns {name: Entry}."""
    g, _ = table(disk)
    prev = [e for e in g.entries if e.type_guid == HFS_T][0]
    out = {}
    seen = {e.unique for e in g.entries}
    for name, tp, size in AREA_PARTS + [("log", partition.BASIC_T, "8m")]:
        dev = devmap.resolve(prev.unique, subprocess.run, disk)
        r = guard(["diskutil", "addPartition", dev, "%" + tp + "%", "%noformat%", size], capture_output=True)
        assert r.returncode == 0, (name, dev, r.stdout, r.stderr)
        g, _ = table(disk)
        new = [e for e in g.entries if e.unique not in seen]
        if len(new) != 1:
            print(name, dev, r.stdout.decode(), r.stderr.decode(), [(e.first, e.last, e.type_guid.hex()) for e in g.entries])
        assert len(new) == 1, "addPartition of %s made %d entries" % (name, len(new))
        seen.add(new[0].unique)
        out[name] = prev = new[0]
    return out


def make_esp(disk, guard, esp):
    """FAT32 on the ESP slice with the digest-named N1 file the slot will pin (written the way another install would have)."""
    dev = devmap.resolve(esp.unique, subprocess.run, disk)
    r = guard(["newfs_msdos", "-F", "32", "-v", "EFI", "/dev/r" + dev], capture_output=True)
    assert r.returncode == 0, r.stderr
    ops = winprep.DiskutilOps(guard)
    mp = ops.mount(dev)
    try:
        d = os.path.join(mp, "EFI", "OpenBoot", "fw")
        os.makedirs(d)
        with open(os.path.join(d, fwrefresh.name_for(hashlib.sha256(N1).hexdigest())), "wb") as f:
            f.write(N1)
        with open(os.path.join(mp, "EFI", "marker.txt"), "wb") as f:
            f.write(b"synthetic windows ESP\n")
    finally:
        ops.unmount(mp)
    return dev


def slot_fields(g, ents):
    area = (ents["esp"].first, ents["winre"].last)
    lg = ents["log"]
    apple = [e.raw for e in sorted(g.entries, key=lambda e: e.index) if (e.last < area[0] or e.first > area[1]) and e.unique != lg.unique]
    return dict(version=1, mode=2, install_id=OLD_ID, vgid=uuid.UUID(VGL).bytes_le, disk_guid=g.disk_guid, nsze=g.nsze, lba_bytes=4096,  # the slot model knows 4096 only; the image is 512
                nguid=bytes(16), eui64=bytes(8), area_first=area[0], area_last=area[1], apple_entries=apple, log_guid=lg.unique,
                log_first=lg.first, log_last=lg.last, tp=TP, sealed_by="synthetic 1")


def object_bytes(slot_raw):
    """A layout-3 object with a well-formed package whose slot region holds `slot_raw` (zeros for a release object)."""
    ob = hooks._obpack()
    hdr = ob.build_hdr(0, 0, "synthetic", "", ob.KC_OBJECT_SIZE)
    region = slot_raw.ljust(ob.SLOT_SIZE, b"\0")
    pkg = hdr + region + bytes(ob.FD_SIZE)
    return bytes(ob.KC_PAYLOAD_OFF) + pkg + bytes(ob.KC_OBJECT_SIZE - ob.KC_PAYLOAD_OFF - len(pkg))


def zeroed(raw):
    off = accept.OBJECT_SLOT_OFF
    return raw[:off] + bytes(obslot.REGION_SIZE) + raw[off + obslot.REGION_SIZE:]


def scenario_adopt():
    print("== A: adopt stage 1 on an image with a fake legacy install, then remove --stub-only")
    with image(LAYOUT) as (disk, w):
        guard = Guard(disk)
        ents = build_area(disk, guard)
        esp_dev = make_esp(disk, guard, ents["esp"])
        g0, t0 = table(disk)
        n_setup = len(guard.writes)
        base = [e for e in g0.entries if e.type_guid == partition.tguid(partition.APFS_T)][0]
        esp_md5 = raw_md5(disk, dev=esp_dev)
        gpt_md5 = raw_md5(disk, 34, 33)
        # the fake legacy install: slot sealed from the image's own table, an installed object in a fake Preboot
        sf = slot_fields(g0, ents)
        slot_raw = obslot.pack(sf)
        pre = os.path.join(w, "preboot")
        kcdir = os.path.join(pre, VGL, KCSUB)
        os.makedirs(kcdir)
        with open(os.path.join(kcdir, "kernelcache.custom." + COIH.upper()), "wb") as f:
            f.write(bytes(accept.OBJECT_SLOT_OFF) + slot_raw + bytes(4096))
        legacy = osenum.Group(vgid=VGL, container="disk99", roles=("System",), label="legacy", coih=True, paired=False, permissive=True,
                              legacy=False, coih_words=(COIH,))
        # release object, the H5-shaped rollback object (an older slot-capable object) and its manifest entry
        main_obj = object_bytes(b"")
        rb_raw = object_bytes(obslot.pack(dict(sf, install_id=b"\x55" * 16)))
        manifest = {"rollback_objects": [{"md5": hashlib.md5(zeroed(rb_raw)).hexdigest(), "slot_versions": [1]}]}
        rollback = hooks.check_rollback_object(rb_raw, manifest)
        bundle = make_bundle(os.path.join(w, "bundle"))
        user = getpass.getuser()
        st_path = os.path.join(w, "state.json")
        copies = os.path.join(w, "copies")
        out = []
        ctx = hooks.Ctx(run=guard, state_path=st_path, out=lambda t: (out.append(t), print("   |", t)), disk=disk, board="tboard",
                        si=SimpleNamespace(chip_id=CHIP_ID, board_id=BOARD_ID), work_dir=os.path.join(w, "work"), groups=[legacy],
                        ops=stub.MacOps(guard, fsctl=guarded_fsctl(disk)), esp_ops=RecOps(guard), repair_dir=None,
                        read_gpt=lambda: accept.read_gpt(subprocess.run, disk), adopt=VGL, copies_dir=copies,
                        preboot_for=lambda g: contextlib.nullcontext(pre))
        src, src_raw = hooks.adopt_source(ctx)
        check(src["install_id"] == OLD_ID and src_raw == slot_raw, "the adopt source slot is read from the fake Preboot by its coih")
        ctx.prepared = hooks.Prepared(main_obj, TP, N1, bundle, "TB1", "26.3",
                                      stub.AdminInfo(user, plistlib.dumps({user: {"UserName": user}})), "synthetic-keyset", manifest, b"",
                                      src, src_raw, rollback)
        # the partitioning: the stub alone, from the real planner's options
        opts = planner.partition_opts({"stub_size": 2200 * MB, "adopt": {"area": (src["area_first"], src["area_last"]),
                                                                          "log": (src["log_first"], src["log_last"])}})
        env = stage1.Env(ctx.read_gpt, lambda: [("legacy", src)], None, None, disk, predict=False)
        pout = []
        rc = stage1.run_partition(guard, env, st_path, opts, pout.append)
        for o in pout:
            print("   |", o)
        check(rc == 0, "adopt partitioning returned 0")
        g1, t1 = table(disk)
        new = [k for k in t1 if k not in t0]
        check(len(new) == 1 and all(t1.get(k) == v for k, v in t0.items()), "exactly one new entry (the stub), every old entry byte-identical")
        e = g1.by_unique(bytes.fromhex(new[0])) if new else None
        check(e is not None and e.type_guid == partition.tguid(partition.APFS_T), "the new entry is an APFS container")
        check(e is not None and e.first == base.last + 1, "the stub sits in gap A (right behind the first container)")
        check(e is not None and e.last < ents["esp"].first, "the stub ends before the adopted area")
        pst = state.load(st_path)["partition"]
        check(list(pst["created"]) == ["stub"], "only the stub is recorded as created: %s" % list(pst["created"]))
        # the stub volumes, the rebind, the ESP check, step 2
        with with_window_stub():
            h = hooks.make_hooks(ctx)
            s = h["ob:build-stub"](None)
            check(bool(s.vgid), "stub built, VGID %s" % s.vgid)
            cref = hooks.container_of_store(guard, disk, hooks._created_guid(pst, "stub"))
            vols = ctx.ops.container_volumes(cref)
            roles = sorted(r for v in vols for r in v.get("Roles", []))
            check(roles == ["Data", "Preboot", "Recovery", "System"], "four volumes D/S/B/R in the stub container: %s" % roles)
            h["ob:fill-slot"](None)
            h["ob:winprep"](None)
            h["ob:write-step2"](None)
        st = state.load(st_path)
        inst = st["install"]
        ad = inst.get("adopted") or {}
        check(ad.get("from_vgid") == VGL and ad.get("from_install_id") == OLD_ID.hex(), "state records the adopt source")
        check(ad.get("esp_guid") == hooks.guid_text(ents["esp"].unique) and ad.get("log_guid") == hooks.guid_text(ents["log"].unique),
              "the adopted ESP and log are recorded under 'adopted'")
        check("esp_guid" not in inst and "log_guid" not in inst and inst.get("windows_guids") == [],
              "they are not recorded where `remove` deletes from")
        check(all(st.get(k) for k in state.STAGES), "every stage recorded in the state")
        sysdev, _ = hooks.find_stub_volumes(guard, s.vgid, cref)
        sysmp = ctx.ops.volume(sysdev).path
        main_p = os.path.join(sysmp, "OpenBoot", step2gen.OBJ)
        slot = accept.read_slot(main_p)
        check(accept._guid(slot["vgid"]).upper() == s.vgid.upper() and slot["install_id"] != OLD_ID and slot["version"] == 2,
              "main object: slot v2 bound to the stub's group with a new install id")
        check((slot["area_first"], slot["area_last"], slot["log_first"], slot["log_last"]) ==
              (src["area_first"], src["area_last"], src["log_first"], src["log_last"]), "main object: the adopted window and log are carried")
        check(slot["n1_sha256"] == hashlib.sha256(N1).digest() and slot["esp_guid"] == ents["esp"].unique, "main object pins the N1 on the adopted ESP")
        rb_p = os.path.join(sysmp, "OpenBoot", "rollback", step2gen.OBJ)
        rb = accept.read_slot(rb_p)
        check(rb["version"] == 1 and rb["install_id"] == slot["install_id"] and accept._guid(rb["vgid"]).upper() == s.vgid.upper(),
              "H5-shaped rollback: slot v1, the stub's group, the main object's install id")
        raw_rb = open(rb_p, "rb").read()
        ob = hooks._obpack()
        try:
            ob.check_package(raw_rb[step2gen.PKG_OFF:step2gen.PKG_OFF + ob.PKG_SIZE], None, ob.KC_OBJECT_SIZE)
            ok = True
        except ob.Refused:
            ok = False
        check(ok and zeroed(raw_rb) == zeroed(rb_raw), "rollback object: obpack verify passes, only the slot region differs from the listed object")
        s2 = open(os.path.join(sysmp, "Finish Installation.app", "Contents", "Resources", "step2.sh")).read()
        check("POLICY='-n -k'" in s2 and hashlib.md5(raw_rb).hexdigest() in s2, "step 2 bakes '-n -k' and offers the rollback object")
        for nm in ("adopt-source-slot.bin", "sealed-slot-%s.bin" % inst["install_id"][:8]):
            check(os.path.isfile(os.path.join(copies, nm)) and (os.stat(os.path.join(copies, nm)).st_mode & 0o777) == 0o600, "copy %s, mode 0600" % nm)
        check(os.stat(copies).st_mode & 0o777 == 0o700, "copies directory mode 0700")
        # the Windows side stayed as it was: not one byte of the ESP slice, the Windows entries, and nothing mounted for writing
        check(raw_md5(disk, dev=esp_dev) == esp_md5, "the adopted ESP is byte-identical (raw slice md5)")
        esp_u = hooks.guid_text(ents["esp"].unique)
        check(ctx.esp_ops.mounts == [(esp_u, True)], "the adopted ESP was mounted once, read-only, and nothing else of the area: %s" % ctx.esp_ops.mounts)
        verbs = [" ".join(a[:3]) if a[:2] == ["diskutil", "apfs"] else " ".join(a[:2]) for a in guard.writes[n_setup:]]
        check(not [v for v in verbs if v in ("diskutil eraseVolume", "diskutil apfs resizeContainer", "diskutil apfs deleteContainer") or v.startswith("newfs")],
              "stage 1 formatted, erased, resized and deleted nothing: %s" % sorted(set(verbs)))
        # remove --stub-only: the table is back to what it was before stage 1, byte for byte
        rout = []
        rc2 = remove.run_remove(guard, ask_yes, rout.append, remove.install_record(st), stub_only=True, predict=lambda: "window",
                                raw_reader=lambda: accept.read_gpt(subprocess.run, disk), disk=disk)
        for o in rout:
            print("   |", o)
        check(rc2 == 0, "remove --stub-only returned 0")
        g2, t2 = table(disk)
        check(t2 == t0, "every entry is back as it was (byte-identical by GUID, none left over)")
        check(raw_md5(disk, 34, 33) == gpt_md5, "the raw GPT head and tail are byte-identical to the state before stage 1")
        check(raw_md5(disk, dev=esp_dev) == esp_md5, "the adopted ESP is still byte-identical after the removal")
        dels = [a for a in guard.writes[n_setup:] if a[:3] == ["diskutil", "apfs", "deleteContainer"]]
        check(len(dels) <= 1, "remove deleted at most the stub container (%d deleteContainer)" % len(dels))


for f in (scenario_adopt,):
    f()
print("RESULT: %s" % ("PASS" if not FAILS else "FAIL (%d)" % len(FAILS)))
sys.exit(1 if FAILS else 0)

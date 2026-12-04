# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Step 2 generator (Task 4.11): the 1TR script of a stub install, its objects, update and rollback, and the legacy carrier kit.

Stub: `finish_app_files()` returns the files of `Finish Installation.app` (the stub builder writes them, `stub.build(finish_app=)`);
`stage_objects()` / `update()` / `rollback()` put the boot objects under `<stub System volume>/OpenBoot/`:

    OpenBoot/openboot-nobx-kc.macho            the object step 2 installs
    OpenBoot/rollback/openboot-nobx-kc.macho   the previous one (kept by every update)

The digests (size, md5, sha256) are baked into step2.sh; 1TR re-checks them (md5 -q always, sha256 when openssl is there).
Legacy: `legacy_kit()` is the old carrier kit (mkkit.py, never calls `bputil -n`), refusing any object without a filled slot.
Nothing here touches a disk other than the directory it is given. [SECURITY-CRITICAL: digest baking, object checks, atomic swaps.]
"""
import argparse
import hashlib
import os
import re
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import stub  # noqa: E402  (marker renames of the stub System volume)
KC_SIZE = 50331648
PKG_OFF = 41648128            # OBFDPKG1 header; the install slot (OBSLOT01) follows at +0x4000
OBJ = "openboot-nobx-kc.macho"
APP = "Finish Installation.app"
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")
TAG_RE = re.compile(r"^[A-Za-z0-9._-]+$")
VER_RE = re.compile(r"^[A-Za-z0-9._ ()-]{1,64}$")  # goes into a sed expression and a plist: no metacharacters


class Step2Error(Exception):
    pass


def _find(*rels):
    for r in rels:
        p = os.path.normpath(os.path.join(HERE, r))
        if os.path.exists(p):
            return p
    raise Step2Error("template not found: %s" % rels[0])


def kc_dir():
    """tools/install/kc in the repo, install/kc in the release tarball."""
    return _find("../../install/kc", "../install/kc")


def step2_dir():
    return _find("../step2")


def digests(path):
    md5, sha, n = hashlib.md5(), hashlib.sha256(), 0
    with open(path, "rb") as f:
        while True:
            b = f.read(1 << 20)
            if not b:
                break
            n += len(b)
            md5.update(b)
            sha.update(b)
    return n, md5.hexdigest(), sha.hexdigest()


def check_object(path):
    """(md5, sha256) of an object that has the exact size, the layout-3 package header and a filled install slot."""
    if not os.path.isfile(path):
        raise Step2Error("object missing: %s" % path)
    n, md5, sha = digests(path)
    if n != KC_SIZE:
        raise Step2Error("object %s has size %d, not %d" % (path, n, KC_SIZE))
    with open(path, "rb") as f:
        f.seek(PKG_OFF)
        if f.read(8) != b"OBFDPKG1":
            raise Step2Error("object %s has no OBFDPKG1 package header" % path)
        f.seek(PKG_OFF + 16384)
        if f.read(8) != b"OBSLOT01":
            raise Step2Error("object %s has no filled OBSLOT01 install slot" % path)
    return md5, sha


def _render(text, subst):
    for k, v in subst.items():
        text = text.replace("@" + k + "@", v)
    if re.search(r"@OB_[A-Z0-9_]+@", text):
        raise Step2Error("template placeholder left unfilled: %s" % re.search(r"@OB_[A-Z0-9_]+@", text).group(0))
    return text


def _check_ids(vgid, stub_ver, restored_ver):
    if not UUID_RE.match(vgid or ""):
        raise Step2Error("vgid is not a UUID")
    for v in (stub_ver, restored_ver):
        if not VER_RE.match(v or ""):
            raise Step2Error("bad version string %r" % v)


POLICIES = {False: "-n", True: "-n -k"}


def finish_app_files(vgid, obj_md5, obj_sha, rollback=None, stub_ver="", restored_ver="", adopt=False, test=False):
    """Files of `Finish Installation.app`, relative to the app. rollback = (tag, md5, sha256) or None (first install).

    adopt bakes the policy '-n -k' (D-L3), otherwise '-n'. test bakes OB_TEST=1, which makes the test knobs of step2.sh live."""
    _check_ids(vgid, stub_ver, restored_ver)
    for h, ln in ((obj_md5, 32), (obj_sha, 64)):
        if not re.fullmatch(r"[0-9a-f]{%d}" % ln, h):
            raise Step2Error("digest is not %d lower-case hex digits" % ln)
    tag = rmd5 = rsha = ""
    known = ""
    if rollback:
        tag, rmd5, rsha = rollback
        if not TAG_RE.match(tag) or not re.fullmatch(r"[0-9a-f]{32}", rmd5) or not re.fullmatch(r"[0-9a-f]{64}", rsha):
            raise Step2Error("bad rollback tag or digest")
        known = "%s=%s" % (rmd5, tag)
    s2 = step2_dir()
    tpl = open(os.path.join(s2, "step2.sh.in")).read()
    script = _render(tpl, {"OB_VGID": vgid.upper(), "OB_OBJ_MD5": obj_md5, "OB_OBJ_SHA256": obj_sha, "OB_RB_MD5": rmd5,
                           "OB_RB_SHA256": rsha, "OB_RB_TAG": tag, "OB_POLICY": POLICIES[bool(adopt)], "OB_TEST": "1" if test else "0", "OB_STUB_VER": stub_ver, "OB_RESTORED_VER": restored_ver})
    common = _render(open(os.path.join(kc_dir(), "ob-common.sh.in")).read(), {"OB_NEW_MD5": obj_md5, "OB_KNOWN": known})
    app = os.path.join(s2, APP, "Contents")
    return {
        "Contents/Info.plist": open(os.path.join(app, "Info.plist"), "rb").read(),
        "Contents/MacOS/launch.sh": open(os.path.join(app, "MacOS", "launch.sh"), "rb").read(),
        "Contents/Resources/step2.sh": script.encode(),
        "Contents/Resources/ob-common.sh": common.encode(),
    }


def _atomic_copy(src, dst):
    """Copy src to dst through dst.part, verified by md5 against src, then renamed over dst."""
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    part = dst + ".part"
    want = digests(src)[1]
    with open(src, "rb") as a, open(part, "wb") as b:
        while True:
            blk = a.read(1 << 20)
            if not blk:
                break
            b.write(blk)
        b.flush()
        os.fsync(b.fileno())
    if digests(part)[1] != want:
        os.unlink(part)
        raise Step2Error("copy of %s differs from the source" % src)
    os.replace(part, dst)


def _paths(sys_path):
    d = os.path.join(sys_path, "OpenBoot")
    return d, os.path.join(d, OBJ), os.path.join(d, "rollback", OBJ)


def _baked(sys_path):
    """(adopt, test) of the step2.sh that is on the volume now, so update and rollback keep them."""
    p = os.path.join(sys_path, APP, "Contents", "Resources", "step2.sh")
    try:
        t = open(p).read()
    except OSError:
        return False, False
    return "POLICY='-n -k'" in t, "OB_TESTMODE=1" in t


def write_step2(sys_path, vgid, stub_ver, restored_ver, tag=None, adopt=None, test=None):
    """(Re)generate step2.sh from the objects that are on the volume now; returns {"object": md5, "rollback": md5|None}.

    adopt / test None keep what the existing step2.sh has baked."""
    old_adopt, old_test = _baked(sys_path)
    adopt = old_adopt if adopt is None else adopt
    test = old_test if test is None else test
    _, cur, rb = _paths(sys_path)
    omd5, osha = check_object(cur)
    rbinfo = None
    if os.path.exists(rb):
        rmd5, rsha = check_object(rb)
        rbinfo = (tag or rmd5[:9], rmd5, rsha)
    files = finish_app_files(vgid, omd5, osha, rbinfo, stub_ver, restored_ver, adopt, test)
    for rel, data in files.items():
        p = os.path.join(sys_path, APP, *rel.split("/"))
        os.makedirs(os.path.dirname(p), exist_ok=True)
        with open(p + ".part", "wb") as f:
            f.write(data)
        os.chmod(p + ".part", 0o755 if rel.endswith(".sh") else 0o644)
        os.replace(p + ".part", p)
    return {"object": omd5, "rollback": rbinfo[1] if rbinfo else None}


def stage_objects(sys_path, obj, vgid, stub_ver, restored_ver, rollback_obj=None, dry=False, out=print, adopt=False, test=False):
    """First install: object (and an optional rollback object) onto the stub System volume, then step2.sh."""
    omd5, _ = check_object(obj)
    rmd5 = check_object(rollback_obj)[0] if rollback_obj else None
    out("object %s md5 %s%s" % (obj, omd5, ", rollback md5 %s" % rmd5 if rmd5 else ", no rollback (first install)"))
    if dry:
        out("dry run: nothing written")
        return {"object": omd5, "rollback": rmd5}
    d, cur, rb = _paths(sys_path)
    _atomic_copy(obj, cur)
    if rollback_obj:
        _atomic_copy(rollback_obj, rb)
    return write_step2(sys_path, vgid, stub_ver, restored_ver, adopt=adopt, test=test)


def update(sys_path, new_obj, vgid, stub_ver, restored_ver, expect_current_md5=None, dry=False, out=print):
    """New object in, the object that is on the volume now kept as the rollback (verified before it is replaced)."""
    d, cur, rb = _paths(sys_path)
    nmd5, _ = check_object(new_obj)
    cmd5, _ = check_object(cur)
    if expect_current_md5 and cmd5 != expect_current_md5:
        raise Step2Error("the object on the volume (md5 %s) is not the recorded one (%s); refusing to update" % (cmd5, expect_current_md5))
    if nmd5 == cmd5:
        raise Step2Error("the new object is the one already staged")
    out("update: %s -> %s, the current object becomes the rollback" % (cmd5, nmd5))
    if dry:
        out("dry run: nothing written")
        return {"object": nmd5, "rollback": cmd5}
    _atomic_copy(cur, rb)               # old rollback replaced only after the new copy is verified
    _atomic_copy(new_obj, cur)
    res = write_step2(sys_path, vgid, stub_ver, restored_ver)
    try:
        stub.enable_marker(sys_path)         # step 2 renamed it away; the next 1TR visit needs it again
    except stub.StubError as e:
        out("note: %s" % e)
    return res


def rollback(sys_path, vgid, stub_ver, restored_ver, dry=False, out=print):
    """Swap: the rollback object becomes the one step 2 installs, the current one becomes the rollback."""
    d, cur, rb = _paths(sys_path)
    if not os.path.exists(rb):
        raise Step2Error("no rollback object on the volume")
    cmd5, _ = check_object(cur)
    rmd5, _ = check_object(rb)
    out("rollback: %s -> %s" % (cmd5, rmd5))
    if dry:
        out("dry run: nothing written")
        return {"object": rmd5, "rollback": cmd5}
    tmp = os.path.join(d, OBJ + ".swap")
    os.replace(cur, tmp)
    os.replace(rb, cur)
    os.replace(tmp, rb)
    return write_step2(sys_path, vgid, stub_ver, restored_ver)


def legacy_kit(vgid, volume, obj, rollbacks, outdir):
    """Carrier kit for the legacy group (the H4 kit flow, `mkkit.py --require-slot`); step 2 never runs bputil -n there."""
    check_object(obj)                     # refuse a bad object here, not only when the kit runs in 1TR; rollback objects
                                          # (the H4 object, older production objects) may predate the slot: mkkit checks their size
    sys.path.insert(0, _find("../../install", "../install"))
    import mkkit  # noqa: E402
    argv = ["--object", obj, "--vgid", vgid, "--volume", volume, "--out", outdir, "--require-slot"]
    for r in rollbacks:
        argv += ["--rollback", r]
    return mkkit.main(argv)


def main(argv=None, out=print):
    ap = argparse.ArgumentParser(prog="step2gen")
    sub = ap.add_subparsers(dest="cmd", required=True)
    for name in ("stage", "update", "rollback"):
        p = sub.add_parser(name)
        p.add_argument("--sys", required=True, help="mounted System volume of the stub (or a directory standing in for it)")
        p.add_argument("--vgid", required=True)
        p.add_argument("--stub-version", required=True)
        p.add_argument("--restored-version", required=True)
        p.add_argument("--dry-run", action="store_true")
        if name == "stage":
            p.add_argument("--adopt", action="store_true", help="adopt install: bake bputil -n -k")
            p.add_argument("--test-knobs", action="store_true", help="bake OB_TEST=1 (host tests only)")
        if name != "rollback":
            p.add_argument("--object", required=True)
        if name == "stage":
            p.add_argument("--rollback-object")
        if name == "update":
            p.add_argument("--expect-current-md5")
    p = sub.add_parser("legacy")
    p.add_argument("--vgid", required=True)
    p.add_argument("--volume", required=True)
    p.add_argument("--object", required=True)
    p.add_argument("--rollback", action="append", default=[])
    p.add_argument("--out", required=True)
    a = ap.parse_args(argv)
    try:
        if a.cmd == "legacy":
            return legacy_kit(a.vgid, a.volume, a.object, a.rollback, a.out)
        if a.cmd == "stage":
            stage_objects(a.sys, a.object, a.vgid, a.stub_version, a.restored_version, a.rollback_object, a.dry_run, out, a.adopt, a.test_knobs)
        elif a.cmd == "update":
            update(a.sys, a.object, a.vgid, a.stub_version, a.restored_version, a.expect_current_md5, a.dry_run, out)
        else:
            rollback(a.sys, a.vgid, a.stub_version, a.restored_version, a.dry_run, out)
    except Step2Error as e:
        out("REFUSED: %s" % e)
        return 2
    return 0


if __name__ == "__main__":
    sys.exit(main())

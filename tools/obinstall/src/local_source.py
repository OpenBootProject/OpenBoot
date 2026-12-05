#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The stub's Apple content taken from the user's own running macOS group, not from an IPSW (plan: local-source stub, LS1).

The running group's Preboot/<VGID>/restore/ is the restore bundle Apple's updater wrote; its Recovery volume holds the plain
recoveryOS ramdisk. This module checks that they are one consistent, complete build and copies them into a directory that has
the shape of the pinned bundle (`stub-bundle.json` + members), so `stub.build` and `--bundle DIR` take it unchanged:

    local_source.py --inventory --vgid V --preboot DIR --recovery DIR ...   read-only report, writes nothing
    local_source.py --export OUT ...                                        the same checks, then the bundle directory OUT

It reads and copies only. It never mounts anything read-write and has no network code. Refusals are LocalSourceError whose
first word (`reason`) is stable: local-source-mismatch, -incomplete, -ambiguous, -symlink, -output, local-basesystem.
Never copied or recorded: AdminUserRecoveryInfo.plist, boot/<nsih> objects (bless makes new ones for the stub).
Symlinks: a relative link that stays inside restore/ (a framework's Versions/Current) is accepted and exported as a link,
recorded under "symlinks" in stub-bundle.json; an absolute link or one that leaves the tree is refused.
Staging: staged != applied. Preboot/staging, Preboot/<VGID>/restore-staged, boot/<nsih> of a not-active nsih (Preboot and
Recovery), Recovery/staging and *.staged files are an update macOS downloaded but did not apply. They are not part of the
size budget and are reported separately. The running build stays authoritative; the only refusal is an applied update, that
is an active restore/ tree whose build differs from the running build (or a boot/active that is not the policy's nsih).
[SECURITY-CRITICAL: refusal order, symlink and path confinement, read-only Recovery mount. Opus review.]
"""
import argparse
import contextlib
import hashlib
import json
import os
import plistlib
import re
import shutil
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))  # python -I drops the script directory from the path
import urlcache  # noqa: E402

PREBOOT = "/System/Volumes/Preboot"
SKIP_KEYS = ("BaseSystem", "OS", "Ap,SystemVolumeCanonicalMetadata", "RestoreRamDisk", "RestoreTrustCache")
RESTORE_ONLY_KEYS = ("RestoreLogo", "iBEC")
RESTORE_ONLY_PREFIX = "Ap,Restore"
VARIANTS = ("macOS Customer Software Update", "macOS Customer", "Customer Upgrade", "Customer")
BASE_MEMBER = "BaseSystem/arm64eBaseSystem.dmg"   # *BaseSystem.dmg: what stub.find_base_system looks for
OBJECT_BYTES = 48 << 20                           # one personalised object (plan: 2 x 48 MiB)
READ_ONLY_VERBS = ("diskutil mount readOnly", "diskutil info -plist", "diskutil unmount")
AEA_MAGIC = b"AEA1"


class LocalSourceError(Exception):
    def __init__(self, reason, detail=""):
        super().__init__(("%s %s" % (reason, detail)).strip())
        self.reason = reason


def _load(path, what):
    try:
        with open(path, "rb") as f:
            d = plistlib.load(f)
    except (OSError, ValueError, plistlib.InvalidFileException) as e:
        raise LocalSourceError("local-source-incomplete", "%s unreadable: %s" % (what, e))
    if not isinstance(d, dict):
        raise LocalSourceError("local-source-incomplete", "%s is not a dictionary" % what)
    return d


def _build_matches(running, restore, extra):
    if running == restore:
        return True
    # a Rapid Security Response changes the running build string; accepted only when macOS says there is an extra
    return bool(extra) and (running.startswith(restore) or restore.startswith(running))


def check_consistency(preboot, vgid, running_build, love=None, nsih=None, version_extra=""):
    """Step 0: one build everywhere, no applied update. -> {build, version, long_version, rsr_extra, staged, staged_build}. Reads only.

    Identity of the build = ProductBuildVersion, which must be the same in the active restore/BuildManifest.plist, the active
    restore/SystemVersion.plist and the running `sw_vers` (the RSR rule below aside); boot/active must be the policy's nsih
    when given. `love` (bputil, e.g. '26.3.35.5.18,0') is only a cross-check: it and RestoreLongVersion (the same shape on a
    real Mac) are compared on the dotted part before the comma, on both sides. A staged update is reported, not refused."""
    vg = os.path.join(preboot, vgid)
    r = os.path.join(vg, "restore")
    man = _load(os.path.join(r, "BuildManifest.plist"), "restore/BuildManifest.plist")
    sv = _load(os.path.join(r, "SystemVersion.plist"), "restore/SystemVersion.plist")
    rv = _load(os.path.join(r, "RestoreVersion.plist"), "restore/RestoreVersion.plist")
    mb, sb = man.get("ProductBuildVersion"), sv.get("ProductBuildVersion")
    if not isinstance(mb, str) or mb != sb:
        raise LocalSourceError("local-source-mismatch", "restore BuildManifest build %r != SystemVersion build %r" % (mb, sb))
    if not _build_matches(running_build, mb, version_extra):
        raise LocalSourceError("local-source-mismatch", "running build %r, restore tree %r" % (running_build, mb))
    long_v = rv.get("RestoreLongVersion")
    if love is not None and (not isinstance(long_v, str) or love.split(",")[0] != long_v.split(",")[0]):
        raise LocalSourceError("local-source-mismatch", "policy version %r, restore tree %r" % (love, long_v))
    staged, staged_build = _staged(preboot, vg)
    if nsih is not None:
        try:
            with open(os.path.join(vg, "boot", "active"), "rb") as f:
                active = f.read(256).decode("ascii", "ignore").strip().upper()
        except OSError:
            active = ""
        if active != nsih.upper():
            raise LocalSourceError("local-source-mismatch", "boot/active %r is not the policy's nsih %r (an update is prepared)" % (active, nsih))
    return {"build": mb, "version": sv.get("ProductVersion", ""), "long_version": long_v, "rsr_extra": version_extra or "",
            "staged": staged, "staged_build": staged_build}


def _nonempty(p):
    return os.path.isdir(p) and bool(os.listdir(p))


def _staged(preboot, vg):
    """Names of the staged-update leftovers present in Preboot, and the staged build when restore-staged names one."""
    found = []
    if _nonempty(os.path.join(preboot, "staging")):
        found.append("Preboot/staging")
    rs = os.path.join(vg, "restore-staged")
    if _nonempty(rs):
        found.append("Preboot/restore-staged")
    build = None
    try:
        with open(os.path.join(rs, "BuildManifest.plist"), "rb") as f:
            b = plistlib.load(f).get("ProductBuildVersion")
        build = b if isinstance(b, str) else None
    except (OSError, ValueError, AttributeError, plistlib.InvalidFileException):
        pass
    return found, build


def _identity(manifest, chip_id, board_id):
    cand = []
    for i in manifest.get("BuildIdentities", []):
        try:
            if int(str(i.get("ApChipID", "")), 0) == chip_id and int(str(i.get("ApBoardID", "")), 0) == board_id:
                cand.append(i)
        except ValueError:
            continue
    if not cand:
        raise LocalSourceError("local-source-incomplete", "no build identity for chip 0x%x board 0x%x" % (chip_id, board_id))
    if len(cand) > 1:
        for want in VARIANTS:
            hit = [i for i in cand if i.get("Info", {}).get("Variant") == want]
            if hit:
                cand = hit
                break
    if len(cand) > 1:
        raise LocalSourceError("local-source-ambiguous", "%d identities match chip/board/variant" % len(cand))
    return cand[0]


def _restore_only(key):
    return key in RESTORE_ONLY_KEYS or key.startswith(RESTORE_ONLY_PREFIX)


def _safe_rel(rel):
    return bool(rel) and not rel.startswith("/") and "\\" not in rel and "\0" not in rel and \
        not any(p in ("", ".", "..") for p in rel.split("/"))


def symlinks(restore):
    """Every symlink under `restore` -> {relative path: target}. Relative links that stay inside the tree only (a framework's
    Resources -> Versions/Current/Resources); an absolute link, or one that leaves the tree, is refused."""
    out = {}
    for root, dirs, files in os.walk(restore):
        for n in dirs + files:
            p = os.path.join(root, n)
            if os.path.islink(p):
                rel = os.path.relpath(p, restore).replace(os.sep, "/")
                tgt = urlcache.relative_link_target(restore, p)
                if tgt is None:
                    raise LocalSourceError("local-source-symlink", rel)
                out[rel] = tgt
    return out


def check_members(restore, manifest, chip_id, board_id):
    """Step 1: every component of the chip/board identity exists under `restore`. -> {present, restore_only_missing, variant}."""
    ident = _identity(manifest, chip_id, board_id)
    symlinks(restore)
    present, only = [], []
    base = os.path.realpath(restore)
    for key, comp in sorted(ident.get("Manifest", {}).items()):
        if key in SKIP_KEYS or key.startswith("Cryptex"):   # by key, before any path rule: they live at ../Restore/...
            continue
        rel = comp.get("Info", {}).get("Path") if isinstance(comp, dict) else None
        if not isinstance(rel, str) or not rel:
            continue
        if not _safe_rel(rel):
            raise LocalSourceError("local-source-incomplete", "unsafe member path %r (%s)" % (rel, key))
        p = os.path.join(restore, *rel.split("/"))
        if os.path.isfile(p) and os.path.commonpath([os.path.realpath(p), base]) == base:
            if rel not in present:
                present.append(rel)
        elif _restore_only(key):
            if rel not in only:
                only.append(rel)
        else:
            raise LocalSourceError("local-source-incomplete", "member %s (%s) is missing" % (rel, key))
    return {"present": present, "restore_only_missing": sorted(only), "variant": ident.get("Info", {}).get("Variant", "")}


def find_basesystem(firmware_dir):
    """The plain recoveryOS ramdisk in the group's Recovery usr/standalone/firmware. Refuses an AEA-wrapped or absent one."""
    try:
        names = sorted(n for n in os.listdir(firmware_dir) if n.endswith(".dmg") and os.path.isfile(os.path.join(firmware_dir, n))
                       and not os.path.islink(os.path.join(firmware_dir, n)))
    except OSError as e:
        raise LocalSourceError("local-basesystem", "Recovery firmware directory unreadable: %s" % e)
    if "arm64eBaseSystem.dmg" in names:
        names = ["arm64eBaseSystem.dmg"]
    if len(names) != 1:
        raise LocalSourceError("local-basesystem", "expected one .dmg in %s, found %d" % (firmware_dir, len(names)))
    p = os.path.join(firmware_dir, names[0])
    with open(p, "rb") as f:
        if f.read(4) == AEA_MAGIC:
            raise LocalSourceError("local-basesystem", "%s is AEA-wrapped (its key needs Apple's key service)" % names[0])
    return p


@contextlib.contextmanager
def recovery_mounted(run, dev):
    """The Recovery-role volume `dev` mounted read-only; unmounted on every exit. Yields the mount point."""
    r = run(("diskutil", "mount", "readOnly", dev), capture_output=True)
    if r.returncode != 0:
        raise LocalSourceError("local-basesystem", "cannot mount %s read-only" % dev)
    try:
        info = run(("diskutil", "info", "-plist", dev), capture_output=True)
        mnt = plistlib.loads(info.stdout).get("MountPoint") if info.returncode == 0 else None
        if not mnt:
            raise LocalSourceError("local-basesystem", "no mount point for %s" % dev)
        yield mnt
    finally:
        run(("diskutil", "unmount", dev), capture_output=True)


def _tree_size(root, skip_prefix=None, skip=None):
    """Logical and allocated bytes of the files under `root`, without `skip_prefix*` names and the directories `skip(path)` names."""
    logical = alloc = 0
    for r, dirs, files in os.walk(root):
        if skip:
            dirs[:] = [d for d in dirs if not skip(os.path.join(r, d))]
        for n in files:
            if skip_prefix and n.startswith(skip_prefix):
                continue
            if skip and skip(os.path.join(r, n)):
                continue
            st = os.lstat(os.path.join(r, n))
            logical += st.st_size
            alloc += getattr(st, "st_blocks", st.st_size // 512) * 512
    return {"logical": logical, "allocated": alloc}


def recovery_root_of(firmware_dir):
    """<Recovery mount>/ of <Recovery mount>/<VGID>/usr/standalone/firmware."""
    d = os.path.abspath(firmware_dir)
    for _ in range(4):
        d = os.path.dirname(d)
    return d


def _path_size(p):
    if os.path.isdir(p):
        return _tree_size(p)
    st = os.lstat(p)
    return {"logical": st.st_size, "allocated": getattr(st, "st_blocks", st.st_size // 512) * 512}


def measure(vg_dir, nsih, basesystem, recovery_root):
    """The sizes of the budget: restore/, boot/<nsih> without kernelcache.custom.*, Recovery/<VGID>/ of the ACTIVE build (no
    boot/<other nsih>, no *.staged), the BaseSystem file. "staged" lists what a downloaded-but-not-applied update occupies
    (Preboot/staging, restore-staged, boot/<other nsih> in Preboot and Recovery, Recovery/staging, *.staged); it is not in any
    budget."""
    st = os.stat(basesystem)
    vgname = os.path.basename(vg_dir)
    rvg = os.path.join(recovery_root, vgname)
    staged = {}

    def other_boot(p):
        return os.path.basename(os.path.dirname(p)) == "boot" and os.path.basename(p).upper() != nsih.upper() and \
            os.path.basename(p) != "active"

    def not_active(p):
        return other_boot(p) or p.endswith(".staged")
    cand = (("Preboot/staging", os.path.join(os.path.dirname(vg_dir), "staging")),
            ("Preboot/restore-staged", os.path.join(vg_dir, "restore-staged")),
            ("Recovery/staging", os.path.join(recovery_root, "staging")))
    for label, p in cand:
        if os.path.exists(p):
            staged[label] = _path_size(p)
    for label, base in (("Preboot", vg_dir), ("Recovery", rvg)):
        bd = os.path.join(base, "boot")
        for n in sorted(os.listdir(bd)) if os.path.isdir(bd) else ():
            if n.upper() != nsih.upper() and n != "active" and os.path.isdir(os.path.join(bd, n)):
                staged["%s/boot/%s" % (label, n)] = _path_size(os.path.join(bd, n))
    for r, _d, files in os.walk(rvg):
        for n in files:
            if n.endswith(".staged"):
                staged["Recovery/" + n] = _path_size(os.path.join(r, n))
    return {"restore": _tree_size(os.path.join(vg_dir, "restore")),
            "boot": _tree_size(os.path.join(vg_dir, "boot", nsih), "kernelcache.custom."),
            "recovery": _tree_size(rvg, skip=not_active),
            "basesystem": {"logical": st.st_size, "allocated": getattr(st, "st_blocks", st.st_size // 512) * 512},
            "staged": staged}


def budget(sizes, objects=2 * OBJECT_BYTES):
    """restore + boot(nsih) + Recovery(VGID) + the objects, +10 %. The BaseSystem is inside Recovery's size already."""
    return int((sizes["restore"]["logical"] + sizes["boot"]["logical"] + sizes["recovery"]["logical"] + objects) * 1.10)


def fit_verdict(need, usable):
    """'fits', 'tight' (within 5 % over: compress the BaseSystem copy), else 'D-L5' (decide the in-container group before S2)."""
    if need <= usable:
        return "fits"
    return "tight" if need <= usable * 1.05 else "D-L5"


def _sha256_copy(src, dst):
    h = hashlib.sha256()
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    with open(src, "rb") as f, open(dst, "wb") as g:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
            g.write(b)
    return h.hexdigest()


def _copy_link(restore, out, rel, target):
    dst = os.path.join(out, *rel.split("/"))
    os.makedirs(os.path.dirname(dst), exist_ok=True)
    os.symlink(target, dst)


def _prepare(vgid, preboot, recovery_dir, chip_id, board_id, running_build, love, nsih, version_extra):
    """All the checks, in order; nothing is written. -> (consistency, members, basesystem path)."""
    vg = os.path.join(preboot, vgid)
    c = check_consistency(preboot, vgid, running_build, love, nsih, version_extra)
    m = check_members(os.path.join(vg, "restore"), _load(os.path.join(vg, "restore", "BuildManifest.plist"), "BuildManifest"), chip_id, board_id)
    return c, m, find_basesystem(recovery_dir)


def export(vgid, preboot, recovery_dir, bootcaches, out, chip_id, board_id, board, running_build, love=None, nsih=None, version_extra=""):
    """Check, then write the pinned-bundle-shaped directory `out`. -> the stub-bundle.json record."""
    if not os.path.isfile(bootcaches):
        raise LocalSourceError("local-source-incomplete", "the running bootcaches.plist is missing")
    c, m, base = _prepare(vgid, preboot, recovery_dir, chip_id, board_id, running_build, love, nsih, version_extra)
    if os.path.isdir(out) and os.listdir(out):
        raise LocalSourceError("local-source-output", "%s is not empty" % out)
    restore = os.path.join(preboot, vgid, "restore")
    members = {}
    links = symlinks(restore)   # already validated by check_members; copied as links, not followed
    os.makedirs(out, exist_ok=True)
    for r, dirs, files in os.walk(restore):
        dirs.sort()
        for n in sorted(files):
            src = os.path.join(r, n)
            if os.path.islink(src):
                continue
            rel = os.path.relpath(src, restore).replace(os.sep, "/")
            members[rel] = _sha256_copy(src, os.path.join(out, *rel.split("/")))
    for rel in sorted(links):
        _copy_link(restore, out, rel, links[rel])
    members["usr/standalone/bootcaches.plist"] = _sha256_copy(bootcaches, os.path.join(out, "usr", "standalone", "bootcaches.plist"))
    members[BASE_MEMBER] = _sha256_copy(base, os.path.join(out, *BASE_MEMBER.split("/")))
    rec = {"build": c["build"], "version": c["version"], "board": board, "source": "local:" + vgid, "variant": m["variant"],
           "restore_only_missing": m["restore_only_missing"], "rsr_extra": c["rsr_extra"],
           "symlinks": {k: links[k] for k in sorted(links)},
           "members": {k: members[k] for k in sorted(members)}, "firmware_src": {}}
    tmp = os.path.join(out, "stub-bundle.json.tmp")
    with open(tmp, "w") as f:
        json.dump(rec, f, sort_keys=True, indent=1)
        f.write("\n")
    os.replace(tmp, os.path.join(out, "stub-bundle.json"))
    return rec


def _digests(path):
    """(size, md5, sha256) of a file in one read pass."""
    md5, sha, n = hashlib.md5(), hashlib.sha256(), 0
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            n += len(b)
            md5.update(b)
            sha.update(b)
    return n, md5.hexdigest(), sha.hexdigest()


def _list_name_ok(rel):
    """A member name the 1TR fill list can carry: no TAB/newline/backslash, no empty, `.` or `..` component, no leading `/`, no .part."""
    return _safe_rel(rel) and "\t" not in rel and "\n" not in rel and "\r" not in rel and not rel.endswith(".part")


APTICKET_RE = re.compile(r"(^|/)apticket\.[^/]*\.im4m$")   # every ticket: only the board's own global one is copied (ticket_check), never a per-install one
BOARD_RE = re.compile(r"^[a-z][a-z0-9]{1,15}$")
TICKET_MIN_SHARE = 0.9                                      # of the trusted AP-side digests that the ticket must carry
LIST_SMALL = ("SystemVersion.plist", "RestoreVersion.plist", "BuildManifest.plist")   # copied into the list directory (a few hundred KB)
ADMIN_REL = "var/db/AdminUserRecoveryInfo.plist"


def ticket_check(restore, ident):
    """The board's own global ticket `apticket.<DeviceClass>.im4m` of the source restore/ (the one bputil opens at
    /Volumes/Preboot/<VGID>/restore/ to verify the manifest; no ECID, no nonce, identical in every group of the same build) must exist
    and belong to this build: a DER SEQUENCE holding an IM4M, and the digest of at least 90 % of the identity's trusted components of the
    application processor (names without a comma; the Wireless1,* ones are not in it) inside it. Reads only. -> {"rel", "size", "hit", "need"}."""
    dc = str(ident.get("Info", {}).get("DeviceClass", "")).lower()
    if not BOARD_RE.match(dc):
        raise LocalSourceError("local-source-ticket", "the build identity has no usable DeviceClass")
    rel = "apticket.%s.im4m" % dc
    path = os.path.join(restore, rel)
    if os.path.islink(path) or not os.path.isfile(path):
        raise LocalSourceError("local-source-ticket", "%s is missing in the source restore directory (the per-install ticket is no substitute)" % rel)
    size = os.path.getsize(path)
    if size < 64 or size > (1 << 20):
        raise LocalSourceError("local-source-ticket", "%s has an implausible size %d" % (rel, size))
    with open(path, "rb") as f:
        data = f.read()
    if data[0] != 0x30 or b"IM4M" not in data[:64]:
        raise LocalSourceError("local-source-ticket", "%s is not an IM4M ticket" % rel)
    want = [v["Digest"] for k, v in sorted(ident.get("Manifest", {}).items())
            if isinstance(v, dict) and v.get("Trusted") is True and isinstance(v.get("Digest"), bytes) and v["Digest"] and "," not in k]
    if not want:
        raise LocalSourceError("local-source-ticket", "the manifest names no trusted digests to check %s against" % rel)
    hit = sum(1 for d in want if d in data)
    need = -(-len(want) * 9 // 10)
    if hit < need:
        raise LocalSourceError("local-source-ticket", "%s carries %d of %d trusted digests of this build (need %d): it is another build's ticket" % (rel, hit, len(want), need))
    return {"rel": rel, "size": size, "hit": hit, "need": need, "of": len(want)}


def member_list(vgid, preboot, recovery_dir, bootcaches, out, chip_id, board_id, board, running_build, love=None, nsih=None, version_extra=""):
    """In-container placement (no export): the same checks as `export`, then a record of every member of the running group's
    Preboot/<VGID>/restore and of its BaseSystem as (size, md5, sha256), WITHOUT copying them: the stub's Preboot and Recovery are written
    from a 1TR by clones of these same files. The directory `out` gets only `stub-bundle.json` and the small plists the System volume
    needs (SystemVersion.plist, RestoreVersion.plist, BuildManifest.plist, usr/standalone/bootcaches.plist). -> the record.

    Listed: the board's own global apticket (apticket.<DeviceClass>.im4m; no ECID, checked against the build by `ticket_check`), because
    bputil reads it from the stub's restore/. It is copied by the fill on this machine from this machine's own Preboot; its content is
    never read into the record beyond the digest. Not listed, never copied: any other apticket (per-install <board>.<ECID>, other boards),
    BuildManifest.plist (the stub gets a reduced one),
    anything outside restore/ except the BaseSystem and the admin plist, which are recorded by digest only (its content is never read
    into the record). Names the 1TR list cannot carry are refused."""
    if not os.path.isfile(bootcaches):
        raise LocalSourceError("local-source-incomplete", "the running bootcaches.plist is missing")
    c, m, base = _prepare(vgid, preboot, recovery_dir, chip_id, board_id, running_build, love, nsih, version_extra)
    if os.path.isdir(out) and os.listdir(out):
        raise LocalSourceError("local-source-output", "%s is not empty" % out)
    restore = os.path.join(preboot, vgid, "restore")
    ticket = ticket_check(restore, _identity(_load(os.path.join(restore, "BuildManifest.plist"), "BuildManifest"), chip_id, board_id))
    links = symlinks(restore)
    members = {}
    for r, dirs, files in os.walk(restore):
        dirs.sort()
        for n in sorted(files):
            src = os.path.join(r, n)
            if os.path.islink(src):
                continue
            rel = os.path.relpath(src, restore).replace(os.sep, "/")
            if not _list_name_ok(rel):
                raise LocalSourceError("local-source-member-name", repr(rel))
            if rel == "BuildManifest.plist" or (APTICKET_RE.search(rel) and rel != ticket["rel"]):
                continue
            size, md5, sha = _digests(src)
            members[rel] = {"size": size, "md5": md5, "sha256": sha}
    for rel in links:
        if not _list_name_ok(rel):
            raise LocalSourceError("local-source-member-name", repr(rel))
    admin = os.path.join(preboot, vgid, *ADMIN_REL.split("/"))
    if not os.path.isfile(admin):
        raise LocalSourceError("local-source-incomplete", "the group's AdminUserRecoveryInfo.plist is missing")
    a_size, a_md5, _ = _digests(admin)
    b_size, b_md5, b_sha = _digests(base)
    bname = os.path.basename(base)
    if not _list_name_ok(bname):
        raise LocalSourceError("local-source-member-name", repr(bname))
    _, bm_md5, _ = _digests(os.path.join(restore, "BuildManifest.plist"))
    os.makedirs(out, exist_ok=True)
    for rel in LIST_SMALL:
        src = os.path.join(restore, rel)
        if not os.path.isfile(src):
            raise LocalSourceError("local-source-incomplete", "%s is missing" % rel)
        _sha256_copy(src, os.path.join(out, rel))
    _sha256_copy(bootcaches, os.path.join(out, "usr", "standalone", "bootcaches.plist"))
    rec = {"build": c["build"], "version": c["version"], "board": board, "source": "local:" + vgid, "variant": m["variant"],
           "placement": "container", "restore_only_missing": m["restore_only_missing"], "rsr_extra": c["rsr_extra"],
           "symlinks": {k: links[k] for k in sorted(links)},
           "members": {k: members[k]["sha256"] for k in sorted(members)},
           "member_digests": {k: members[k] for k in sorted(members)},
           "base": {"src": "usr/standalone/firmware/" + bname, "name": bname, "size": b_size, "md5": b_md5, "sha256": b_sha},
           "admin": {"src": ADMIN_REL, "size": a_size, "md5": a_md5}, "bm_md5": bm_md5, "firmware_src": {}, "ticket": ticket}
    rec["members"]["usr/standalone/bootcaches.plist"] = _digests(bootcaches)[2]   # as `export` lists them (stub.find_base_system, update)
    rec["members"][BASE_MEMBER] = b_sha
    tmp = os.path.join(out, "stub-bundle.json.tmp")
    with open(tmp, "w") as f:
        json.dump(rec, f, sort_keys=True, indent=1)
        f.write("\n")
    os.replace(tmp, os.path.join(out, "stub-bundle.json"))
    return rec


def main(argv=None):
    ap = argparse.ArgumentParser(prog="local_source")
    g = ap.add_mutually_exclusive_group(required=True)
    g.add_argument("--inventory", action="store_true")
    g.add_argument("--export", metavar="OUT")
    g.add_argument("--member-list", metavar="OUT", help="in-container placement: record the members by digest, copy only the small plists")
    ap.add_argument("--vgid", required=True)
    ap.add_argument("--preboot", default=PREBOOT)
    ap.add_argument("--recovery", required=True, help="the group's Recovery usr/standalone/firmware directory (read-only mount)")
    ap.add_argument("--bootcaches", default="/usr/standalone/bootcaches.plist")
    ap.add_argument("--chip", required=True, help="ApChipID")
    ap.add_argument("--board-id", required=True, help="ApBoardID")
    ap.add_argument("--board", default="", help="lowercase board name")
    ap.add_argument("--running-build", required=True)
    ap.add_argument("--version-extra", default="")
    ap.add_argument("--love")
    ap.add_argument("--nsih")
    a = ap.parse_args(argv)
    chip, bid = int(a.chip, 0), int(a.board_id, 0)
    try:
        if a.member_list:
            rec = member_list(a.vgid, a.preboot, a.recovery, a.bootcaches, a.member_list, chip, bid, a.board, a.running_build, a.love, a.nsih, a.version_extra)
            print("listed %d members and the BaseSystem, build %s, source %s (nothing large was copied)" % (len(rec["members"]), rec["build"], rec["source"]))
            return 0
        if a.export:
            rec = export(a.vgid, a.preboot, a.recovery, a.bootcaches, a.export, chip, bid, a.board, a.running_build, a.love, a.nsih, a.version_extra)
            print("exported %d members, build %s, source %s" % (len(rec["members"]), rec["build"], rec["source"]))
            return 0
        c, m, base = _prepare(a.vgid, a.preboot, a.recovery, chip, bid, a.running_build, a.love, a.nsih, a.version_extra)
        print("build %s version %s rsr_extra %r variant %r" % (c["build"], c["version"], c["rsr_extra"], m["variant"]))
        print("members present %d, restore-only missing %s" % (len(m["present"]), m["restore_only_missing"]))
        print("basesystem %s" % base)
        if a.nsih:
            s = measure(os.path.join(a.preboot, a.vgid), a.nsih, base, recovery_root_of(a.recovery))
            for k in ("restore", "boot", "recovery", "basesystem"):
                print("size %-10s logical %d allocated %d" % (k, s[k]["logical"], s[k]["allocated"]))
            print("budget %d" % budget(s))
            if c["staged"] or s["staged"]:
                print("staged (not in budget) %s" % ", ".join("%s %d" % (k, v["logical"]) for k, v in sorted(s["staged"].items())))
                if c["staged_build"]:
                    print("staged build %s, running build %s stays authoritative" % (c["staged_build"], c["build"]))
        return 0
    except LocalSourceError as e:
        print("refused: %s" % e, file=sys.stderr)
        return 2


if __name__ == "__main__":
    sys.exit(main())

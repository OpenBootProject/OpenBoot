# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The real stage 1 hooks behind the planner's `ob:` actions (everything after the partitioning).

    prepare()         read-only: the release object, the pinned bundle, the firmware extract, the admin info and the key-set id are
                      all checked BEFORE the first disk write, so a missing input refuses with nothing changed
    ob:build-stub     D/S/B/R volumes in the stub container found from the recorded partition GUID, filled from the bundle;
                      adopt mode records the adopted install under state["install"]["adopted"], never as esp/log/windows GUIDs.
                      Container placement (partition record placement == "container"): only D and S, in the running container,
                      found by VolumeUUID set difference, no write under Preboot or Recovery (SIP; the 1TR fill does that)
    ob:fill-slot      (adopt: seal.build_adopt on the source slot, a new install id; the source slot and the sealed slot are copied
                      to the root-only copies directory) seal.py with the real VGID of the new System volume group, the area, the log, the ESP, the trackpad blob and the
                      N1 file, checked by the independent derive model against the live table
    ob:winprep        the digest-named N1 file and the install record on the ESP (found by GUID), NVRAM defaults for the only install
                      (adopt: the existing ESP is mounted read-only and only checked for the pinned N1 file; nothing is written)
    ob:write-step2    the sealed object and step2.sh (baked digests) on the stub System volume
    ob:write-1tr-kit  (container placement only) the 1TR kit on the stub System volume: the fill script and its list, written by fillgen
    --rollback-object  (adopt) an older slot-capable object from the manifest list, zeroed and rebound (slot v1) as the step-2 rollback
    ob:update-object  `update`: a new object sealed from the installed slot, staged with the installed one kept as the rollback

Every hook is resumable: what it finished is recorded in the state file (state.STAGES) and the next run re-derives the volumes from
the recorded VGID, never from a device name. Nothing here asks the user anything; the typed words are main.py's.
[SECURITY-CRITICAL: order of reads before writes, the sealed object that is staged. Opus review.]
"""
import contextlib
import hashlib
import json
import os
import plistlib
import re
import shutil
import sys
import uuid
from dataclasses import dataclass, field
from typing import Callable, List, Optional

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import accept  # noqa: E402
import entry  # noqa: E402
import devmap  # noqa: E402
import diskutil  # noqa: E402
import fillgen  # noqa: E402
import osenum  # noqa: E402
import partition  # noqa: E402
import restore_bundle  # noqa: E402
import seal  # noqa: E402
import state as state_mod  # noqa: E402
import step2gen  # noqa: E402
import stub as stub_mod  # noqa: E402
import urlcache  # noqa: E402
import vgroups  # noqa: E402
import winprep  # noqa: E402

OBJECT_NAME = "openboot.bin"
PREBOOT = "/System/Volumes/Preboot"
PLATFORM_SUPPORT = "/System/Library/CoreServices/PlatformSupport.plist"
ADMIN_REL = "var/db/AdminUserRecoveryInfo.plist"
WORK_NAME = "work"
COPIES_DEFAULT = "/Library/Application Support/OpenBoot"
ADOPT_SOURCE_COPY = "adopt-source-slot.bin"


class HookError(Exception):
    """A refusal or failure of a hook; main prints it and stops."""


@dataclass
class Prepared:
    obj: bytes
    tp: bytes
    n1: bytes
    bundle: str
    build: str
    version: str
    admin: object
    keyset: str
    manifest: dict
    icon: bytes = b""
    adopt_slot: object = None   # adopt mode: the parsed slot of the source install, and its raw region bytes
    adopt_raw: bytes = b""
    rollback: object = None     # adopt mode with --rollback-object: (the object with its slot region zeroed, its manifest entry)
    source: str = ""            # stub-bundle.json "source": "local:<VGID>" when the bundle was exported from the running group
    platform_support: object = None  # the running Mac's PlatformSupport.plist bytes (local source only)


@dataclass
class Ctx:
    run: Callable
    state_path: str
    out: Callable = print
    disk: str = "disk0"
    si: object = None
    board: str = ""
    release_dir: Optional[str] = None
    bundle_dir: Optional[str] = None
    work_dir: Optional[str] = None
    groups: List = field(default_factory=list)
    transport: object = None
    keyset: Optional[str] = None
    repair_dir: Optional[str] = winprep.REPAIR_DEFAULT
    read_gpt: Optional[Callable] = None
    ops: object = None          # stub.MacOps (tests: a fake with the same methods)
    esp_ops: object = None      # winprep.DiskutilOps (tests: a directory standing in for the ESP)
    sealer: Optional[Callable] = None  # test seam for the 512-byte image run: (prepared, gpt, vgid, area, log, esp) -> (sealed, rec)
    prepared: Optional[Prepared] = None
    stub: object = None
    preboot: str = PREBOOT
    adopt: Optional[str] = None          # VGID of the install whose area and log are adopted (install --adopt)
    preboot_for: Optional[Callable] = None  # group -> context manager giving that group's Preboot path (entry.preboot_of)
    platform_support_path: str = PLATFORM_SUPPORT  # the running Mac's real file, passed to the stub (local source)
    copies_dir: str = COPIES_DEFAULT     # root-only copies of the source slot and the sealed slot(s)
    rollback_object: Optional[str] = None  # adopt: an older slot-capable object to rebind to the stub as its rollback
    placement: str = "gap"               # "container": the bundle is a member list (local_source --member-list), the stub is inside the running container
    kit_test: bool = False               # host tests only: bake the 1TR kit's test knobs (fillgen test=True)

    def __post_init__(self):
        if self.work_dir is None:
            self.work_dir = os.path.join(os.path.dirname(os.path.abspath(self.state_path)), WORK_NAME)
        if self.ops is None:
            self.ops = stub_mod.MacOps(self.run)
        if self.esp_ops is None:
            self.esp_ops = winprep.DiskutilOps(self.run)
        if self.read_gpt is None:
            self.read_gpt = lambda: accept.read_gpt(self.run, self.disk)


# ---- inputs, read-only ---------------------------------------------------------------------------------------------

def _private_dir(path):
    os.makedirs(path, mode=0o700, exist_ok=True)
    os.chmod(path, 0o700)
    return path


def _read(path, what):
    try:
        with open(path, "rb") as f:
            return f.read()
    except OSError as e:
        raise HookError("%s is not readable: %s" % (what, e))


def check_release_object(obj):
    """The release object must be the layout-3 size with its package header and an all-zero slot region (sealing refuses
    anything else; checked here so the refusal comes before any write)."""
    if len(obj) != step2gen.KC_SIZE:
        raise HookError("the release object has %d bytes, expected %d" % (len(obj), step2gen.KC_SIZE))
    if obj[step2gen.PKG_OFF:step2gen.PKG_OFF + 8] != b"OBFDPKG1":
        raise HookError("the release object has no OBFDPKG1 package header")
    import obslot
    off = accept.OBJECT_SLOT_OFF
    if any(obj[off:off + obslot.REGION_SIZE]):
        raise HookError("the release object's slot region is not all zero (not a release object)")


def _obpack():
    """tools/obpack.py in the repo, install/obpack.py in the release tarball, loaded by path."""
    import importlib.util
    for r in ("../../obpack.py", "../install/obpack.py"):
        p = os.path.normpath(os.path.join(HERE, r))
        if os.path.isfile(p):
            spec = importlib.util.spec_from_file_location("obpack_pkg", p)
            mod = importlib.util.module_from_spec(spec)
            spec.loader.exec_module(mod)
            return mod
    raise HookError("obpack is not part of this installer copy")


def _check_package(obj, empty_slot, what):
    ob = _obpack()
    at = step2gen.PKG_OFF
    try:
        ob.check_package(obj[at:at + ob.PKG_SIZE], None, step2gen.KC_SIZE, empty_slot)
    except ob.Refused as e:
        raise HookError("%s: obpack verify refused: %s" % (what, e))


def check_rollback_object(raw, manifest):
    """The rollback object of an adopt install: an older object that supports the install slot (OBSLOT01). Returns (the object with its
    slot region zeroed, its manifest entry). Constants-enforced objects (no slot) refuse once the stub exists, so they are refused here.
    The manifest lists the allowed rollback objects by md5 of the zeroed form, with the slot versions each one parses."""
    import obslot
    ob = _obpack()
    if len(raw) != step2gen.KC_SIZE:
        raise HookError("the rollback object has %d bytes, expected %d (a pre-slot object has no install slot support: "
                        "constants-enforced objects refuse once the stub exists)" % (len(raw), step2gen.KC_SIZE))
    at = step2gen.PKG_OFF
    try:
        ob.check_package(raw[at:at + ob.PKG_SIZE], None, step2gen.KC_SIZE)
    except ob.Refused as e:
        raise HookError("the rollback object does not support the install slot (OBSLOT01): %s; constants-enforced objects refuse "
                        "once the stub exists" % e)
    off = accept.OBJECT_SLOT_OFF
    zeroed = raw[:off] + bytes(obslot.REGION_SIZE) + raw[off + obslot.REGION_SIZE:]
    md5 = hashlib.md5(zeroed).hexdigest()
    entries = manifest.get("rollback_objects")
    if not isinstance(entries, list):
        raise HookError("the manifest lists no rollback_objects: a rollback object is only taken from the signed list")
    for e in entries:
        if isinstance(e, dict) and e.get("md5") == md5:
            sv = e.get("slot_versions")
            if not isinstance(sv, list) or not sv or any(v not in (1, 2) for v in sv):
                raise HookError("the manifest entry for rollback object %s has no valid slot_versions" % md5)
            return zeroed, e
    raise HookError("rollback object md5 %s (slot region zeroed) is not in the manifest's rollback_objects" % md5)


def seal_rollback(prep, gpt, new_vgid, install_id, keyset, line, out=print):
    """Seal the rollback object to the stub's group with the main object's new install id; returns (sealed bytes, record)."""
    zeroed, entry = prep.rollback
    allowed = entry["slot_versions"]
    try:
        fields = seal.build_adopt(prep.adopt_slot, gpt, new_vgid, install_id=install_id, tp=None, n1=None, max_version=max(allowed), out=out)
        if fields["version"] not in allowed:
            raise seal.SealError("the rollback slot would be version %d, the manifest allows %s" % (fields["version"], allowed))
        sealed, rec = seal.finish(zeroed, fields, gpt, keyset, line)
    except seal.SealError as e:
        raise HookError("rollback seal refused: %s" % e)
    _check_package(sealed, False, "the sealed rollback object")
    return sealed, rec


def _find_dir(*rels):
    for r in rels:
        p = os.path.normpath(os.path.join(HERE, r))
        if os.path.isdir(p):
            return p
    raise HookError("obfwextract is not part of this installer copy")


def extract_firmware(bundle, board, build, manifest_path, outdir, out=print, preboot=None):
    """tp-mtfw.bin and n1-ftab.bin from the pinned bundle (or, with `preboot`, the running group's Preboot directory),
    only on an allow-list hit (obfwextract's own rule)."""
    sys.path.insert(0, _find_dir("../../obfwextract", "../obfwextract"))
    import obfwextract
    msgs = []
    _private_dir(outdir)
    where = ["--preboot", preboot] if preboot else ["--bundle", bundle]
    rc = obfwextract.main(where + ["--board", board, "--out", outdir, "--allow", manifest_path, "--macos-build", build])
    if rc != 0:
        raise HookError("firmware extraction from the bundle was refused or incomplete (exit %s); the digests of the sources must be in the "
                        "signed manifest's firmware_allow for build %s" % (rc, build))
    tp = _read(os.path.join(outdir, "tp-mtfw.bin"), "the trackpad blob")
    n1 = _read(os.path.join(outdir, "n1-ftab.bin"), "the N1 firmware")
    return tp, n1


def ensure_bundle(ctx, manifest):
    """The directory with stub-bundle.json: the given one, else the pinned build fetched from the manifest's device entry."""
    if ctx.bundle_dir:
        if not os.path.isfile(os.path.join(ctx.bundle_dir, "stub-bundle.json")):
            raise HookError("%s has no stub-bundle.json" % ctx.bundle_dir)
        return ctx.bundle_dir
    out = _private_dir(os.path.join(ctx.work_dir, "bundle"))
    if os.path.isfile(os.path.join(out, "stub-bundle.json")):
        return out
    try:
        b = restore_bundle.select(manifest.get("devices"), ctx.si)
        tr = ctx.transport or urlcache.UrllibTransport()
        z = urlcache.RemoteZip(b.url, tr)
        bm_path = os.path.join(out, "BuildManifest.plist")
        z.fetch("BuildManifest.plist", bm_path)
        bm = restore_bundle.load_build_manifest(out)
        b = restore_bundle.select(manifest.get("devices"), ctx.si, bm)  # again, now with the identity check
        req, opt = restore_bundle.members_for(bm, b)
        restore_bundle.fetch(b, out, req, tr, manifest.get("firmware_allow"), opt, zipfile=z)
    except (restore_bundle.BundleError, urlcache.ZipError, OSError, KeyError) as e:
        raise HookError("the pinned restore bundle is not available: %s" % e)
    return out


def read_admin(ctx):
    """AdminUserRecoveryInfo.plist of the running macOS (its Preboot volume, root only) and the FileVault users."""
    vg = (ctx.si.chosen_preboot_uuid or "").upper()
    if not vg:
        raise HookError("the running volume group is unknown")
    data = _read(os.path.join(ctx.preboot, vg, ADMIN_REL), "the running macOS's AdminUserRecoveryInfo.plist")
    fv = ()
    if ctx.si.filevault:
        r = ctx.run(["fdesetup", "list"], capture_output=True)
        if r.returncode == 0:
            fv = tuple(sorted({ln.split(",", 1)[0].strip() for ln in (r.stdout or b"").decode("utf-8", "replace").splitlines()
                               if ln.strip()}))
    return stub_mod.AdminInfo(ctx.si.console_user, data, fv)


def adopt_source(ctx):
    """(parsed slot, raw slot region) of the install in group `ctx.adopt`, read from its installed object (by the policy's coih)."""
    g = osenum.find_openboot(ctx.groups, ctx.adopt)
    if g is None:
        raise HookError("no volume group %s to adopt" % ctx.adopt)
    import obslot
    try:
        with (ctx.preboot_for(g) if ctx.preboot_for else contextlib.nullcontext(ctx.preboot)) as pre:
            raw = accept.read_slot_raw(entry.installed_object(g.vgid, g.coih_words, pre))
    except (entry.EntryError, accept.Refused, OSError) as e:
        raise HookError("the adopt source %s cannot be read: %s" % (ctx.adopt, e))
    slot = obslot.parse(raw)
    if isinstance(slot, str):
        raise HookError("the slot of the adopt source %s is unreadable (%s)" % (ctx.adopt, slot))
    if slot["mode"] == 0:
        raise HookError("the slot of the adopt source %s is read-only (mode 0): nothing to adopt" % ctx.adopt)
    return slot, bytes(raw)


def _check_adopt_esp(ctx, src, n1):
    """Reads before writes: the adopted area has exactly one ESP in the live table, and that ESP already holds the digest-named N1
    file this bundle pins (mounted read-only, hashed, nothing written). Refuses here, before the stub is created; the same check
    runs again after the write (`_winprep_adopt`) as a recheck."""
    try:
        esp = seal.area_esp(ctx.read_gpt(), (src["area_first"], src["area_last"]))
    except seal.SealError as e:
        raise HookError("the adopted area has no usable ESP: %s" % e)
    try:
        winprep.verify_pin(esp.unique, hashlib.sha256(n1).hexdigest(), ctx.esp_ops, ctx.run, ctx.disk, ctx.out)
    except (winprep.WinprepError, devmap.DevmapError) as e:
        raise HookError("adopt: %s" % e)


def check_member_list(ctx, bundle, rec, admin):
    """The bundle's kind must match the placement (a member list holds digests, no files; an export holds the files), and a member list
    must be the running group's, still current (admin plist), and complete enough for the kit and the System volume: read now, before
    the first write."""
    is_list = rec.get("placement") == "container" or isinstance(rec.get("member_digests"), dict)
    if ctx.placement != "container":
        if is_list:
            raise HookError("this bundle is a member list (container placement); give --placement container, or a bundle that holds the files")
        return
    if not (rec.get("placement") == "container" and isinstance(rec.get("member_digests"), dict) and rec["member_digests"]):
        raise HookError("the bundle is not a member list made by `local_source.py --member-list`; container placement does not copy files")
    src = (ctx.si.chosen_preboot_uuid or "").upper()
    if not src or rec.get("source") != "local:" + src:
        raise HookError("the member list was made from %s, not from the running group %s" % (rec.get("source"), src or "?"))
    for need in ("base", "admin", "symlinks", "bm_md5", "build", "version"):
        if need not in rec:
            raise HookError("the member list has no %r" % need)
    if not isinstance(rec["admin"], dict) or rec["admin"].get("md5") != _md5(admin.plist_bytes):
        raise HookError("the admin recovery plist changed since the member list was made; run `local_source.py --member-list` again")
    for rel in ("BuildManifest.plist", "SystemVersion.plist", os.path.join("usr", "standalone", "bootcaches.plist")):
        if not os.path.isfile(os.path.join(bundle, rel)):
            raise HookError("the member list directory has no %s" % rel)


def prepare(ctx):
    """Check and read every input of the install. Reads only; refuses with HookError before the first write."""
    if not ctx.release_dir:
        raise HookError("no release directory (--local <dir> with openboot.bin and manifest.json)")
    mpath = os.path.join(ctx.release_dir, "manifest.json")
    try:
        manifest = json.loads(_read(mpath, "manifest.json"))
    except ValueError as e:
        raise HookError("manifest.json is not JSON: %s" % e)
    obj = _read(os.path.join(ctx.release_dir, OBJECT_NAME), OBJECT_NAME)
    check_release_object(obj)
    keyset = ctx.keyset or manifest.get("secureboot_keyset")
    if not isinstance(keyset, str) or not keyset or not re.match(r"^[A-Za-z0-9._=: -]{1,128}$", keyset):
        raise HookError("the Secure Boot key-set id is unknown (the manifest has no secureboot_keyset; give --keyset)")
    if ctx.placement == "container" and not ctx.bundle_dir:
        raise HookError("container placement needs --bundle <dir>: the member list made by `local_source.py --member-list` (nothing is fetched for it)")
    bundle = ensure_bundle(ctx, manifest)
    with open(os.path.join(bundle, "stub-bundle.json")) as f:
        rec = json.load(f)
    admin = read_admin(ctx)
    try:
        stub_mod.check_admin(admin, ctx.out)
    except stub_mod.StubError as e:
        raise HookError(str(e))
    check_member_list(ctx, bundle, rec, admin)
    source = rec.get("source", "") if isinstance(rec.get("source", ""), str) else ""
    pre_dir, ps = None, None
    if source.startswith("local:"):  # exported from the running group: its own Preboot has the firmware, its own file is the platform list
        vg = (ctx.si.chosen_preboot_uuid or "").upper()
        if not vg or source[len("local:"):].upper() != vg:
            raise HookError("the bundle was exported from group %s, not the running one" % source[len("local:"):])
        pre_dir = os.path.join(ctx.preboot, vg)
        try:
            ps = stub_mod.check_platform_support(_read(ctx.platform_support_path, "the running PlatformSupport.plist"))
        except stub_mod.StubError as e:
            raise HookError(str(e))
    tp, n1 = extract_firmware(bundle, ctx.board, rec["build"], mpath, os.path.join(ctx.work_dir, "fw"), ctx.out, preboot=pre_dir)
    src, src_raw = (None, b"")
    if ctx.adopt:
        src, src_raw = adopt_source(ctx)
        if src.get("tp") and src["tp"] != tp:  # the main object takes its trackpad blob from the slot: it must be this build's
            raise HookError("the trackpad blob of the pinned bundle differs from the one in the adopt source's slot; "
                            "the slot's blob would be carried into the new install, so nothing is written")
        _check_adopt_esp(ctx, src, n1)
    rollback = None
    if ctx.rollback_object:
        if not ctx.adopt:
            raise HookError("--rollback-object belongs to `install --adopt`")
        rollback = check_rollback_object(_read(ctx.rollback_object, "the rollback object"), manifest)
    icon = b""
    for cand in (os.path.join(HERE, "..", "logo.icns"), os.path.join(HERE, "..", "..", "obinstall", "logo.icns")):
        if os.path.isfile(cand):
            icon = _read(cand, "logo.icns")
            break
    ctx.prepared = Prepared(obj, tp, n1, bundle, rec["build"], rec["version"], admin, keyset, manifest, icon, src, src_raw, rollback, source, ps)
    ctx.out("prepared: object %s, bundle build %s, key set %s, trackpad blob %d bytes, N1 %d bytes" %
            (hashlib.sha256(obj).hexdigest()[:12], rec["build"], keyset, len(tp), len(n1)))
    return ctx.prepared


# ---- helpers on the recorded state ----------------------------------------------------------------------------------

def _need_partitioned(state_path):
    st = state_mod.load(state_path)
    p = st.get("partition")
    if not p or p.get("status") != "complete":
        raise HookError("stage 1 partitioning is not complete; run it first")
    return st, p


def _created_guid(p, name):
    c = p.get("created", {}).get(name)
    return bytes.fromhex(c["guid"]) if c else None


def guid_text(b):
    return str(uuid.UUID(bytes_le=bytes(b))).upper()


def container_of_store(run, disk, store_guid):
    """The synthesized container reference whose physical store is the partition with this GUID (resolved now)."""
    dev = devmap.resolve(store_guid, run, disk)
    r = run(["diskutil", "apfs", "list", "-plist"], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise HookError("diskutil apfs list failed")
    hits = [c for c in diskutil.parse_containers(r.stdout) if c.store == dev]
    if len(hits) != 1:
        raise HookError("%d containers have %s as their physical store (exactly one expected)" % (len(hits), dev))
    return hits[0].ref


def container_placement(p):
    """The container reference of a partition record made for placement "container" (the stub group lives inside an existing APFS
    container, no partition was made), else None. The record's `container_ref` is set by stage 1 (IC1); anything else is refused."""
    if not isinstance(p, dict) or p.get("placement") != "container":
        return None
    ref = p.get("container_ref")
    if not isinstance(ref, str) or not re.match(r"^disk[0-9]+$", ref):
        raise HookError("the partition record says placement container but has no valid container_ref")
    return ref


def _stub_container(ctx, p):
    ref = container_placement(p)
    if ref:
        return ref
    return container_of_store(ctx.run, ctx.disk, _created_guid(p, "stub"))


def container_stub_devs(ctx, container, inst):
    """(system dev, data dev) of an in-container stub, found by the VolumeUUIDs the install record holds (never by a device number or
    by asking `diskutil info` about the other volumes of the shared container)."""
    ids = [str(u).upper() for u in inst.get("stub_volume_uuids") or []]
    if len(ids) != 2:
        raise HookError("the install record has %d stub volume ids (two expected)" % len(ids))
    r = ctx.run(["diskutil", "apfs", "list", "-plist"], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise HookError("diskutil apfs list failed")
    cs = [c for c in diskutil.parse_containers(r.stdout) if c.ref == container]
    if len(cs) != 1:
        raise HookError("container %s is not known to diskutil" % container)
    by = {v.uuid.upper(): v for v in cs[0].volumes}
    if not all(u in by for u in ids):
        raise HookError("the stub volumes %s are not all in container %s" % (", ".join(ids), container))
    systems = [by[u].device for u in ids if "System" in by[u].roles]
    datas = [by[u].device for u in ids if "Data" in by[u].roles]
    if len(systems) != 1 or len(datas) != 1:
        raise HookError("the recorded stub volumes are not one System and one Data volume")
    return systems[0], datas[0]


def find_stub_volumes(run, vgid, container=None):
    """(system dev, data dev) of the volume group `vgid`: exactly one System and one Data volume, else HookError."""
    r = run(["diskutil", "apfs", "list", "-plist"], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise HookError("diskutil apfs list failed")
    # never query volumes of other containers (a locked one can hang `diskutil info`)
    conts = [c for c in diskutil.parse_containers(r.stdout) if not container or c.ref == container]
    try:
        # `diskutil apfs list` carries no group id on a real macOS (probe D7): vgroups asks `diskutil info` per System/Data volume
        g = vgroups.volume_groups(run, conts).get(vgid.upper(), {})
    except vgroups.VGroupError as e:
        raise HookError(str(e))
    sysv, data = g.get("systems", []), g.get("datas", [])
    if len(sysv) != 1 or len(data) != 1:
        raise HookError("volume group %s has %d System and %d Data volumes (one each expected)" % (vgid, len(sysv), len(data)))
    return sysv[0], data[0]


def adopted_record(ctx, prep, gpt):
    """What the stub's install borrows from the adopt source. Kept apart from esp_guid/log_guid/windows_guids: `remove` deletes by
    those, so nothing recorded here is ever a removal target."""
    slot = prep.adopt_slot
    area = (slot["area_first"], slot["area_last"])
    try:
        esp = seal.area_esp(gpt, area)
    except seal.SealError as e:
        raise HookError("the adopted area has no usable ESP: %s" % e)
    return {"from_vgid": str(ctx.adopt).upper(), "from_install_id": slot["install_id"].hex(), "area": list(area),
            "log_guid": guid_text(slot["log_guid"]) if any(slot["log_guid"]) else None, "esp_guid": guid_text(esp.unique)}


# ---- ob:build-stub ---------------------------------------------------------------------------------------------------

CONTAINER_PARTIAL_KEYS = ("pending_volume", "partial")


def _build_stub_container(ctx, st, p, container):
    """Container placement: D and S in the running container (stub.build_system), recorded in the container-mode shape `remove` takes
    (placement, container_ref, stub_volume_uuids, vgid, adopted; never created/stub_store_guid/esp_guid/log_guid/windows_guids)."""
    prep = ctx.prepared
    if not ctx.adopt:
        raise HookError("container placement needs --adopt (the stub takes over an installed object's window)")
    inst = st.get("install", {})
    if st.get("stub_built") and inst.get("vgid"):
        sysdev, datadev = container_stub_devs(ctx, container, inst)
        ctx.out("resuming: the stub %s is already built" % inst["vgid"])
        vol = ctx.ops.volume(sysdev)
        ctx.stub = stub_mod.Stub(inst["vgid"], sysdev, datadev, "", inst.get("stub_system_uuid", ""), inst.get("stub_data_uuid", ""))
        return ctx.stub
    if inst.get("stub_volume_uuids") or inst.get("pending_volume"):
        raise HookError("an earlier run left stub volumes %s (pending %r) without a complete group: remove them first "
                        "(`remove --stub-only` deletes exactly the recorded volumes); nothing was created" % (inst.get("stub_volume_uuids"), inst.get("pending_volume")))
    ids = []
    # known before the first addVolume: recorded with the first command, so a crash leaves a record `remove` can act on (`partial`:
    # delete only the recorded VolumeUUIDs; the group id is not known until S exists)
    adopted = adopted_record(ctx, prep, ctx.read_gpt())

    def record(event, **kw):
        cur = state_mod.load(ctx.state_path).get("install", {})
        if event == "creating":
            cur = dict(cur, placement="container", container_ref=container, pending_volume=kw["name"], adopted=adopted, partial=True)
        else:
            ids.append(kw["uuid"])
            cur = dict(cur, placement="container", container_ref=container, stub_volume_uuids=list(ids), adopted=adopted, partial=True)
            cur.pop("pending_volume", None)
        state_mod.update(ctx.state_path, install=cur)
    others = [g.vgid for g in ctx.groups] + [ctx.si.chosen_preboot_uuid or ""]
    ctx.out("building the stub volumes (Data, System) in the running container %s" % container)
    s = stub_mod.build_system(container, prep.bundle, prep.admin, ctx.ops, ctx.out, name=partition.APFS_VOLUME_NAME, icon=prep.icon,
                              chip_id=ctx.si.chip_id, board_id=ctx.si.board_id, platform_support=prep.platform_support,
                              forbid_groups=[o for o in others if o], record=record)
    rec = {"placement": "container", "container_ref": container, "stub_volume_uuids": [s.data_uuid, s.system_uuid],
           "stub_data_uuid": s.data_uuid, "stub_system_uuid": s.system_uuid, "vgid": s.vgid,
           "adopted": adopted}
    if p.get("container_store_guid"):
        rec["container_store_guid"] = p["container_store_guid"]
    old = state_mod.load(ctx.state_path).get("install", {})
    rec.update({k: v for k, v in old.items() if k not in rec and k not in CONTAINER_PARTIAL_KEYS})
    state_mod.update(ctx.state_path, install=rec)
    state_mod.mark(ctx.state_path, "stub_built")
    ctx.stub = s
    return s


def build_stub(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        prep = ctx.prepared
        if prep is None:
            raise HookError("internal: prepare() did not run")
        container = container_placement(p)
        if container:
            try:
                return _build_stub_container(ctx, st, p, container)
            except stub_mod.StubError as e:
                raise HookError(str(e))
        inst = st.get("install", {})
        if st.get("stub_built") and inst.get("vgid"):
            sysdev, datadev = find_stub_volumes(ctx.run, inst["vgid"], _stub_container(ctx, p))
            ctx.out("resuming: the stub %s is already built" % inst["vgid"])
            vol = ctx.ops.volume(sysdev) if hasattr(ctx.ops, "volume") else None
            ctx.stub = stub_mod.Stub(inst["vgid"], sysdev, datadev, os.path.join(vol.path, "") if vol else "")
            return ctx.stub
        store = _created_guid(p, "stub")
        if store is None:
            raise HookError("the partitioning recorded no stub partition")
        container = container_of_store(ctx.run, ctx.disk, store)
        ctx.out("building the stub volumes in %s" % container)
        s = stub_mod.build(container, prep.bundle, prep.admin, ctx.ops, ctx.out, name=partition.APFS_VOLUME_NAME,
                           icon=prep.icon, chip_id=ctx.si.chip_id, board_id=ctx.si.board_id, platform_support=prep.platform_support)
        rec = {"vgid": s.vgid, "stub_store_guid": guid_text(store)}
        for nm, key in (("esp", "esp_guid"), ("log", "log_guid")):
            g = _created_guid(p, nm)
            if g is not None:
                rec[key] = guid_text(g)
        rec["windows_guids"] = [guid_text(_created_guid(p, n)) for n in ("msr", "basic", "winre") if _created_guid(p, n)]
        if ctx.adopt:
            rec["adopted"] = adopted_record(ctx, prep, ctx.read_gpt())
        old = st.get("install", {})
        rec.update({k: v for k, v in old.items() if k not in rec})
        state_mod.update(ctx.state_path, install=rec)
        state_mod.mark(ctx.state_path, "stub_built")
        ctx.stub = s
        return s
    return hook


# ---- ob:fill-slot ----------------------------------------------------------------------------------------------------

def _write_private(path, data):
    _private_dir(os.path.dirname(path))
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    with os.fdopen(fd, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.replace(tmp, path)


def sealed_paths(ctx):
    return os.path.join(ctx.work_dir, "sealed.macho"), os.path.join(ctx.work_dir, "seal.json")


def adopt_record(ctx):
    """What the hand-off guard needs about the adopt source: ids and the root-only slot copy stage 1 saved."""
    st = state_mod.load(ctx.state_path)
    ad = (st.get("install") or {}).get("adopted") or {}
    return {"from_vgid": ad.get("from_vgid", str(ctx.adopt).upper()), "from_install_id": ad.get("from_install_id", ""),
            "source_slot": os.path.join(ctx.copies_dir, ADOPT_SOURCE_COPY)}


def adopt_accept(ctx, ask):
    """End of adopt stage 1 (after the step 2 staging): accept the Apple set, which now holds the new stub entry, for the adopt
    source's install: typed `accept`, the value written and read back by name. Returns run_accept's code (0 = stored)."""
    import obslot
    rec = adopt_record(ctx)
    try:
        raw = _read(rec["source_slot"], "the adopt source slot copy")
    except HookError as e:
        ctx.out("REFUSED: %s" % e)
        return 2
    slot = obslot.parse(raw)
    if isinstance(slot, str) or slot.get("empty"):
        ctx.out("REFUSED: the adopt source slot copy is unreadable")
        return 2
    return accept.run_adopt_accept(ctx.run, ask, ctx.out, slot, ctx.read_gpt())


def rollback_sealed_path(ctx):
    return os.path.join(ctx.work_dir, "rollback-sealed.macho")


def _save_adopt_copies(ctx, prep, sealed, rec):
    """Root-only copies (0600) for a later re-adopt or rollback: the source slot as it was, and the slot just sealed."""
    _write_private(os.path.join(ctx.copies_dir, ADOPT_SOURCE_COPY), prep.adopt_raw)
    off = seal.OBJECT_SLOT_OFF
    import obslot
    _write_private(os.path.join(ctx.copies_dir, "sealed-slot-%s.bin" % rec["install_id8"]), sealed[off:off + obslot.REGION_SIZE])
    ctx.out("adopt: source slot and sealed slot saved under %s" % ctx.copies_dir)


def fill_slot(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        inst = st.get("install", {})
        vgid = inst.get("vgid")
        if not (st.get("stub_built") and vgid):
            raise HookError("the stub is not built; the slot cannot be sealed to a volume group that does not exist")
        sp, jp = sealed_paths(ctx)
        if st.get("slot_filled") and os.path.isfile(sp) and os.path.isfile(jp):
            with open(jp) as f:
                rec = json.load(f)
            rb_ok = not (ctx.adopt and ctx.prepared and ctx.prepared.rollback) or (
                "rollback" in rec and os.path.isfile(rollback_sealed_path(ctx))
                and hashlib.md5(_read(rollback_sealed_path(ctx), "the sealed rollback object")).hexdigest() == rec["rollback"]["md5"])
            if rb_ok and hashlib.md5(_read(sp, "the sealed object")).hexdigest() == rec.get("md5"):
                ctx.out("resuming: the slot is already sealed (md5 %s)" % rec["md5"])
                return rec
        prep = ctx.prepared
        gpt = ctx.read_gpt()
        plan = partition.PartPlan.from_dict(p["plan"])
        esp, log = _created_guid(p, "esp"), _created_guid(p, "log")
        line = "sb: keyset %s" % prep.keyset
        if ctx.adopt:
            if prep.adopt_slot is None or plan.area is None:
                raise HookError("internal: the adopt source slot was not read")
            if tuple(plan.area) != (prep.adopt_slot["area_first"], prep.adopt_slot["area_last"]):
                raise HookError("the planned area is not the adopt source's; nothing sealed")
            try:  # D-L2: a new install id; the new group's VGID; the carried window; the N1 pin of the release object's file
                fields = seal.build_adopt(prep.adopt_slot, gpt, uuid.UUID(vgid).bytes_le, tp=prep.tp, n1=prep.n1, max_version=2,
                                          out=lambda t: ctx.out("adopt: " + t),
                                          expect_added=[] if container_placement(p) else [_created_guid(p, "stub")])
                sealed, rec = seal.finish(prep.obj, fields, gpt, prep.keyset, line)
            except seal.SealError as e:
                raise HookError("adopt seal refused: %s" % e)
            ctx.out("adopt: window %d-%d + log %d-%d from install %s (%s)" % (
                fields["area_first"], fields["area_last"], fields["log_first"], fields["log_last"],
                prep.adopt_slot["install_id"].hex()[:8], str(ctx.adopt).upper()))
            _save_adopt_copies(ctx, prep, sealed, rec)
            if prep.rollback:  # same new install id and VGID, the rollback's own slot version
                rb, rrec = seal_rollback(prep, gpt, uuid.UUID(vgid).bytes_le, bytes.fromhex(rec["install_id"]), prep.keyset, line,
                                         out=lambda t: ctx.out("rollback: " + t))
                _write_private(rollback_sealed_path(ctx), rb)
                off = seal.OBJECT_SLOT_OFF
                import obslot
                _write_private(os.path.join(ctx.copies_dir, "sealed-slot-%s-rollback.bin" % rrec["install_id8"]), rb[off:off + obslot.REGION_SIZE])
                rec["rollback"] = dict(md5=rrec["md5"], slot_version=rrec["slot_version"], install_id8=rrec["install_id8"])
                ctx.out("rollback: rebound object sealed (slot v%d, install %s, md5 %s)" % (rrec["slot_version"], rrec["install_id8"], rrec["md5"]))
        elif esp is None or plan.area is None:
            raise HookError("the partitioning recorded no ESP or area")
        elif ctx.sealer is not None:
            sealed, rec = ctx.sealer(prep, gpt, vgid, plan.area, log, esp)
        else:
            fields = seal.build_fresh(gpt, uuid.UUID(vgid).bytes_le, plan.area, log, prep.tp, prep.n1, esp, bytes(16), bytes(8),
                                      no_nguid=True)
            sealed, rec = seal.finish(prep.obj, fields, gpt, prep.keyset, line)
        rec = dict(rec, keyset_line=line)
        if ctx.adopt:
            state_mod.update(ctx.state_path, install=dict(state_mod.load(ctx.state_path).get("install", {}), install_id=rec["install_id"]))
        _write_private(sp, sealed)
        _write_private(jp, json.dumps(rec, indent=1, sort_keys=True).encode())
        ctx.out("sealed: install %s md5 %s sha256 %s (compare out of band)" % (rec["install_id8"], rec["md5"], rec["sha256"]))
        ctx.out("sealed: %s" % rec["window_line"])
        state_mod.mark(ctx.state_path, "slot_filled")
        return rec
    return hook


# ---- ob:winprep --------------------------------------------------------------------------------------------------------

BACKUP_ESP_FILES = ("gpt-head.bin", "gpt-tail.bin", "objects.txt")  # plus diskutil-*.plist and bputil-*.txt; never nvram.txt (review M4)


def esp_backup_files(st):
    """The backup files that may go to the Windows-writable ESP: GPT, diskutil and bputil dumps, object md5s. Not `nvram -p`."""
    rec = st.get("backup") or {}
    d = rec.get("dir")
    out = {}
    for name in sorted(rec.get("files", {})):
        if not (name in BACKUP_ESP_FILES or name.startswith(("diskutil-", "bputil-"))):
            continue
        if d and os.path.isfile(os.path.join(d, name)):
            with open(os.path.join(d, name), "rb") as f:
                out["backup-" + name] = f.read()
    return out


def nvram_previous(run, names):
    """{name: current value text or None} read by full GUID:name key (nvram -p does not list a non-Apple GUID, FACTS W8)."""
    import nvkey
    prev = {}
    for n in names:
        r = run(["nvram", nvkey.key(n)], capture_output=True)
        if r.returncode == 0:
            prev[n] = (r.stdout or b"").decode("utf-8", "replace").strip().split("\t", 1)[-1]
        else:
            prev[n] = None
    return prev


def _winprep_adopt(ctx, st, rec, jp):
    """Adopt mode: the Windows ESP belongs to the adopted install. Mount it read-only, check that the digest-named N1 file the new
    slot pins is there, write nothing (no files, no repair copy, no NVRAM: the adopted install's group owns the ob-* settings)."""
    ad = (st.get("install") or {}).get("adopted") or {}
    if not ad.get("esp_guid"):
        raise HookError("internal: the adopted ESP is not recorded")
    if not rec.get("n1_size") or not rec.get("n1_sha256"):
        raise HookError("the sealed slot pins no N1 firmware file, so the stub would run without Wi-Fi firmware")
    try:
        winprep.verify_pin(uuid.UUID(ad["esp_guid"]).bytes_le, rec["n1_sha256"], ctx.esp_ops, ctx.run, ctx.disk, ctx.out)
    except (winprep.WinprepError, devmap.DevmapError) as e:
        raise HookError("adopt: %s" % e)
    ctx.out("nvram: skipped (other install %s owns the ob-* settings)" % str(ad.get("from_vgid", ""))[:8])
    rec["nvram_skipped"] = True
    _write_private(jp, json.dumps(rec, indent=1, sort_keys=True).encode())
    state_mod.mark(ctx.state_path, "esp_prepared")
    return rec


def winprep_hook(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        if not st.get("slot_filled"):
            raise HookError("the slot is not sealed; the ESP is prepared after it")
        sp, jp = sealed_paths(ctx)
        with open(jp) as f:
            rec = json.load(f)
        prep = ctx.prepared
        if ctx.adopt:
            return _winprep_adopt(ctx, st, rec, jp)
        esp = _created_guid(p, "esp")
        files = {"seal.json": _read(jp, "seal.json")}
        files.update(esp_backup_files(st))
        inst = st.get("install", {})
        others = [g.vgid for g in ctx.groups if g.coih and g.vgid.upper() != str(inst.get("vgid", "")).upper()]
        names = ("ob-default", "ob-autoboot")
        prev = nvram_previous(ctx.run, names) if not others else {}
        done = winprep.run(esp, prep.n1, None, files, ctx.esp_ops, others[0] if others else None, ctx.run, ctx.repair_dir,
                           whole=ctx.disk, out=ctx.out, pin=rec["n1_sha256"])
        if done:
            rec["nvram"] = {"ob-default": "internal", "ob-autoboot": "0"}
            rec.pop("nvram_skipped", None)
            inst = dict(inst, nvram_set=prev)
            state_mod.update(ctx.state_path, install=inst)
        else:
            rec["nvram_skipped"] = True
        _write_private(jp, json.dumps(rec, indent=1, sort_keys=True).encode())
        state_mod.mark(ctx.state_path, "esp_prepared")
        return rec
    return hook


# ---- ob:write-step2 ----------------------------------------------------------------------------------------------------

def write_step2_hook(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        if not st.get("esp_prepared"):
            raise HookError("the ESP is not prepared yet")
        inst = st.get("install", {})
        vgid = inst["vgid"]
        sp, jp = sealed_paths(ctx)
        cont = container_placement(p)
        sysdev, _ = container_stub_devs(ctx, cont, inst) if cont else find_stub_volumes(ctx.run, vgid, _stub_container(ctx, p))
        vol = ctx.ops.volume(sysdev)
        prep = ctx.prepared
        ver = prep.version
        try:
            with open(jp) as f:
                rec = json.load(f)
            rbp = rollback_sealed_path(ctx) if rec.get("rollback") else None
            res = step2gen.stage_objects(vol.path, sp, vgid, ver + stub_mod.SUFFIX, ver, rbp, False, ctx.out, adopt=bool(ctx.adopt))
        except step2gen.Step2Error as e:
            raise HookError("step 2 could not be written: %s" % e)
        if rbp and res["rollback"] != rec["rollback"]["md5"]:
            raise HookError("the staged rollback object (md5 %s) is not the sealed one (%s)" % (res["rollback"], rec["rollback"]["md5"]))
        if res["object"] != rec["md5"]:
            raise HookError("the staged object (md5 %s) is not the sealed one (%s)" % (res["object"], rec["md5"]))
        state_mod.mark(ctx.state_path, "step2_written", object_md5=rec["md5"])
        shutil.rmtree(os.path.join(ctx.work_dir, "fw"), ignore_errors=True)  # firmware bytes do not stay in the work directory
        ctx.out("step 2 written: object md5 %s; write down the first 8 characters: %s" % (rec["md5"], rec["md5"][:8]))
        return res
    return hook


# ---- ob:write-1tr-kit ----------------------------------------------------------------------------------------------------

KIT_SUBDIR = ("OpenBoot", "1tr")
ONE_TR_STATE = "state.txt"          # written by fill.sh on the stub System volume once the 1TR fill has started


def _md5(b):
    return hashlib.md5(b).hexdigest()


def kit_inputs(ctx, st, p, container):
    """The values fillgen bakes into the 1TR kit, from the recorded install, the member list and the live volumes. Reads only."""
    inst = st.get("install", {})
    prep = ctx.prepared
    vgid = inst.get("vgid")
    ad = inst.get("adopted") or {}
    if not vgid or not ad.get("from_vgid"):
        raise HookError("the install record has no stub group or adopt source")
    bdir = prep.bundle
    rec = json.loads(_read(os.path.join(bdir, "stub-bundle.json"), "stub-bundle.json"))
    if rec.get("placement") != "container" or not isinstance(rec.get("member_digests"), dict):
        raise HookError("the bundle is not a local-source member list (run `local_source --member-list`): the 1TR kit needs digests, not copies")
    src = (ctx.si.chosen_preboot_uuid or "").upper()
    if not src or rec.get("source") != "local:" + src:
        raise HookError("the member list was made from group %s, not the running one" % str(rec.get("source"))[len("local:"):])
    admin_md5 = _md5(prep.admin.plist_bytes)
    if rec["admin"]["md5"] != admin_md5:
        raise HookError("the admin recovery plist changed since the member list was made; run `local_source --member-list` again")
    g = osenum.find_openboot(ctx.groups, ad["from_vgid"])
    if g is None:
        raise HookError("no volume group %s (the adopt source)" % ad["from_vgid"])
    try:
        with (ctx.preboot_for(g) if ctx.preboot_for else contextlib.nullcontext(ctx.preboot)) as pre:
            kc = entry.installed_object(g.vgid, g.coih_words, pre)
            kc_rel = os.path.relpath(kc, os.path.join(pre, g.vgid)).replace(os.sep, "/")
            kc_md5 = _md5(_read(kc, "the installed legacy kernelcache"))
    except (entry.EntryError, OSError) as e:
        raise HookError("the legacy installed object cannot be read: %s" % e)
    try:
        pb_uuid = ctx.ops.role_volume_uuid(container, "Preboot")
        rv_uuid = ctx.ops.role_volume_uuid(container, "Recovery")
        bc = plistlib.loads(_read(os.path.join(bdir, "usr", "standalone", "bootcaches.plist"), "bootcaches.plist"))
        rbp = stub_mod.restore_bundle_path(bc)
        full = plistlib.loads(_read(os.path.join(bdir, "BuildManifest.plist"), "BuildManifest.plist"))
        reduced = plistlib.dumps(stub_mod.reduced_manifest(full, ctx.si.chip_id, ctx.si.board_id), fmt=plistlib.FMT_XML)
    except (stub_mod.StubError, ValueError, plistlib.InvalidFileException) as e:
        raise HookError(str(e))
    members = [{"rel": k, "size": v["size"], "md5": v["md5"]} for k, v in sorted(rec["member_digests"].items())]
    b = rec["base"]
    return dict(stub_vgid=vgid, src_vgid=src, legacy_vgid=g.vgid, pb_uuid=pb_uuid, rv_uuid=rv_uuid, s_uuid=inst["stub_system_uuid"],
                d_uuid=inst["stub_data_uuid"], name_s=partition.APFS_VOLUME_NAME, name_d=partition.APFS_VOLUME_NAME + " - Data",
                build=rec["build"], rbp=rbp, members=members, links=dict(rec["symlinks"]),
                base={"src": b["src"], "dst": b["src"], "size": b["size"], "md5": b["md5"]},
                admin={"src": rec["admin"]["src"], "dst": rec["admin"]["src"], "size": rec["admin"]["size"], "md5": admin_md5},
                bm_md5=rec["bm_md5"], legacy_kc_rel=kc_rel, legacy_kc_md5=kc_md5, reduced_manifest=reduced,
                bundle_record=rec)


def write_kit(dest, files):
    """The kit files into `dest`, each through a .part file (fsynced) and a rename; an existing kit with the same fill.list is kept, a
    different one is replaced only while the 1TR fill has not started (no state.txt next to it). -> "written" | "kept"."""
    if os.path.isdir(dest):
        if os.path.exists(os.path.join(dest, ONE_TR_STATE)):
            raise HookError("the 1TR fill has started on this volume (%s exists): run `ob1tr.sh --undo` in 1TR before the kit is rewritten" % ONE_TR_STATE)
        try:
            if all(_read(os.path.join(dest, n), n) == data for n, data in files.items()):
                return "kept"
        except HookError:
            pass
    os.makedirs(dest, exist_ok=True)
    for n, data in sorted(files.items()):
        part = os.path.join(dest, n + ".part")
        fd = os.open(part, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o755 if n.endswith(".sh") else 0o644)
        with os.fdopen(fd, "wb") as f:
            f.write(data)
            f.flush()
            os.fsync(f.fileno())
        os.replace(part, os.path.join(dest, n))
    return "written"


def write_1tr_kit_hook(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        container = container_placement(p)
        if not container:
            raise HookError("the 1TR kit belongs to container placement")
        if not st.get("step2_written"):
            raise HookError("step 2 is not written yet; the 1TR kit is written after it")
        inst = st.get("install", {})
        sysdev, _ = container_stub_devs(ctx, container, inst)
        vol = ctx.ops.volume(sysdev)
        try:
            files = fillgen.kit_files(**kit_inputs(ctx, st, p, container), test=bool(getattr(ctx, "kit_test", False)))
        except fillgen.FillgenError as e:
            raise HookError("the 1TR kit cannot be generated: %s" % e)
        dest = os.path.join(vol.path, *KIT_SUBDIR)
        how = write_kit(dest, files)
        kid = _md5(files["fill.list"])
        state_mod.mark(ctx.state_path, "kit_written", kit_fill_list_md5=kid)
        ctx.out("1tr kit %s on the stub System volume (fill.list md5 %s, %d files, %d bytes); nothing was written under Preboot or Recovery" %
                (how, kid, len(files), sum(len(b) for b in files.values())))
        ctx.out("next, 1TR visit 1 (the power-hold recoveryOS): 'shutdown -h now', hold power, Options, Continue, log in, Utilities - Terminal:")
        ctx.out("    sh \"/Volumes/%s/OpenBoot/1tr/ob1tr.sh\"     (diskutil list | grep %s, diskutil mount <device> if it is not mounted)\n"
                "    it also tries step 2 from that 1TR: when that works there is no visit 2, otherwise it says what to do next. Either way the default boot "
                "ends on the legacy group; pick the new stub in the startup options until it has booted" %
                (partition.APFS_VOLUME_NAME, partition.APFS_VOLUME_NAME))
        return {"kit": dest, "fill_list_md5": kid}
    return hook


def make_hooks(ctx):
    """The hooks main hands to the stage 1 loop (without `ob:partition`, which entry.default_hooks adds)."""
    return {"ob:build-stub": build_stub(ctx), "ob:fill-slot": fill_slot(ctx), "ob:winprep": winprep_hook(ctx),
            "ob:write-step2": write_step2_hook(ctx), "ob:write-1tr-kit": write_1tr_kit_hook(ctx)}

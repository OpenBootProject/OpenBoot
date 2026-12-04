# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The real stage 1 hooks behind the planner's `ob:` actions (everything after the partitioning).

    prepare()         read-only: the release object, the pinned bundle, the firmware extract, the admin info and the key-set id are
                      all checked BEFORE the first disk write, so a missing input refuses with nothing changed
    ob:build-stub     D/S/B/R volumes in the stub container found from the recorded partition GUID, filled from the bundle
    ob:fill-slot      seal.py with the real VGID of the new System volume group, the area, the log, the ESP, the trackpad blob and the
                      N1 file, checked by the independent derive model against the live table
    ob:winprep        the digest-named N1 file and the install record on the ESP (found by GUID), NVRAM defaults for the only install
    ob:write-step2    the sealed object and step2.sh (baked digests) on the stub System volume
    ob:update-object  `update`: a new object sealed from the installed slot, staged with the installed one kept as the rollback

Every hook is resumable: what it finished is recorded in the state file (state.STAGES) and the next run re-derives the volumes from
the recorded VGID, never from a device name. Nothing here asks the user anything; the typed words are main.py's.
[SECURITY-CRITICAL: order of reads before writes, the sealed object that is staged. Opus review.]
"""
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
import devmap  # noqa: E402
import diskutil  # noqa: E402
import partition  # noqa: E402
import restore_bundle  # noqa: E402
import seal  # noqa: E402
import state as state_mod  # noqa: E402
import step2gen  # noqa: E402
import stub as stub_mod  # noqa: E402
import urlcache  # noqa: E402
import winprep  # noqa: E402

OBJECT_NAME = "openboot.bin"
PREBOOT = "/System/Volumes/Preboot"
ADMIN_REL = "var/db/AdminUserRecoveryInfo.plist"
WORK_NAME = "work"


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


def _find_dir(*rels):
    for r in rels:
        p = os.path.normpath(os.path.join(HERE, r))
        if os.path.isdir(p):
            return p
    raise HookError("obfwextract is not part of this installer copy")


def extract_firmware(bundle, board, build, manifest_path, outdir, out=print):
    """tp-mtfw.bin and n1-ftab.bin from the pinned bundle, only on an allow-list hit (obfwextract's own rule)."""
    sys.path.insert(0, _find_dir("../../obfwextract", "../obfwextract"))
    import obfwextract
    msgs = []
    _private_dir(outdir)
    rc = obfwextract.main(["--bundle", bundle, "--board", board, "--out", outdir, "--allow", manifest_path, "--macos-build", build])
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
    bundle = ensure_bundle(ctx, manifest)
    with open(os.path.join(bundle, "stub-bundle.json")) as f:
        rec = json.load(f)
    admin = read_admin(ctx)
    try:
        stub_mod.check_admin(admin, ctx.out)
    except stub_mod.StubError as e:
        raise HookError(str(e))
    tp, n1 = extract_firmware(bundle, ctx.board, rec["build"], mpath, os.path.join(ctx.work_dir, "fw"), ctx.out)
    icon = b""
    for cand in (os.path.join(HERE, "..", "logo.icns"), os.path.join(HERE, "..", "..", "obinstall", "logo.icns")):
        if os.path.isfile(cand):
            icon = _read(cand, "logo.icns")
            break
    ctx.prepared = Prepared(obj, tp, n1, bundle, rec["build"], rec["version"], admin, keyset, manifest, icon)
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


def _stub_container(ctx, p):
    return container_of_store(ctx.run, ctx.disk, _created_guid(p, "stub"))


def _info(run, dev):
    r = run(["diskutil", "info", "-plist", dev], capture_output=True)
    try:
        return plistlib.loads(r.stdout) if r.returncode == 0 and r.stdout else {}
    except Exception:
        return {}


def find_stub_volumes(run, vgid, container=None):
    """(system dev, data dev) of the volume group `vgid`: exactly one System and one Data volume, else HookError."""
    r = run(["diskutil", "apfs", "list", "-plist"], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise HookError("diskutil apfs list failed")
    sysv, data = [], []
    for c in diskutil.parse_containers(r.stdout):
        if container and c.ref != container:  # never query volumes of other containers (a locked one can hang `diskutil info`)
            continue
        for v in c.volumes:
            if not ({"System", "Data"} & set(v.roles)):
                continue
            # `diskutil apfs list` carries no group id on a real macOS (probe D7): ask `diskutil info` per System/Data volume
            grp = v.group or _info(run, v.device).get("APFSVolumeGroupID", "")
            if (grp or "").upper() != vgid.upper():
                continue
            if "System" in v.roles:
                sysv.append(v.device)
            if "Data" in v.roles:
                data.append(v.device)
    if len(sysv) != 1 or len(data) != 1:
        raise HookError("volume group %s has %d System and %d Data volumes (one each expected)" % (vgid, len(sysv), len(data)))
    return sysv[0], data[0]


# ---- ob:build-stub ---------------------------------------------------------------------------------------------------

def build_stub(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        prep = ctx.prepared
        if prep is None:
            raise HookError("internal: prepare() did not run")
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
                           version=prep.version, build_id=prep.build, icon=prep.icon)
        rec = {"vgid": s.vgid, "stub_store_guid": guid_text(store)}
        for nm, key in (("esp", "esp_guid"), ("log", "log_guid")):
            g = _created_guid(p, nm)
            if g is not None:
                rec[key] = guid_text(g)
        rec["windows_guids"] = [guid_text(_created_guid(p, n)) for n in ("msr", "basic", "winre") if _created_guid(p, n)]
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
            if hashlib.md5(_read(sp, "the sealed object")).hexdigest() == rec.get("md5"):
                ctx.out("resuming: the slot is already sealed (md5 %s)" % rec["md5"])
                return rec
        prep = ctx.prepared
        gpt = ctx.read_gpt()
        plan = partition.PartPlan.from_dict(p["plan"])
        esp, log = _created_guid(p, "esp"), _created_guid(p, "log")
        if esp is None or plan.area is None:
            raise HookError("the partitioning recorded no ESP or area")
        line = "sb: keyset %s" % prep.keyset
        if ctx.sealer is not None:
            sealed, rec = ctx.sealer(prep, gpt, vgid, plan.area, log, esp)
        else:
            fields = seal.build_fresh(gpt, uuid.UUID(vgid).bytes_le, plan.area, log, prep.tp, prep.n1, esp, bytes(16), bytes(8),
                                      no_nguid=True)
            sealed, rec = seal.finish(prep.obj, fields, gpt, prep.keyset, line)
        rec = dict(rec, keyset_line=line)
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


def winprep_hook(ctx):
    def hook(ac):
        st, p = _need_partitioned(ctx.state_path)
        if not st.get("slot_filled"):
            raise HookError("the slot is not sealed; the ESP is prepared after it")
        sp, jp = sealed_paths(ctx)
        with open(jp) as f:
            rec = json.load(f)
        prep = ctx.prepared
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
        sysdev, _ = find_stub_volumes(ctx.run, vgid, _stub_container(ctx, p))
        vol = ctx.ops.volume(sysdev)
        prep = ctx.prepared
        ver = prep.version
        try:
            res = step2gen.stage_objects(vol.path, sp, vgid, ver + stub_mod.SUFFIX, ver, None, False, ctx.out)
        except step2gen.Step2Error as e:
            raise HookError("step 2 could not be written: %s" % e)
        with open(jp) as f:
            rec = json.load(f)
        if res["object"] != rec["md5"]:
            raise HookError("the staged object (md5 %s) is not the sealed one (%s)" % (res["object"], rec["md5"]))
        state_mod.mark(ctx.state_path, "step2_written", object_md5=rec["md5"])
        shutil.rmtree(os.path.join(ctx.work_dir, "fw"), ignore_errors=True)  # firmware bytes do not stay in the work directory
        ctx.out("step 2 written: object md5 %s; write down the first 8 characters: %s" % (rec["md5"], rec["md5"][:8]))
        return res
    return hook


def make_hooks(ctx):
    """The hooks main hands to the stage 1 loop (without `ob:partition`, which entry.default_hooks adds)."""
    return {"ob:build-stub": build_stub(ctx), "ob:fill-slot": fill_slot(ctx), "ob:winprep": winprep_hook(ctx),
            "ob:write-step2": write_step2_hook(ctx)}

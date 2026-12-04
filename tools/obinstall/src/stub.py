# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# SPDX-FileCopyrightText: The Asahi Linux Contributors
"""Stub builder: the four APFS volumes iBoot needs in the stub container, filled from the pinned bundle.

Portions derived from the Asahi installer's src/stub.py (MIT, see NOTICE and LICENSES/MIT.txt): the volume layout (D, S grouped
with D, B, R), the restore bundle under Preboot/<VGID>/<bless2.RestoreBundlePath> with a one-identity BuildManifest, the symlink
from the System volume to it, the real SystemVersion.plist with " (stub)" added to ProductUserVisibleVersion only, the
.IAPhysicalMedia marker with AppName, and the rename choreography (prepare_for_bless / prepare_for_step2).
Everything that touches macOS goes through an injected `ops` object, so the tree logic runs on a plain directory in the host tests:

    ops.add_volume(container, name, role, group_with=None) -> Vol(dev, group, path)   path = where it is mounted
    ops.set_bootable(path)                                    the VolBootable flag of the System volume
    ops.immutable(path)                                       chflags schg

build() refuses before it creates anything when: it is asked for the legacy group, the admin users offered by the stub
recoveryOS do not include the console user, or the bundle is incomplete. It never touches the legacy group's volumes.
[SECURITY-CRITICAL: refusal order, admin-user gate, path confinement. Opus review.]
"""
import os
import plistlib
import re
import shutil
from dataclasses import dataclass

import restore_bundle
import urlcache

SUFFIX = " (stub)"
GUID_RE = re.compile(r"^[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$")
USER_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._ -]{0,62}$")
APP = "Finish Installation.app"
CORE_SERVICES = "System/Library/CoreServices"
BOOTCACHES = "usr/standalone/bootcaches.plist"
SKIP_RESTORE = ("stub-bundle.json", "BuildManifest.plist")   # the manifest is written reduced; the record stays in Preboot/<VGID>


class StubError(Exception):
    pass


@dataclass(frozen=True)
class AdminInfo:
    console_user: str
    plist_bytes: bytes  # AdminUserRecoveryInfo.plist of the running macOS, copied as is
    filevault_users: tuple = ()


@dataclass(frozen=True)
class Vol:
    dev: str
    group: str
    path: str


@dataclass(frozen=True)
class Stub:
    vgid: str
    system_dev: str
    data_dev: str
    preboot_dir: str


def parse_admin_users(plist_bytes):
    """User names a recoveryOS can offer, from AdminUserRecoveryInfo.plist. [ASSUMED format: a dict whose keys are user
    names, or whose values are dicts carrying a user name; to be confirmed against a real file on the M1.]"""
    try:
        d = plistlib.loads(plist_bytes)
    except Exception as e:
        raise StubError("AdminUserRecoveryInfo.plist is not a plist: %s" % e)
    if not isinstance(d, dict):
        raise StubError("AdminUserRecoveryInfo.plist is not a dictionary")
    names = []
    for k, v in d.items():
        if isinstance(v, dict):
            n = v.get("UserName") or v.get("name") or v.get("shortName") or k
        else:
            n = k
        if isinstance(n, str) and USER_RE.match(n):
            names.append(n)
    return tuple(sorted(set(names)))


def check_admin(admin, out=print):
    users = parse_admin_users(admin.plist_bytes)
    out("stub recoveryOS will offer these admin users: %s" % (", ".join(users) or "(none)"))
    if admin.console_user not in users:
        raise StubError("the console user %r is not among the admin users the stub recoveryOS will offer" %
                        admin.console_user)
    missing = [u for u in admin.filevault_users if u not in users]
    if missing:
        raise StubError("FileVault users not offered by the stub recoveryOS: %s" % ", ".join(missing))
    return users


def _put(root, rel, data, mode=0o644):
    urlcache.safe_member(rel)
    p = os.path.join(root, *rel.split("/"))
    ap, ar = os.path.abspath(p), os.path.abspath(root)
    if os.path.commonpath([ap, ar]) != ar or os.path.islink(os.path.dirname(ap)):
        raise StubError("path escapes the volume: %s" % rel)
    os.makedirs(os.path.dirname(p), exist_ok=True)
    with open(p, "wb") as f:
        f.write(data)
    os.chmod(p, mode)
    return p


def _plist(d):
    return plistlib.dumps(d, fmt=plistlib.FMT_XML)


def find_base_system(bundle):
    """The recoveryOS ramdisk member: the unique stub-bundle.json member whose name ends in BaseSystem.dmg."""
    import json
    with open(os.path.join(bundle, "stub-bundle.json")) as f:
        rec = json.load(f)
    c = [m for m in rec["members"] if m.endswith("BaseSystem.dmg")]
    if len(c) != 1:
        raise StubError("expected exactly one BaseSystem.dmg in the bundle, found %d" % len(c))
    return c[0]


def _load_plist(bundle, rel, what):
    p = os.path.join(bundle, *rel.split("/"))
    try:
        with open(p, "rb") as f:
            d = plistlib.load(f)
    except (OSError, ValueError, plistlib.InvalidFileException) as e:
        raise StubError("bundle member %s (%s) is missing or not a plist: %s" % (rel, what, e))
    if not isinstance(d, dict):
        raise StubError("bundle member %s (%s) is not a dictionary" % (rel, what))
    return d


def restore_bundle_path(bootcaches):
    """bless2.RestoreBundlePath of the bundle's bootcaches.plist: a relative path below Preboot/<VGID> and below the System volume."""
    b2 = bootcaches.get("bless2")
    rbp = b2.get("RestoreBundlePath") if isinstance(b2, dict) else None
    if not isinstance(rbp, str) or not rbp:
        raise StubError("bootcaches.plist has no bless2.RestoreBundlePath")
    try:
        urlcache.safe_member(rbp)
    except urlcache.ZipError:
        raise StubError("bless2.RestoreBundlePath is not a safe relative path: %r" % rbp)
    return rbp


def reduced_manifest(manifest, chip_id, board_id):
    """The BuildManifest with exactly one identity (the one members_for fetched for): the chip/board identity, else the only one."""
    ids = manifest.get("BuildIdentities", [])
    if chip_id is not None and board_id is not None:
        ids = restore_bundle.identities(manifest, chip_id, board_id)
        if not ids:
            raise StubError("the BuildManifest has no identity for chip 0x%x board 0x%x" % (chip_id, board_id))
        ident = restore_bundle.pick_identity(ids)
    elif len(ids) == 1:
        ident = ids[0]
    else:
        raise StubError("cannot choose a build identity without the chip and board ids")
    out = dict(manifest)
    out["BuildIdentities"] = [ident]
    return out


def platform_board_id(device_class):
    """The one place that turns a BuildManifest DeviceClass ('j716sap', lowercase) into the board-id spelling written to
    PlatformSupport.plist: 'J716sAP', the spelling of the device tree's target-type (first letter and the 'AP' suffix upper
    case, the variant letter inside stays lower case).
    [UNVERIFIED: no real Apple-silicon PlatformSupport.plist with a Mac board id has been captured (the running macOS 27.3
    file lists only VMM-x86_64); the spelling is taken from the ADT, not from the consumer. Change it here only.]"""
    dc = device_class.strip()
    if len(dc) > 3 and dc[1:-2].isalnum() and dc[-2:].lower() == "ap" and dc[0].isalpha() and dc[1].isdigit():
        return dc[0].upper() + dc[1:-2] + "AP"
    return dc


def board_ids_from_manifest(manifest, chip_id=None, board_id=None):
    """SupportedBoardIds derived from the BuildManifest: the DeviceClass of every identity (of this chip/board when given),
    spelled by platform_board_id, in manifest order, once each. Used when the running PlatformSupport.plist does not name
    the target board."""
    out = []
    for i in manifest.get("BuildIdentities", []):
        try:
            if chip_id is not None and board_id is not None and \
                    (int(str(i.get("ApChipID", "")), 0), int(str(i.get("ApBoardID", "")), 0)) != (chip_id, board_id):
                continue
        except ValueError:
            continue
        dc = i.get("Info", {}).get("DeviceClass")
        dc = platform_board_id(dc) if isinstance(dc, str) else dc
        if isinstance(dc, str) and dc and dc not in out:
            out.append(dc)
    return out


def check_platform_support(raw):
    """The running Mac's PlatformSupport.plist bytes, accepted when they are a plist dictionary (else StubError)."""
    try:
        d = plistlib.loads(raw)
    except (ValueError, plistlib.InvalidFileException) as e:
        raise StubError("PlatformSupport.plist is not a plist: %s" % e)
    if not isinstance(d, dict):
        raise StubError("PlatformSupport.plist is not a dictionary")
    return raw


def platform_support_names(raw, wanted):
    """True when the running file's SupportedBoardIds contains one of `wanted` (case-insensitive)."""
    ids = plistlib.loads(raw).get("SupportedBoardIds")
    if not isinstance(ids, list):
        return False
    have = {i.lower() for i in ids if isinstance(i, str)}
    return any(isinstance(w, str) and w.lower() in have for w in wanted)


def build(container, bundle, admin, ops, out=print, legacy=False, name="OpenBoot", icon=b"", finish_app=None, board_ids=(),
          base_system=None, chip_id=None, board_id=None, platform_support=None):
    """Create D/S/B/R in `container` and fill them like the Asahi stub. -> Stub.
    PlatformSupport.plist: `platform_support` (the running Mac's file, bytes) verbatim only when its SupportedBoardIds names
    the target board (the explicit `board_ids`, else the manifest's DeviceClass ids); otherwise (e.g. the running file lists
    only VMM-x86_64) `board_ids`, else the manifest's DeviceClass list. No board id at all is refused before anything is created."""
    if legacy:
        raise StubError("the stub builder never runs for the legacy group (--legacy-vgid)")
    if not name or "/" in name or "\0" in name:
        raise StubError("bad volume name")
    check_admin(admin, out)
    sb = os.path.join(bundle, "stub-bundle.json")
    if not os.path.isfile(sb):
        raise StubError("bundle has no stub-bundle.json (fetch it first)")
    base = base_system or find_base_system(bundle)
    urlcache.safe_member(base)
    base_src = os.path.join(bundle, *base.split("/"))
    if not os.path.isfile(base_src):
        raise StubError("bundle member missing: %s" % base)
    # everything the layout needs is read and checked before the first volume is created
    sysver = _load_plist(bundle, "SystemVersion.plist", "real SystemVersion")
    for k in ("ProductUserVisibleVersion", "ProductVersion", "ProductBuildVersion"):
        if not isinstance(sysver.get(k), str) or not sysver[k]:
            raise StubError("the bundle's SystemVersion.plist has no %s" % k)
    bc_path = os.path.join(bundle, *BOOTCACHES.split("/"))
    bc = _load_plist(bundle, BOOTCACHES, "bootcaches")
    with open(bc_path, "rb") as f:
        bc_bytes = f.read()
    rbp = restore_bundle_path(bc)
    for rel in ("RestoreVersion.plist",):
        if not os.path.isfile(os.path.join(bundle, rel)):
            raise StubError("bundle member missing: %s" % rel)
    full_manifest = _load_plist(bundle, "BuildManifest.plist", "BuildManifest")
    manifest = reduced_manifest(full_manifest, chip_id, board_id)
    ids = list(board_ids) or board_ids_from_manifest(full_manifest, chip_id, board_id)
    if platform_support is not None:
        check_platform_support(platform_support)
    if platform_support is not None and platform_support_names(platform_support, ids):
        ps_bytes = platform_support
    else:
        if not ids:
            raise StubError("no SupportedBoardIds for PlatformSupport.plist (the BuildManifest names no DeviceClass for this board)")
        ps_bytes = _plist({"SupportedBoardIds": ids, "SupportedModelProperties": []})

    data_volume = getattr(ops, "data_volume", None)
    data = data_volume(container, name + " - Data") if data_volume else ops.add_volume(container, name + " - Data", "D")
    system = ops.add_volume(container, name, "S", group_with=data.dev)
    preboot = ops.add_volume(container, "Preboot", "B")
    recovery = ops.add_volume(container, "Recovery", "R")
    vgid = system.group
    if not GUID_RE.match(vgid or ""):
        raise StubError("the System volume has no volume group id")
    vgid = vgid.upper()

    os.makedirs(os.path.join(data.path, "private", "var", "db", "dslocal"), exist_ok=True)

    # System volume: real SystemVersion (the suffix only in ProductUserVisibleVersion), bootcaches, marker with AppName
    shown = dict(sysver)
    shown["ProductUserVisibleVersion"] = sysver["ProductUserVisibleVersion"] + SUFFIX
    _put(system.path, CORE_SERVICES + "/SystemVersion.plist", _plist(shown))
    _put(system.path, CORE_SERVICES + "/PlatformSupport.plist", ps_bytes)
    _put(system.path, BOOTCACHES, bc_bytes)
    if icon:
        _put(system.path, ".VolumeIcon.icns", icon)
    _put(system.path, ".IAPhysicalMedia", _plist(marker_plist(sysver)))
    for rel, blob in sorted((finish_app or {}).items()):
        _put(system.path, APP + "/" + rel, blob, 0o755 if rel.endswith(".sh") else 0o644)
    ops.set_bootable(system.path)

    # Preboot: the restore bundle at Preboot/<VGID>/<RestoreBundlePath>, the bundle record next to it
    pdir = os.path.join(preboot.path, vgid)
    rdir = os.path.join(pdir, *rbp.split("/"))
    links = []
    for root, dirs, files in os.walk(bundle):
        dirs.sort()
        for n in dirs:   # a symlink to a directory is listed with the directories and not entered
            if os.path.islink(os.path.join(root, n)):
                links.append(os.path.join(root, n))
        for fn in sorted(files):
            src = os.path.join(root, fn)
            rel = os.path.relpath(src, bundle).replace(os.sep, "/")
            if os.path.islink(src):
                links.append(src)
                continue
            if rel == base or fn.endswith((".part", ".tmp")):
                continue
            with open(src, "rb") as f:
                data_bytes = f.read()
            if rel == "stub-bundle.json":
                _put(pdir, rel, data_bytes)
            elif rel == "BuildManifest.plist":
                _put(rdir, rel, _plist(manifest))
            else:
                _put(rdir, rel, data_bytes)
    for src in sorted(links):   # relative links that stay inside the bundle (a framework's Versions/Current), as links
        tgt = urlcache.relative_link_target(bundle, src)
        if tgt is None:
            raise StubError("bundle symlink %s is absolute or leaves the bundle" % os.path.relpath(src, bundle))
        dst = os.path.join(rdir, os.path.relpath(src, bundle))
        os.makedirs(os.path.dirname(dst), exist_ok=True)
        os.symlink(tgt, dst)
    info = _put(pdir, "var/db/AdminUserRecoveryInfo.plist", admin.plist_bytes, 0o600)
    ops.immutable(info)

    # the System volume reaches the restore bundle through a symlink (macOS < 12 bootability puts the apticket there)
    link = os.path.join(system.path, *rbp.split("/"))
    if os.path.lexists(link):
        raise StubError("%s exists on the new System volume" % link)
    os.makedirs(os.path.dirname(link), exist_ok=True)
    os.symlink(rdir, link)

    rdst = _put(os.path.join(recovery.path, vgid), "usr/standalone/firmware/arm64eBaseSystem.dmg", b"")
    shutil.copyfile(base_src, rdst)

    return Stub(vgid, system.dev, data.dev, pdir)


def marker_plist(sysver):
    """The .IAPhysicalMedia plist: recoveryOS opens `AppName` from this volume when SystemVersion.plist is absent."""
    return {"AppName": APP, "ProductBuildVersion": sysver["ProductBuildVersion"], "ProductVersion": sysver["ProductVersion"]}


# ---- the rename choreography (hand-off, step 2, update). All of it is plain renames on the System volume. ----------------------

def _marker_paths(system):
    cs = os.path.join(system, *CORE_SERVICES.split("/"))
    return (os.path.join(cs, "SystemVersion.plist"), os.path.join(cs, "SystemVersion-disabled.plist"),
            os.path.join(system, ".IAPhysicalMedia"), os.path.join(system, "IAPhysicalMedia-disabled.plist"))


def prepare_for_bless(system):
    """bless needs the System volume to look like an installed macOS: SystemVersion.plist present. Idempotent."""
    sv, sv_dis, _, _ = _marker_paths(system)
    if os.path.exists(sv):
        return
    if not os.path.exists(sv_dis):
        raise StubError("neither SystemVersion.plist nor SystemVersion-disabled.plist is on %s" % system)
    os.replace(sv_dis, sv)


def prepare_for_step2(system):
    """After bless: SystemVersion.plist out of the way and the marker enabled, so the picker offers the volume as install media.
    The marker is checked first, so a volume without one is left exactly as it was."""
    sv, sv_dis, iapm, iapm_dis = _marker_paths(system)
    if not os.path.exists(iapm) and not os.path.exists(iapm_dis):
        raise StubError("neither .IAPhysicalMedia nor IAPhysicalMedia-disabled.plist is on %s" % system)
    if os.path.exists(sv):
        os.replace(sv, sv_dis)
    elif not os.path.exists(sv_dis):
        raise StubError("neither SystemVersion.plist nor SystemVersion-disabled.plist is on %s" % system)
    if not os.path.exists(iapm):
        os.replace(iapm_dis, iapm)


def enable_marker(system):
    """`update`: the next 1TR visit needs the marker again (step 2 renamed it away). Returns True when it renamed something."""
    _, _, iapm, iapm_dis = _marker_paths(system)
    if os.path.exists(iapm):
        return False
    if not os.path.exists(iapm_dis):
        raise StubError("neither .IAPhysicalMedia nor IAPhysicalMedia-disabled.plist is on %s" % system)
    os.replace(iapm_dis, iapm)
    return True


class MacOps:
    """Real operations through diskutil, chflags and the APFS fsctl. Every device is looked up again right before use.

    The container made by `diskutil addPartition ... APFS` already holds one empty volume without a role (measured, FACTS W7). Like the
    Asahi installer it is turned into the Data volume (`changeVolumeRole`, `rename`) instead of being deleted. The VolBootable flag
    of the System volume is the APFS fsctl _IOWR('J', 'W', int32_t) with the value 1 (the call the Asahi installer documents for the
    same purpose; this is independent code); macOS 27's boot picker hides a volume without it."""
    APFSIOC_VOL_BOOTABLE = 0xC0000000 | (4 << 16) | (ord("J") << 8) | ord("W")  # IOC_INOUT | sizeof(int32_t) | 'J' | 'W'

    EMPTY_VOLUME_MAX = 64 << 20  # a fresh volume holds a few MB; more than this is somebody's data

    def __init__(self, run, fsctl=None):
        self.run = run
        self._fsctl = fsctl

    def _plist(self, argv):
        r = self.run(argv, capture_output=True)
        if r.returncode != 0 or not r.stdout:
            raise StubError("%s failed" % " ".join(argv[:3]))
        return plistlib.loads(r.stdout)

    def container_volumes(self, container):
        """[{DeviceIdentifier, Name, Roles, CapacityInUse}] of `diskutil apfs list -plist <container>`."""
        d = self._plist(["diskutil", "apfs", "list", "-plist", container])
        cs = [c for c in d.get("Containers", []) if c.get("ContainerReference") == container]
        if len(cs) != 1:
            raise StubError("container %s is not known to diskutil" % container)
        return list(cs[0].get("Volumes", []))

    def volume(self, dev):
        info = self._plist(["diskutil", "info", "-plist", dev])
        mp = info.get("MountPoint", "")
        if not mp:
            self.run(["diskutil", "mount", dev], capture_output=True)
            info = self._plist(["diskutil", "info", "-plist", dev])
            mp = info.get("MountPoint", "")
        if not mp:
            raise StubError("%s did not mount" % dev)
        return Vol(dev, info.get("APFSVolumeGroupID", ""), mp)

    def data_volume(self, container, name):
        """The Data volume: the fresh empty role-less volume of the new container turned into it, else a new one."""
        vols = self.container_volumes(container)
        if not vols:
            return self.add_volume(container, name, "D")
        v = vols[0]
        if len(vols) != 1 or v.get("Roles") or int(v.get("CapacityInUse", 0)) > self.EMPTY_VOLUME_MAX:
            raise StubError("the new container %s does not hold exactly one fresh empty volume (found %d); not touching it" %
                            (container, len(vols)))
        dev = v["DeviceIdentifier"]
        for argv in (["diskutil", "apfs", "changeVolumeRole", dev, "D"], ["diskutil", "rename", dev, name]):
            r = self.run(argv, capture_output=True)
            if r.returncode != 0:
                raise StubError("%s failed" % " ".join(argv[:4]))
        return self.volume(dev)

    def add_volume(self, container, name, role, group_with=None):
        argv = ["diskutil", "apfs", "addVolume", container, "apfs", name, "-role", role]
        if group_with:
            argv += ["-groupWith", group_with]
        r = self.run(argv, capture_output=True)
        out = (r.stdout or b"").decode("utf-8", "replace")
        if r.returncode != 0 and "Mounting APFS Volume" not in out:  # diskutil can fail spuriously after the volume was made
            raise StubError("addVolume %s failed: %s" % (role, ((r.stderr or b"") + (r.stdout or b"")).decode("utf-8", "replace").strip()[-300:]))
        names = [v for v in self.container_volumes(container) if v.get("Name") == name and role_name(role) in (v.get("Roles") or [])]
        if len(names) != 1:
            raise StubError("addVolume %s: the new volume is not in the container (%d found)" % (role, len(names)))
        return self.volume(names[0]["DeviceIdentifier"])

    def set_bootable(self, path):
        if self._fsctl is not None:
            return self._fsctl(path, 1)
        import ctypes
        import sys
        if sys.platform != "darwin":
            raise StubError("the VolBootable fsctl needs macOS")
        lib = ctypes.CDLL("libSystem.B.dylib", use_errno=True)
        fn = lib.fsctl
        fn.restype = ctypes.c_int
        fn.argtypes = (ctypes.c_char_p, ctypes.c_ulong, ctypes.POINTER(ctypes.c_int), ctypes.c_uint)
        val = ctypes.c_int(1)
        if fn(os.fsencode(path), self.APFSIOC_VOL_BOOTABLE, ctypes.byref(val), 0) == -1:
            raise StubError("VolBootable fsctl failed, errno %d" % ctypes.get_errno())

    def immutable(self, path):
        r = self.run(["chflags", "schg", path], capture_output=True)
        if r.returncode != 0:
            raise StubError("chflags schg failed")


ROLE_NAMES = {"D": "Data", "S": "System", "B": "Preboot", "R": "Recovery"}


def role_name(role):
    return ROLE_NAMES.get(role, role)

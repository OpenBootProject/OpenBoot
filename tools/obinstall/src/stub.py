# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Stub builder (Task 4.5): the four APFS volumes iBoot needs in the stub container, filled from the pinned bundle.

The layout follows the Asahi installer's stub (D, S grouped with D, B, R); the code is independent. Everything that touches
macOS goes through an injected `ops` object, so the tree logic runs on a plain directory in the host tests:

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

import urlcache

SUFFIX = " (stub)"
GUID_RE = re.compile(r"^[0-9A-Fa-f]{8}(-[0-9A-Fa-f]{4}){3}-[0-9A-Fa-f]{12}$")
USER_RE = re.compile(r"^[A-Za-z0-9_][A-Za-z0-9._ -]{0,62}$")
DEFAULT_BOOTCACHES = {"Version": 1}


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


def build(container, bundle, admin, ops, out=print, legacy=False, name="OpenBoot", version="", build_id="",
          icon=b"", finish_app=None, board_ids=(), bootcaches=None, base_system=None):
    """Create D/S/B/R in `container` and fill them. -> Stub."""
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

    ver = version + SUFFIX
    _put(system.path, "System/Library/CoreServices/SystemVersion.plist",
         _plist({"ProductName": "macOS", "ProductVersion": ver, "ProductBuildVersion": build_id}))
    _put(system.path, "System/Library/CoreServices/PlatformSupport.plist",
         _plist({"SupportedBoardIds": list(board_ids), "SupportedModelProperties": []}))
    _put(system.path, "usr/standalone/bootcaches.plist", _plist(bootcaches or DEFAULT_BOOTCACHES))
    if icon:
        _put(system.path, ".VolumeIcon.icns", icon)
    _put(system.path, ".IAPhysicalMedia", _plist({"IAPhysicalMedia": True}))
    for rel, blob in sorted((finish_app or {}).items()):
        _put(system.path, "Finish Installation.app/" + rel, blob, 0o755 if rel.endswith(".sh") else 0o644)
    ops.set_bootable(system.path)

    pdir = os.path.join(preboot.path, vgid)
    for root, dirs, files in os.walk(bundle):
        dirs.sort()
        for fn in sorted(files):
            src = os.path.join(root, fn)
            rel = os.path.relpath(src, bundle).replace(os.sep, "/")
            if os.path.islink(src) or rel == base or fn.endswith((".part", ".tmp")):
                continue
            with open(src, "rb") as f:
                _put(pdir, rel, f.read())
    info = _put(pdir, "var/db/AdminUserRecoveryInfo.plist", admin.plist_bytes, 0o600)
    ops.immutable(info)

    rdst = _put(os.path.join(recovery.path, vgid), "usr/standalone/firmware/arm64eBaseSystem.dmg", b"")
    shutil.copyfile(base_src, rdst)

    return Stub(vgid, system.dev, data.dev, pdir)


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

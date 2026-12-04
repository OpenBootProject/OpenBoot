# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The pinned restore bundle (Task 4.5, decision D1): choose the build from the signed manifest, fetch its members.

select()  picks the pinned build for this machine and refuses what cannot work:
          stub-newer-than-sfr   the stub's firmware would be newer than the machine's system firmware
          identity-missing      the bundle's BuildManifest has no identity for this chip and board
          not-personalisable    the injected TSS check says Apple no longer signs the build for this machine
fetch()   downloads the chosen members (HTTP range reads through urlcache), records every member's sha256 in
          stub-bundle.json, and checks the N1 and trackpad source digests against `firmware_allow[<build>]`
          before it reports success. Firmware bytes stay in the lab/user cache, never in git or a release.

Manifest shape this module reads (the release tooling writes it, tools/release/mkmanifest.py `--extra`):
    devices: [{"model": "<hw.model>", "board": "<lowercase board name>",
               "stub_firmware": {"build": str, "version": "26.3", "url": "https://...zip"}}]
    firmware_allow: {<build>: {"tp-src-sha256": [hex...], "n1-src-sha256": [hex...]}}
"""
import hashlib
import json
import os
import plistlib
import re

import urlcache

NEVER_FETCH_KEYS = ("OS", "SystemVolume")
TP_NAME = "%s_Multitouch.im4p"
FW_DIRS = ("Firmware", "restore/Firmware")
# IPSW-root members the stub's layout is built from (bootcaches names the restore bundle path, SystemVersion becomes the stub's)
STUB_SOURCES = ("SystemVersion.plist", "RestoreVersion.plist", "usr/standalone/bootcaches.plist")
VERSION_RE = re.compile(r"^\d+(\.\d+){0,3}")


class BundleError(Exception):
    """A refusal; the first word of the message is the stable reason."""

    def __init__(self, reason, detail=""):
        super().__init__(("%s %s" % (reason, detail)).strip())
        self.reason = reason


class Build:
    def __init__(self, build, version, url, board, chip_id, board_id):
        self.build, self.version, self.url = build, version, url
        self.board, self.chip_id, self.board_id = board, chip_id, board_id

    def __repr__(self):
        return "Build(%s %s %s)" % (self.build, self.version, self.board)


def version_tuple(s):
    m = VERSION_RE.match((s or "").strip())
    if not m:
        raise BundleError("version-unparsable", repr(s))
    return tuple(int(x) for x in m.group(0).split("."))


def _cmp(a, b):
    n = max(len(a), len(b))
    a, b = a + (0,) * (n - len(a)), b + (0,) * (n - len(b))
    return (a > b) - (a < b)


def identities(build_manifest, chip_id, board_id):
    """BuildIdentities of a parsed BuildManifest.plist whose ApChipID/ApBoardID equal this machine's."""
    out = []
    for ident in build_manifest.get("BuildIdentities", []):
        try:
            chip = int(str(ident.get("ApChipID", "")), 0)
            board = int(str(ident.get("ApBoardID", "")), 0)
        except ValueError:
            continue
        if chip == chip_id and board == board_id:
            out.append(ident)
    return out


def pick_identity(idents):
    """Prefer the customer upgrade variant, else the first. [unverified against a real BuildManifest: see report]"""
    for want in ("Customer Upgrade", "Customer"):
        for i in idents:
            if str(i.get("Info", {}).get("Variant", "")).startswith(want):
                return i
    return idents[0]


def select(manifest_devices, si, build_manifest=None, tss_check=None):
    """-> Build. `si` needs model, chip_id, board_id, sfr. `build_manifest` (parsed plist dict) enables the identity
    check; `tss_check(build) -> bool` enables the personalisation check (None: not checked, see Task 4.0)."""
    dev = next((d for d in manifest_devices or [] if d.get("model") == si.model), None)
    if dev is None or "stub_firmware" not in dev:
        raise BundleError("unsupported-device", si.model)
    sf = dev["stub_firmware"]
    for k in ("build", "version", "url"):
        if not isinstance(sf.get(k), str) or not sf[k]:
            raise BundleError("manifest-incomplete", "stub_firmware.%s" % k)
    if not si.sfr:
        raise BundleError("sfr-unknown", "the machine's system firmware version could not be read")
    if _cmp(version_tuple(sf["version"]), version_tuple(si.sfr)) > 0:
        raise BundleError("stub-newer-than-sfr", "stub %s, machine %s" % (sf["version"], si.sfr))
    b = Build(sf["build"], sf["version"], sf["url"], dev.get("board", ""), si.chip_id, si.board_id)
    if build_manifest is not None and not identities(build_manifest, si.chip_id, si.board_id):
        raise BundleError("identity-missing", "chip 0x%x board 0x%x" % (si.chip_id, si.board_id))
    if tss_check is not None and not tss_check(b):
        raise BundleError("not-personalisable", b.build)
    return b


def members_for(build_manifest, build):
    """Member paths to fetch: BuildManifest.plist, every component of the chosen identity except the OS and cryptex
    images, plus the SystemVersion / RestoreVersion / bootcaches sources of the stub layout (STUB_SOURCES) and the trackpad and
    Centauri firmware candidates (optional: absent members are reported, not fatal)."""
    idents = identities(build_manifest, build.chip_id, build.board_id)
    if not idents:
        raise BundleError("identity-missing", "chip 0x%x board 0x%x" % (build.chip_id, build.board_id))
    ident = pick_identity(idents)
    req = ["BuildManifest.plist"] + list(STUB_SOURCES)
    for key, comp in sorted(ident.get("Manifest", {}).items()):
        if key in NEVER_FETCH_KEYS or key.startswith("Cryptex"):
            continue
        path = comp.get("Info", {}).get("Path")
        if path and path not in req:
            req.append(urlcache.safe_member(path))
    return req, fw_candidates(build.board)


def fw_candidates(board):
    b = board.capitalize()
    out = []
    for d in FW_DIRS:
        out.append("%s/%s" % (d, TP_NAME % b))
        out.append("%s/Centauri/ftab.bin" % d)
        out.append("%s/Centauri/centauri.%sap.im4m" % (d, board.lower()))
    return out


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for b in iter(lambda: f.read(1 << 20), b""):
            h.update(b)
    return h.hexdigest()


def _allowed(allow, build, kind, digest):
    return digest in (allow or {}).get(build, {}).get(kind, [])


def fetch(build, out, members, transport=None, firmware_allow=None, optional=(), zipfile=None):
    """Fetch `members` (and whichever `optional` ones exist) into `out`. -> {member: sha256}. Writes stub-bundle.json.
    Raises BundleError('fw-not-allowed') when the trackpad or N1 source digest is not pinned for this build, in which
    case no stub-bundle.json is written."""
    z = zipfile or urlcache.RemoteZip(build.url, transport or urlcache.UrllibTransport())
    os.makedirs(out, exist_ok=True)
    got = {}
    names = list(members) + [m for m in optional if m in z.members and m not in members]
    for name in names:
        urlcache.safe_member(name)
        dest = os.path.join(out, *name.split("/"))
        try:
            got[name] = z.fetch(name, dest)
        except urlcache.ZipError as e:
            raise BundleError("fetch-failed", "%s: %s" % (name, e))
    fw = {}
    b = build.board
    tp = [n for n in got if n.endswith("/" + TP_NAME % b.capitalize())]
    ft = [n for n in got if n.endswith("/Centauri/ftab.bin")]
    tk = [n for n in got if n.endswith("/Centauri/centauri.%sap.im4m" % b.lower())]
    if tp:
        fw["tp-src-sha256"] = got[tp[0]]
    if ft and tk:
        h = hashlib.sha256()
        for n in (ft[0], tk[0]):
            with open(os.path.join(out, *n.split("/")), "rb") as f:
                h.update(f.read())
        fw["n1-src-sha256"] = h.hexdigest()
    for kind, dg in sorted(fw.items()):
        if not _allowed(firmware_allow, build.build, kind, dg):
            raise BundleError("fw-not-allowed", "%s %s for build %s" % (kind, dg[:16], build.build))
    rec = {"build": build.build, "version": build.version, "url": build.url, "board": build.board,
           "members": {k: got[k] for k in sorted(got)}, "firmware_src": fw}
    tmp = os.path.join(out, "stub-bundle.json.tmp")
    with open(tmp, "w") as f:
        json.dump(rec, f, sort_keys=True, indent=1)
        f.write("\n")
    os.replace(tmp, os.path.join(out, "stub-bundle.json"))
    return got


def load_build_manifest(out):
    with open(os.path.join(out, "BuildManifest.plist"), "rb") as f:
        return plistlib.load(f)

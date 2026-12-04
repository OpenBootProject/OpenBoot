# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""ESP content and NVRAM scoping (Task 4.9).

Stage 1 prepares the install's own ESP (found by its unique GUID, never by a device name) for Windows Setup and for the
firmware:

  \\EFI\\OpenBoot\\fw\\n1-<sha256[:16]>.bin   the N1 firmware file, named by the digest the measured slot pins; the current
                                           and the rollback object's file are kept, every other n1-*.bin is removed
  \\EFI\\OpenBoot\\install\\<name>             the verified backup, seal.json and the install log (nothing here is read by firmware)

Nothing else is written to the ESP. A root-only repair copy of the pinned file goes to the repair directory.
NVRAM: the `ob-*` variables are machine-wide, so only the one daily install writes them (`default internal`, `autoboot off`
until Windows boots). When another OpenBoot install exists nothing is written and the skip is printed.
All commands go through the injected runner and ops; the ESP is mounted at a private path and unmounted at the end.
[SECURITY-CRITICAL: the set of files written to the ESP, the pin-to-name rule. Opus review.]
"""
import hashlib
import os
import re
import subprocess
import sys
import tempfile

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import devmap  # noqa: E402
import fwrefresh  # noqa: E402


FW_REL = os.path.join("EFI", "OpenBoot", "fw")
INSTALL_REL = os.path.join("EFI", "OpenBoot", "install")
NAME_OK = re.compile(r"^[A-Za-z0-9][A-Za-z0-9._-]{0,63}$")
REPAIR_DEFAULT = "/Library/Application Support/OpenBoot/fw"


class WinprepError(Exception):
    pass


class DiskutilOps:
    """Mounts a partition by device at a private mount point (real macOS). Tests inject their own ops."""

    def __init__(self, run=subprocess.run):
        self.run = run
        self.mp = None

    def mount(self, dev, readonly=False):
        self.mp = tempfile.mkdtemp(prefix="obesp-")
        argv = ["diskutil", "mount"] + (["readOnly"] if readonly else []) + ["-mountPoint", self.mp, dev]
        r = self.run(argv, capture_output=True)
        if r.returncode != 0:
            os.rmdir(self.mp)
            raise WinprepError("could not mount %s" % dev)
        return self.mp

    def unmount(self, mp):
        r = self.run(["diskutil", "unmount", mp], capture_output=True)
        if r.returncode != 0:
            raise WinprepError("could not unmount %s" % mp)
        try:
            os.rmdir(mp)
        except OSError:
            pass


def _write(path, data, mode=0o644):
    tmp = path + ".tmp"
    with open(tmp, "wb") as f:
        f.write(data)
        f.flush()
        os.fsync(f.fileno())
    os.chmod(tmp, mode)
    os.replace(tmp, path)


def _confined(root, rel):
    p = os.path.realpath(os.path.join(root, rel))
    if os.path.commonpath([os.path.realpath(root), p]) != os.path.realpath(root):
        raise WinprepError("path escapes the ESP: %s" % rel)
    return p


def run(esp_guid, n1, rollback_pin, install_files, ops, other_install=None, run_cmd=subprocess.run, repair_dir=None,
        obnvram=None, whole="disk0", out=print, pin=None):
    """n1: the N1 bytes (digest = the slot pin). rollback_pin: sha256 hex of the rollback object's N1 or None.
    install_files: {name: bytes} for \\EFI\\OpenBoot\\install. other_install: vgid text of another OpenBoot install, or None.
    pin: the sealed slot's n1_sha256 (hex); the bytes must hash to it, else nothing is written (installer review M5).
    The NVRAM defaults are written with plain `nvram GUID:name=value` (obnvram is not part of the installer tarball);
    `obnvram` names another writer, called as `obnvram set default internal`."""
    pin_n1 = hashlib.sha256(n1).hexdigest()
    if pin is not None and pin != pin_n1:
        raise WinprepError("the N1 bytes hash to %s, the slot pins %s; nothing written" % (pin_n1[:16], pin[:16]))
    pin = pin_n1
    pins = [pin] + ([rollback_pin] if rollback_pin and rollback_pin != pin else [])
    for name in install_files:
        if not NAME_OK.match(name):
            raise WinprepError("install file name %r is not allowed" % name)
    dev = devmap.resolve(esp_guid, run_cmd, whole)
    mp = ops.mount(dev)
    try:
        fw_dir = _confined(mp, FW_REL)
        inst_dir = _confined(mp, INSTALL_REL)
        os.makedirs(fw_dir, exist_ok=True)
        os.makedirs(inst_dir, exist_ok=True)
        rep = refresh_set(fw_dir, pins, pin, n1, repair_dir)
        out("esp: %s: %s" % (fwrefresh.name_for(pin), ", ".join("%s %s" % (k, ",".join(v)) for k, v in rep.items() if v) or "ok"))
        for name, data in sorted(install_files.items()):
            _write(os.path.join(inst_dir, name), data)
        out("esp: wrote %d install file(s)" % len(install_files))
    finally:
        ops.unmount(mp)
    if repair_dir is not None:
        os.makedirs(repair_dir, mode=0o700, exist_ok=True)
        _write(os.path.join(repair_dir, fwrefresh.name_for(pin)), n1, 0o600)
    return nvram_defaults(run_cmd, other_install, obnvram, out)


def verify_pin(esp_guid, pin, ops, run_cmd=subprocess.run, whole="disk0", out=print):
    """Adopt mode: the install's ESP already holds the N1 file the new slot pins (another install put it there). The ESP is
    mounted read-only, the digest-named file is read and hashed, nothing is written. `pin`: sha256 hex of the pinned N1."""
    if not re.fullmatch(r"[0-9a-f]{64}", str(pin)):
        raise WinprepError("the pin is not a sha256 digest")
    name = fwrefresh.name_for(pin)
    dev = devmap.resolve(esp_guid, run_cmd, whole)
    mp = ops.mount(dev, readonly=True)
    try:
        path = _confined(mp, os.path.join(FW_REL, name))
        if not os.path.isfile(path):
            raise WinprepError("the ESP has no %s: the object that carries this N1 must be installed in the adopted group first "
                               "(nothing is written to the Windows ESP in adopt mode)" % name)
        with open(path, "rb") as f:
            have = hashlib.sha256(f.read()).hexdigest()
        if have != pin:
            raise WinprepError("%s on the ESP hashes to %s, the slot pins %s" % (name, have[:16], pin[:16]))
    finally:
        ops.unmount(mp)
    out("esp: %s present, pin ok; nothing written" % name)


def refresh_set(fw_dir, pins, pin, n1, repair_dir):
    """The current pin is written from the extracted bytes; the rollback pin must already be there (or in the repair copy)."""
    def extract(p):
        return n1 if p == pin else None
    try:
        return fwrefresh.refresh(fw_dir, pins, repair_dir if repair_dir and os.path.isdir(repair_dir) else None, extract=extract)
    except fwrefresh.FwError as e:
        raise WinprepError("ESP firmware set: %s" % e)


def nvram_defaults(run_cmd, other_install, obnvram, out):
    """Exactly two nvram writes for the only install; none when another install owns the settings."""
    if other_install:
        out("nvram: skipped (other install %s owns the ob-* settings)" % other_install[:8])
        return []
    import nvkey
    if obnvram:
        calls = [[obnvram, "set", "default", "internal"], [obnvram, "set", "autoboot", "off"]]
    else:
        calls = [["nvram", "%s=internal" % nvkey.key("ob-default")], ["nvram", "%s=0" % nvkey.key("ob-autoboot")]]
    done = []
    for argv in calls:
        r = run_cmd(argv)
        if r.returncode != 0:
            raise WinprepError("%s failed" % " ".join(argv[1:]))
        done.append(argv)
    out("nvram: ob-default=internal, ob-autoboot=off (until Windows boots)")
    return done

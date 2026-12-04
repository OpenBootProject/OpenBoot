# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The real wiring of stage 1: the `ob:partition` hook with the slot reader and the new install's ids.

`default_hooks(run, groups)` returns what main.py hands to stage1.run_partition: an Env whose
  read_gpt      is the raw read (dd on /dev/rdisk0, 4096-byte blocks),
  slots         reads the installed object of every OpenBoot volume group from its Preboot volume (read-only) and parses the slot,
  new_slot_ids  gives the prediction the identity the new install will be sealed with.

Every OpenBoot group (boot policy carries `coih`) must have a readable slot: a group whose object cannot be found, found twice,
or does not hold a valid slot makes the prediction impossible, and an impossible prediction refuses before any write.
The new install's VGID does not exist yet (macOS assigns it when the stub's volumes are created); the prediction binds the slot
to a placeholder, and the real VGID is sealed by the `ob:fill-slot` hook (hooks.py). The Apple ANS reports NGUID and EUI-64 as all zero, so the new
slot binds to neither (seal's `no_nguid` case).
"""
import contextlib
import glob as globmod
import os
import plistlib
import subprocess
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import accept  # noqa: E402
import stage1  # noqa: E402

PREBOOT = "/System/Volumes/Preboot"
KC_GLOB = "boot/*/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom.*"


class EntryError(accept.Refused):
    pass


MOUNT_TIMEOUT = 60  # seconds: a failure bound for the read-only mount of another container's Preboot


def _matches(suffix, words):
    s = suffix.upper()
    if len(s) < 8:
        return False
    return any(w.startswith(s) or s.startswith(w) for w in (x.upper() for x in words) if len(w) >= 8)


def installed_object(vgid, words, preboot=PREBOOT, glob=globmod.glob):
    """The one kernelcache.custom.<suffix> file of a volume group whose suffix matches the policy's coih (same rule as
    ob_find_installed), else EntryError: no match and two matches both refuse. Unrelated historic files are ignored."""
    pat = os.path.join(preboot, vgid.upper(), KC_GLOB)
    found = sorted(f for f in glob(pat) if _matches(f.rsplit("kernelcache.custom.", 1)[1], words))
    if len(found) != 1:
        raise EntryError("%d installed objects match the boot policy's coih in group %s (exactly one expected); cannot predict"
                         % (len(found), vgid))
    return found[0]


def _run_ok(run, argv, what):
    try:
        r = run(argv, capture_output=True, stdin=subprocess.DEVNULL, timeout=MOUNT_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise EntryError("%s did not answer within %d s" % (what, MOUNT_TIMEOUT))
    if r.returncode != 0:
        raise EntryError("%s failed" % what)
    return r.stdout


def _mount_point(run, dev):
    try:
        r = run(["diskutil", "info", "-plist", dev], capture_output=True, stdin=subprocess.DEVNULL, timeout=MOUNT_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise EntryError("diskutil info %s did not answer within %d s" % (dev, MOUNT_TIMEOUT))
    if r.returncode != 0 or not r.stdout:
        return ""
    try:
        return str(plistlib.loads(r.stdout).get("MountPoint") or "")
    except (ValueError, plistlib.InvalidFileException, AttributeError):
        return ""


@contextlib.contextmanager
def preboot_of(group, run, containers, running_ref):
    """Path of the Preboot volume that holds the group's boot files. The running container's Preboot is /System/Volumes/Preboot.
    Another container's Preboot (B role) is mounted read-only (`diskutil mount readOnly`) and unmounted on exit, unless it
    was mounted before. Raises EntryError."""
    if running_ref and group.container == running_ref:
        yield PREBOOT
        return
    cont = next((c for c in containers if c.ref == group.container), None)
    if cont is None:
        raise EntryError("container %s of group %s is not known" % (group.container, group.vgid))
    pre = [v.device for v in cont.volumes if "Preboot" in v.roles]
    if len(pre) != 1:
        raise EntryError("container %s has %d Preboot volumes (exactly one expected)" % (cont.ref, len(pre)))
    dev = pre[0]
    mp = _mount_point(run, dev)
    mounted = False
    if not mp:
        _run_ok(run, ["diskutil", "mount", "readOnly", dev], "diskutil mount readOnly %s" % dev)
        mounted = True
        mp = _mount_point(run, dev)
    try:
        if not mp:
            raise EntryError("%s has no mount point after mount readOnly" % dev)
        yield mp
    finally:
        if mounted:
            run(["diskutil", "unmount", dev], capture_output=True, stdin=subprocess.DEVNULL, timeout=MOUNT_TIMEOUT)


def running_container(groups, running_vgid):
    """Container reference of the running volume group (the group list holds it), "" when unknown."""
    return next((g.container for g in groups if g.vgid.upper() == str(running_vgid or "").upper()), "")


@contextlib.contextmanager
def preboot_of_vgid(run, vgid):
    """preboot_of for a bare VGID: reads the containers and groups from the system (diskutil, `/chosen`)."""
    import diskutil
    import osenum
    import sysinfo
    import vgroups
    raw = _run_ok(run, ["diskutil", "apfs", "list", "-plist"], "diskutil apfs list")
    conts = diskutil.parse_containers(raw)
    try:
        grps = osenum.groups(conts, {}, vgroups.volume_groups(run, conts))
    except vgroups.VGroupError as e:
        raise EntryError(str(e))
    g = osenum.find_openboot(grps, vgid)
    if g is None:
        raise EntryError("no volume group %s" % vgid)
    with preboot_of(g, run, conts, running_container(grps, sysinfo.running_group(run))) as pre:
        yield pre


def existing_slots(groups, preboot=PREBOOT, reader=accept.read_slot, glob=globmod.glob, preboot_for=None):
    """(vgid, slot) of every OpenBoot group. `preboot_for(group)` is a context manager giving the group's Preboot path
    (preboot_of); without it every group is read under `preboot`."""
    out = []
    for g in groups:
        if not g.coih:
            continue
        with (preboot_for(g) if preboot_for else contextlib.nullcontext(preboot)) as pre:
            slot = reader(installed_object(g.vgid, g.coih_words, pre, glob))
        if accept._guid(slot["vgid"]).upper() != g.vgid.upper():
            raise EntryError("the slot in group %s is bound to another volume group" % g.vgid)
        out.append((g.vgid, slot))
    return out


def new_slot_ids():
    return {"vgid": uuid.uuid4().bytes_le, "nguid": bytes(16), "eui64": bytes(8)}


def default_env(run, groups, disk="disk0", preboot=PREBOOT, reader=accept.read_slot, glob=globmod.glob, preboot_for=None):
    return stage1.Env(read_gpt=lambda: accept.read_gpt(run, disk),
                      slots=lambda: existing_slots(groups, preboot, reader, glob, preboot_for),
                      new_slot_ids=new_slot_ids, whole=disk)


def default_hooks(run, groups, disk="disk0", preboot=PREBOOT, ctx=None, preboot_for=None):
    """Every hook of stage 1. Without a hooks.Ctx only `ob:partition` exists and main refuses the other steps (exit 3)."""
    h = {"ob:partition": default_env(run, groups, disk, preboot, preboot_for=preboot_for)}
    if ctx is not None:
        h["ob:partition"].read_gpt = ctx.read_gpt  # one table reader for every step (tests: the fake disk's)
        import hooks
        h.update(hooks.make_hooks(ctx))
    return h

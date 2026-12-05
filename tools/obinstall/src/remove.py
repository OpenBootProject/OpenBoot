# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Uninstall (`remove`) and the evening rollback (`remove --stub-only`).

Every disk object is found from a unique GUID recorded at install time, resolved to a device name
immediately before each command (diskutil renumbers `diskNsM` after a deletion). Nothing is ever selected by
name pattern, label or size. The runner, the prompts and the prediction gate are injected.

The diskutil/bless/nvram command shapes below are NOT yet proven on hardware (host fakes only).
"""
import argparse
import os
import plistlib
import re
import subprocess
import sys
import uuid

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import diskutil  # noqa: E402
import nvkey  # noqa: E402
import vgroups  # noqa: E402
import state as state_mod  # noqa: E402
import sysinfo  # noqa: E402

ISC_PREBOOT = "/System/Volumes/iSCPreboot"
PREBOOT_MOUNT = "/System/Volumes/Preboot"      # macOS can read the shared Preboot volume here (it cannot write it)
KIT_STATE = ("OpenBoot", "1tr", "state.txt")   # on the stub System volume: the 1TR scripts append `key=value` lines
UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")


class Stop(Exception):
    """Raised to stop before the next write; the message is shown to the user."""


def _plist(run, argv):
    r = run(list(argv), capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise Stop("cannot read: %s" % " ".join(argv))
    return plistlib.loads(r.stdout)


def read_entries(run, disk="disk0"):
    """Ordered list of {guid, dev, content, size} for the partitions of `disk`, keyed later by unique GUID."""
    raw = run(["diskutil", "list", "-plist"], capture_output=True).stdout
    disks = diskutil.parse_disks(raw)
    d = diskutil.internal_disk(disks, disk)
    out = []
    for p in d.parts:
        info = _plist(run, ["diskutil", "info", "-plist", p.device])
        guid = str(info.get("DiskUUID", "")).upper()
        if not guid:
            raise Stop("no unique GUID for %s" % p.device)
        out.append({"guid": guid, "dev": p.device, "content": p.content, "size": p.size})
    return out


def dev_of(entries, guid):
    for e in entries:
        if e["guid"] == guid.upper():
            return e["dev"]
    return None


def _vgmap(run, conts):
    """Real group ids (`diskutil info`; `apfs list` carries none on macOS 27.3). An unreadable one stops the removal."""
    try:
        return vgroups.volume_groups(run, conts)
    except vgroups.VGroupError as e:
        raise Stop("%s; nothing was deleted" % e)


def container_of_vgid(run, vgid):
    """(container ref, store device) of the APFS container holding volume group `vgid`, or None."""
    conts = diskutil.parse_containers(run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout)
    g = _vgmap(run, conts).get(vgid.upper())
    if g is None:
        return None
    return g["container"], next(c.store for c in conts if c.ref == g["container"])


def container_of_store(run, store_dev):
    """(container ref, [(volume device, group id)]) of the APFS container whose physical store is `store_dev`, or None."""
    raw = run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout
    for c in diskutil.parse_containers(raw):
        if c.store == store_dev:
            vg = _vgmap(run, [c])  # only this container's System/Data volumes are asked about
            return c.ref, [(v.device, vgroups.group_of_volume(vg, v.device)) for v in c.volumes]
    return None


def booted_group(run):
    """Volume group of the running system: `/chosen apfs-preboot-uuid` (the measured source on macOS 27.3; `bless --getBoot` is the
    NVRAM default, not the running group). Unknown stops the removal: a container is never deleted on a guess."""
    g = sysinfo.running_group(run)
    if not g:
        raise Stop("cannot read the running volume group (/chosen apfs-preboot-uuid); nothing was deleted")
    return g


def _guid_text(hex32):
    return str(uuid.UUID(bytes_le=bytes.fromhex(hex32))).upper()


def _fingerprint(entries, gone):
    """GUID -> (content, size) for every entry that is not one we deleted, plus the surviving order."""
    keep = [e for e in entries if e["guid"] not in gone]
    return {e["guid"]: (e["content"], e["size"]) for e in keep}, [e["guid"] for e in keep]


def _delete_guid(run, out, guid, what, disk="disk0"):
    """Resolve `guid` to a device now and free it. Returns False when a command failed."""
    dev = dev_of(read_entries(run, disk), guid)
    if dev is None:
        out("%s: already gone" % what)
        return True
    r = run(["diskutil", "eraseVolume", "free", "free", dev])
    if r.returncode != 0:
        out("FAILED: free %s (%s)" % (what, dev))
        return False
    return True


# Measured on the real Mac (tests/installer_mac/FACTS.md, C9): a bare partition of the Apple APFS type with no container on it
# is refused by every macOS tool tried. `remove` never invents another command for it.
BARE_APFS_NOTE = ("NOTE: %s has the Apple APFS partition type but no APFS container is on it (stage 1 stopped before the container was "
                  "made). macOS refused every tool tried on such a partition (eraseVolume free free: 'in use by APFS as a Physical "
                  "Store'; apfs deleteContainer; eraseVolume ExFAT; gpt remove). It is still in the partition table and nothing else "
                  "was changed: leave it and report this output; do not delete other entries to work around it.")

# State keys that belong to one install; they are moved to `history` when the install has been removed, so a later
# `install` does not see a finished partitioning and `handoff` does not resume a removed stub.
INSTALL_KEYS = ("partition", "install", "stub", "backup", "ready_for_handoff", "handoff_done") + state_mod.STAGES


def retire_state(path):
    """Move the removed install's state under `history` (atomic save). Returns False when there was nothing to move."""
    st = state_mod.load(path)
    gone = {k: st.pop(k) for k in INSTALL_KEYS if k in st}
    if not gone:
        return False
    st.setdefault("history", []).append(gone)
    state_mod.save(path, st)
    return True


def run_remove(run, ask, out, install, stub_only=False, legacy_vgid=None, other=None, predict=None, raw_reader=None,
               disk="disk0", state_path=None):
    """install: the record written at install time (vgid, stub_store_guid, esp_guid, log_guid, windows_guids,
    nvram_set {name: previous value or None}); for a partitioning that stage 1 recorded also `created`
    ({part: {"guid", "raw"}}), `before` (unique GUIDs of the table before) and `protected` (other installs' areas/logs).
    other: {"mount", "dev"} of the OS to bless (not --stub-only).
    predict: callable returning the prediction-gate verdict of the legacy group (--stub-only).
    raw_reader: callable returning the raw whole-disk GPT (gptread.Gpt); required with `created`.
    Returns 0 ok, 2 refused, 3 stopped before a write, 4 command failed, 5 verification failed."""
    try:
        rc = _remove(run, ask, out, install, stub_only, legacy_vgid, other, predict, raw_reader, disk, state_path)
    except Stop as e:
        out("STOPPED: %s" % e)
        return 3
    if rc == 0 and state_path:
        try:
            if retire_state(state_path):
                out("the install record was moved to the state file's history")
        except state_mod.StateError as e:
            out("note: state file not updated: %s" % e)
    return rc


WINDOWS_PARTS = ("msr", "basic", "winre")


# Keys that only a container-mode record carries (the stub group lives inside an existing APFS container, no partition is made).
CONTAINER_KEYS = ("placement", "container", "container_ref", "container_id", "container_store_guid", "stub_volume_uuids")


def _container_record_problem(install):
    """Why `install` is not a well-formed container-mode record, or "" when it is. The shape is its own: it never carries
    `created`, `stub_store_guid`, `esp_guid`, `log_guid` or `windows_guids`, because nothing in it may select a partition or
    a whole container for deletion."""
    if install.get("placement") != "container":
        return "placement is %r, not 'container'" % (install.get("placement"),)
    for k in ("created", "stub_store_guid", "esp_guid", "log_guid", "windows_guids"):
        if k in install:
            return "a container-mode record must not carry %r" % k
    vgid = install.get("vgid")
    if not isinstance(vgid, str) or not UUID_RE.match(vgid):
        return "the recorded volume group id is not a UUID"
    ids = install.get("stub_volume_uuids")
    if not isinstance(ids, list) or not ids or not all(isinstance(u, str) and UUID_RE.match(u) for u in ids):
        return "stub_volume_uuids is not a non-empty list of UUIDs"
    if len({u.upper() for u in ids}) != len(ids):
        return "stub_volume_uuids has a duplicate"
    src = install.get("adopted")
    if not isinstance(src, dict) or not isinstance(src.get("from_vgid"), str) or not UUID_RE.match(src["from_vgid"]):
        return "the adopt source (adopted.from_vgid) is not recorded as a UUID"
    if src["from_vgid"].upper() == vgid.upper():
        return "the recorded group is the adopt source"
    return ""


def _guard_container(run, cont, vgid, what="container"):
    """Branch-independent guard before any deleteContainer: `cont` = (ref, [(volume device, group id)]) must not hold the running
    system's group, and must hold no group other than the recorded one (and at least that one is not unknown)."""
    booted = booted_group(run)
    groups = {g for _, g in cont[1] if g}
    if booted in groups:
        raise Stop("the %s %s holds the running system's volume group; refusing" % (what, cont[0]))
    if (vgid and groups - {vgid}) or (not vgid and len(groups) > 1):
        raise Stop("the %s %s holds volumes of another group %s; refusing" % (what, cont[0], sorted(groups)))


def _undo_command(name):
    return ('sh "/Volumes/%s/OpenBoot/1tr/ob1tr.sh" --undo' % name)


def _kit_state_lines(run, dev, mount_ro=True):
    """(lines of the stub System volume's OpenBoot/1tr/state.txt, or None when the volume cannot be read; None means unknown, [] means no
    such file). A volume that is not mounted is mounted read-only for the read and unmounted again."""
    r = run(["diskutil", "info", "-plist", dev], capture_output=True)
    mp = ""
    if r.returncode == 0 and r.stdout:
        try:
            mp = str(plistlib.loads(r.stdout).get("MountPoint") or "")
        except Exception:
            mp = ""
    mounted_here = False
    if not mp and mount_ro:
        if run(["diskutil", "mount", "readOnly", dev], capture_output=True).returncode == 0:
            mounted_here = True
            r = run(["diskutil", "info", "-plist", dev], capture_output=True)
            try:
                mp = str(plistlib.loads(r.stdout).get("MountPoint") or "")
            except Exception:
                mp = ""
    try:
        if not mp.startswith("/") or ".." in mp:
            return None
        path = os.path.join(mp, *KIT_STATE)
        if not os.path.exists(path):
            return []
        try:
            with open(path, "r", errors="replace") as f:
                return [ln.strip() for ln in f if ln.strip()]
        except OSError:
            return None
    finally:
        if mounted_here:
            run(["diskutil", "unmount", dev], capture_output=True)


def _filled_without_undo(run, out, install, state_path, sysdev, name):
    """Stop when the 1TR fill ran and the 1TR undo has not been run since. Once the group is deleted the kit (on the stub System
    volume) is gone, so the leftover `Preboot/<vgid>` and `Recovery/<vgid>` could only be removed by a hand-typed 1TR command."""
    recorded = False
    if state_path:
        try:
            recorded = bool(state_mod.load(state_path).get("kit_written"))
        except state_mod.StateError:
            recorded = True    # an unreadable state file is not a reason to guess "no kit"
    lines = _kit_state_lines(run, sysdev, mount_ro=recorded)
    fill_ran = lines is not None and any(ln.startswith("fill.") or ln == "fill=ok" for ln in lines)
    undone = bool(lines) and lines[-1] == "undo=ok"
    if lines is None and not recorded:
        return                       # no kit was ever written and the volume is not mounted: nothing to protect
    if lines is None or (fill_ran and not undone):
        why = ("the state file of the stub System volume cannot be read, and the install record says the 1TR kit was written"
               if lines is None else "the 1TR fill ran on this group and the 1TR undo has not been run since")
        out("REFUSED: %s. Deleting the group now would leave Preboot/%s and Recovery/%s in the shared volumes (they can only be removed from "
            "a 1TR) and delete the kit that does it." % (why, install["vgid"], install["vgid"]))
        out("Do this first: 'shutdown -h now', power-hold into the 1TR, Utilities - Terminal, then (diskutil mount the volume named %s if it "
            "is not mounted): %s ; if the boot volume is the stub group it will refuse and tell you to choose m1n1boot or Macintosh HD as "
            "the startup disk first. When it prints UNDO DONE, boot macOS and run remove again." % (name, _undo_command(name)))
        raise Stop("1TR undo first")


def _remove_half_made(run, ask, out, install, stub_only, legacy_vgid, predict):
    """A record written while the group was being made (`partial`: no vgid yet). Deletes ONLY the recorded VolumeUUIDs that are in the
    recorded container, after checking they are in no group other than one whose every volume is recorded."""
    ref = install.get("container_ref")
    if not isinstance(ref, str) or not re.match(r"^disk[0-9]+$", ref):
        out("REFUSED: container-mode record: no valid container_ref")
        return 2
    src = install.get("adopted")
    if not isinstance(src, dict) or not isinstance(src.get("from_vgid"), str) or not UUID_RE.match(src["from_vgid"]):
        out("REFUSED: container-mode record: the adopt source (adopted.from_vgid) is not recorded as a UUID")
        return 2
    for k in ("created", "stub_store_guid", "esp_guid", "log_guid", "windows_guids"):
        if k in install:
            out("REFUSED: a container-mode record must not carry %r" % k)
            return 2
    ids = install.get("stub_volume_uuids") or []
    if not isinstance(ids, list) or not all(isinstance(u, str) and UUID_RE.match(u) for u in ids) or len({u.upper() for u in ids}) != len(ids) or len(ids) > 2:
        out("REFUSED: stub_volume_uuids of the half-made record is not a list of at most two distinct UUIDs")
        return 2
    want = [u.upper() for u in ids]
    raw = run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout
    cs = [c for c in diskutil.parse_containers(raw) if c.ref == ref]
    if len(cs) != 1:
        out("REFUSED: container %s is not known to diskutil" % ref)
        return 2
    c = cs[0]
    if not want:
        out("the record names no created volume (an interrupted run before the first volume was recorded%s); nothing to remove" %
            (": pending '%s'" % install["pending_volume"] if install.get("pending_volume") else ""))
        if install.get("pending_volume") and any(v.name == install["pending_volume"] for v in c.volumes):
            out("NOTE: a volume named '%s' is in %s but was never recorded. It is NOT touched (nothing is deleted by name): check "
                "`diskutil apfs list` and delete it by hand if it is the leftover." % (install["pending_volume"], c.ref))
            return 2
        return 0
    booted = booted_group(run)
    present = [v for v in c.volumes if v.uuid.upper() in want]
    if not present:
        out("none of the recorded volumes is in %s; nothing to remove" % c.ref)
        return 0
    vg = _vgmap(run, [c])
    groups = {vgroups.group_of_volume(vg, v.device) for v in present}
    if len(groups) != 1 or "" in groups:
        raise Stop("the recorded volumes are not in one volume group (%s); refusing" % sorted(groups))
    grp = next(iter(groups))
    forbidden = {booted, src["from_vgid"].upper()} | ({legacy_vgid.upper()} if legacy_vgid else set())
    if grp in forbidden:
        raise Stop("the recorded volumes are in group %s, which is the running system's or the adopt source's; refusing" % grp)
    members = set(vg[grp]["systems"]) | set(vg[grp]["datas"])
    have = {v.uuid.upper() for v in c.volumes if v.device in members}
    if not have <= set(want):
        raise Stop("group %s holds volumes that are not recorded (%s); refusing" % (grp, sorted(have - set(want))))
    devs = [v.device for v in present]
    out("will remove the half-made stub volumes %s of %s (group %s); nothing else" % (", ".join(sorted(devs)), c.ref, grp))
    if ask('Type "remove" to continue: ').strip() != "remove":
        out("not confirmed, nothing changed")
        return 1
    gb = run(["bless", "--getBoot"], capture_output=True)
    boot = gb.stdout.decode("utf-8", "replace").strip().split() if gb.returncode == 0 else []
    if not boot:
        raise Stop("cannot read the boot volume; not deleting volumes that might be it")
    if any(b.replace("/dev/", "", 1) in set(devs) for b in boot):
        raise Stop("boot-volume points into the stub volumes; nothing was deleted")
    # System first (it is grouped with Data), then Data
    order = sorted(present, key=lambda v: 0 if "System" in v.roles else 1)
    for v in order:
        if run(["diskutil", "apfs", "deleteVolume", v.device]).returncode != 0:
            out("FAILED: deleteVolume %s" % v.device)
            return 4
    raw = run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout
    left = [v for cc in diskutil.parse_containers(raw) for v in cc.volumes if v.uuid.upper() in want]
    if left:
        out("VERIFY FAILED: %s is still present" % ", ".join(v.device for v in left))
        return 5
    out("removed the half-made stub volumes; no partition, container or other group was touched")
    return 0


def _remove_container(run, ask, out, install, stub_only, legacy_vgid, predict, state_path=None):
    """Removal of a stub group that lives inside an existing container. The only destructive command is
    `diskutil apfs deleteVolumeGroup <recorded VGID>`; never deleteContainer, eraseVolume or a partition command."""
    if install.get("partial") is True and "vgid" not in install and install.get("placement") == "container":
        return _remove_half_made(run, ask, out, install, stub_only, legacy_vgid, predict)
    bad = _container_record_problem(install)
    if bad:
        out("REFUSED: container-mode record: %s" % bad)
        return 2
    vgid = install["vgid"].upper()
    want = {u.upper() for u in install["stub_volume_uuids"]}
    if install.get("legacy") or (legacy_vgid and vgid == legacy_vgid.upper()):
        out("REFUSED: the legacy group is not removed by this tool")
        return 2
    if stub_only and predict is None:
        out("REFUSED: --stub-only needs the prediction gate")
        return 2
    if vgid == booted_group(run):
        raise Stop("the recorded group %s is the running system's group; refusing" % vgid)
    raw = run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout
    conts = diskutil.parse_containers(raw)
    vg = _vgmap(run, conts)
    g = vg.get(vgid)
    if g is None:
        out("nothing the install recorded is on the disk; nothing to remove")
        return 0
    c = next(c for c in conts if c.ref == g["container"])
    members = set(g["systems"]) | set(g["datas"])
    have = {v.uuid.upper() for v in c.volumes if v.device in members}
    if have != want:
        raise Stop("the volumes of group %s (%s) are not the recorded set (%s); refusing" % (vgid, sorted(have), sorted(want)))
    sysv = next((v for v in c.volumes if v.uuid.upper() in want and "System" in v.roles), None)
    if sysv is not None:
        _filled_without_undo(run, out, install, state_path, sysv.device, sysv.name)
    out("will remove: volume group %s in %s (volumes %s)" % (vgid, c.ref, ", ".join(sorted(members))))
    if ask('Type "remove" to continue: ').strip() != "remove":
        out("not confirmed, nothing changed")
        return 1
    gb = run(["bless", "--getBoot"], capture_output=True)
    boot = gb.stdout.decode("utf-8", "replace").strip().split() if gb.returncode == 0 else []
    if not boot:
        raise Stop("cannot read the boot volume; not deleting a group that might be it")
    if any(b.replace("/dev/", "", 1) in members for b in boot):
        raise Stop("boot-volume points into the stub group %s; nothing was deleted" % vgid)
    if run(["diskutil", "apfs", "deleteVolumeGroup", vgid]).returncode != 0:
        out("FAILED: deleteVolumeGroup %s" % vgid)
        return 4
    after = _vgmap(run, diskutil.parse_containers(run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout))
    if vgid in after:
        out("VERIFY FAILED: group %s is still present" % vgid)
        return 5
    if stub_only:
        verdict = predict()
        if verdict != "window":
            out("VERIFY FAILED: the legacy group predicts %r, not 'window'" % verdict)
            return 5
    out("removed group %s; no partition and no container was touched" % vgid)
    left = os.path.join(PREBOOT_MOUNT, vgid)
    if os.path.isdir(left):
        out("NOTE: %s survives in the shared Preboot volume. Only a 1TR can remove it: in the 1TR Terminal run `diskutil mount <Preboot disk>` "
            "(diskutil list | grep Preboot), then: chflags -R nouchg,noschg \"/Volumes/Preboot/%s\" && rm -rf \"/Volumes/Preboot/%s\" "
            "(the same for Recovery/%s)." % (left, vgid, vgid, vgid))
    return 0


def _remove(run, ask, out, install, stub_only, legacy_vgid, other, predict, raw_reader=None, disk="disk0", state_path=None):
    if install.get("placement") == "container":
        return _remove_container(run, ask, out, install, stub_only, legacy_vgid, predict, state_path)
    if any(k in install for k in CONTAINER_KEYS):
        out("REFUSED: a record with container fields but not in the container-mode shape is not removed")
        return 2
    created = install.get("created")
    vgid = str(install.get("vgid", "")).upper()
    if vgid and not UUID_RE.match(vgid):
        out("REFUSED: the recorded volume group id %r is not a UUID" % vgid)
        return 2
    if created:
        store_guid = _guid_text(created["stub"]["guid"]) if "stub" in created else ""
        esp_guid = _guid_text(created["esp"]["guid"]) if "esp" in created else ""
        log_guid = _guid_text(created["log"]["guid"]) if "log" in created else ""
        win = [_guid_text(created[n]["guid"]) for n in WINDOWS_PARTS if n in created]
        if not (store_guid or esp_guid or log_guid):
            out("REFUSED: the install record lists no stub, ESP or log partition")
            return 2
    else:
        store_guid = str(install.get("stub_store_guid", "")).upper()
        esp_guid = str(install.get("esp_guid", "")).upper()
        log_guid = str(install.get("log_guid", "")).upper()
        win = [str(g).upper() for g in install.get("windows_guids", [])]
        if not (vgid and store_guid and esp_guid):
            out("REFUSED: no install record (vgid, stub store GUID, ESP GUID); nothing is selected by name or size")
            return 2
    if install.get("legacy") or (legacy_vgid and vgid and vgid == legacy_vgid.upper()):
        out("REFUSED: the legacy group is not removed by this tool")
        return 2
    if stub_only and predict is None:
        out("REFUSED: --stub-only needs the prediction gate")
        return 2
    if not stub_only and not (other and other.get("mount") and other.get("dev")):
        out("REFUSED: name the OS to boot instead (bless target)")
        return 2
    if created and raw_reader is None:
        out("REFUSED: the recorded partitions cannot be verified without a raw GPT read")
        return 2

    before = read_entries(run, disk)
    raw0 = None
    if created:
        raw0 = _verify_recorded(raw_reader(), created, install)
        # only what the record says we created, byte-identical, and nothing of the table before the install
    store_dev = dev_of(before, store_guid) if store_guid else None
    cont = None
    if created:
        if store_dev:
            cont = container_of_store(run, store_dev)
            if cont:
                _guard_container(run, cont, vgid)
    else:
        old = container_of_vgid(run, vgid)
        if old is None:
            raise Stop("no container holds volume group %s" % vgid)
        if dev_of(before, store_guid) != old[1]:
            raise Stop("the container of %s is not on the recorded partition; refusing" % vgid)
        if dev_of(before, esp_guid) is None:
            raise Stop("the recorded ESP partition is not on the disk")
        cont = container_of_store(run, old[1]) or (old[0], [])
        _guard_container(run, cont, vgid)  # the same refusal as for a recorded partitioning: never the running or a shared container
    ref = cont[0] if cont else None

    targets = []
    if store_dev:
        targets.append(("stub container %s (%s)" % (ref, store_dev) if ref else "stub partition %s" % store_dev, store_guid))
    if esp_guid and dev_of(before, esp_guid):
        targets.append(("ESP %s" % dev_of(before, esp_guid), esp_guid))
    if log_guid and dev_of(before, log_guid) and (created or not stub_only):
        targets.append(("log partition %s" % dev_of(before, log_guid), log_guid))
    if not targets:
        out("nothing the install recorded is on the disk; nothing to remove")
        return 0
    present_win = [g for g in win if dev_of(before, g)]
    out("will remove:")
    for t, g in targets:
        out("  %s [%s]" % (t, g))
    if present_win and not stub_only:
        out("  Windows partitions only after a second confirmation: %s" % ", ".join(
            "%s [%s]" % (dev_of(before, g), g) for g in present_win))
    if ask('Type "remove" to continue: ').strip() != "remove":
        out("not confirmed, nothing changed")
        return 1
    do_win = False
    if present_win and not stub_only:
        do_win = ask('Type "remove-windows" to delete the Windows partitions too: ').strip() == "remove-windows"
        if not do_win:
            out("Windows partitions kept")

    if stub_only and cont:
        gb = run(["bless", "--getBoot"], capture_output=True)
        boot = gb.stdout.decode("utf-8", "replace").strip().split() if gb.returncode == 0 else []
        vol_devs = {d for d, _ in cont[1]} | {cont[0]}
        if not boot:
            raise Stop("cannot read the boot volume; not deleting a container that might be it")
        if any(b.replace("/dev/", "", 1) in vol_devs for b in boot):
            raise Stop("boot-volume points into the stub container %s; nothing was deleted" % cont[0])
    if not stub_only:
        r = run(["bless", "--setBoot", "--mount", other["mount"]])
        if r.returncode != 0:
            raise Stop("bless failed; nothing was deleted")
        gb = run(["bless", "--getBoot"], capture_output=True)
        want = {"/dev/" + other["dev"], other["dev"]}
        got = set(gb.stdout.decode("utf-8", "replace").split()) if gb.returncode == 0 else set()
        if not (got & want):
            raise Stop("boot-volume is not the other OS after bless; nothing was deleted")
        for name, prev in sorted(install.get("nvram_set", {}).items()):
            argv = ["nvram", "-d", nvkey.key(name)] if prev is None else ["nvram", "%s=%s" % (nvkey.key(name), prev)]
            if run(argv).returncode != 0:
                out("FAILED: restore %s" % name)
                return 4

    gone = {g for _, g in targets}
    if ref:
        # the container first (by the store resolved right now), then every partition by GUID
        cont2 = container_of_store(run, dev_of(read_entries(run, disk), store_guid)) if created else container_of_vgid(run, vgid)
        if cont2 is not None:
            now = dev_of(read_entries(run, disk), store_guid)
            if (created and now != store_dev) or (not created and now != cont2[1]):
                raise Stop("partition table changed under us; nothing more is deleted")
            if created:
                _verify_recorded(raw_reader(), created, install)
            if run(["diskutil", "apfs", "deleteContainer", cont2[0]]).returncode != 0:
                out("FAILED: deleteContainer %s" % cont2[0])
                return 4
    order = [(t, g) for t, g in targets]
    if do_win:
        for g in present_win:
            order.append(("Windows partition", g))
            gone.add(g)
    for what, g in order:
        if created:
            _verify_recorded(raw_reader(), created, install)  # still exactly what we recorded, right before each delete
        if not _delete_guid(run, out, g, what, disk):
            if g == store_guid and not ref:
                out(BARE_APFS_NOTE % what)
            return 4

    if not stub_only and vgid:
        path = "%s/%s" % (ISC_PREBOOT, vgid)
        if run(["rm", "-r", path]).returncode != 0:
            out("NOTE: iSCPreboot cleanup of %s was blocked (SIP); do it from 1TR or with `bputil -z`" % vgid)

    after = read_entries(run, disk)
    fp_b, ord_b = _fingerprint(before, gone)
    fp_a, ord_a = _fingerprint(after, gone)
    if fp_b != fp_a or any(e["guid"] in gone for e in after):
        out("VERIFY FAILED: the partition table differs from the expected remainder")
        return 5
    if raw0 is not None:
        gone_raw = {uuid.UUID(g).bytes_le for g in gone}
        a = {e.unique: e.raw for e in raw_reader().entries}
        bad = [e.unique.hex() for e in raw0.entries if e.unique not in gone_raw and a.get(e.unique) != e.raw]
        extra = [u.hex() for u in a if u not in {e.unique for e in raw0.entries}]
        if bad or extra:
            out("VERIFY FAILED: raw GPT entries differ from the expected remainder: %s" % (bad + extra))
            return 5
    if ord_b != ord_a:
        out("note: table order of the remaining entries changed")
    if stub_only:
        verdict = predict()
        if verdict != "window":
            out("VERIFY FAILED: the legacy group predicts %r, not 'window'" % verdict)
            return 5
    out("removed; every remaining entry is unchanged")
    return 0


def _verify_recorded(gpt, created, install):
    """Every recorded partition that is on the disk must be byte-identical to what stage 1 recorded, must not be an
    entry of the table before the install and must not overlap another install's area or log. Returns the table."""
    before = {k.lower() for k in install.get("before", {})}
    prot = [tuple(x) for x in install.get("protected", [])]
    for name, r in created.items():
        gh = r["guid"].lower()
        if gh in before:
            raise Stop("recorded %s is an entry of the table before the install; refusing" % name)
        e = gpt.by_unique(bytes.fromhex(gh))
        if e is None:
            continue
        if e.raw.hex() != r["raw"].lower():
            raise Stop("partition recorded as %s is not what was recorded (its entry changed); refusing" % name)
        if any(not (e.last < pf or e.first > pl) for pf, pl in prot):
            raise Stop("recorded %s overlaps another install's area or log; refusing" % name)
    return gpt


def install_record(st):
    """The install record from a state file: what the installer wrote plus what stage 1 recorded."""
    inst = dict(st.get("install", {}))
    part = st.get("partition")
    if part and part.get("created"):
        inst["created"] = part["created"]
        inst["before"] = part["plan"]["before"]
        inst["protected"] = part["plan"].get("protected", [])
    return inst


def real_predict(run, disk="disk0", own_vgid=None):
    """The prediction gate of --stub-only: for every OpenBoot group that remains (the boot policy carries coih; the install being
    removed is excluded) read its installed slot and derive its verdict against the live raw table. Returns "window" only when
    there is at least one such group and every one is "window"; otherwise a text that names what is wrong (never "window")."""
    def gate():
        import accept
        import diskutil as du
        import entry
        import osenum
        import predict
        try:
            def out(argv):
                r = run(argv, capture_output=True)
                if r.returncode != 0 or not r.stdout:
                    raise accept.Refused("cannot read: %s" % " ".join(argv))
                return r.stdout
            conts = du.parse_containers(out(["diskutil", "apfs", "list", "-plist"]))
            vgmap = _vgmap(run, conts)
            texts = {}
            for g in osenum.groups(conts, {}, vgmap):
                r = osenum.bputil_d(run, g.vgid)
                if r.returncode != 0 or not r.stdout:
                    raise accept.Refused("cannot read: bputil -d -v %s" % g.vgid)
                texts[g.vgid] = r.stdout.decode("utf-8", "replace")
            every = osenum.groups(conts, texts, vgmap)
            groups = [g for g in every if g.coih and g.vgid.upper() != str(own_vgid or "").upper()]
            import sysinfo
            run_ref = entry.running_container(every, sysinfo.running_group(run))
            slots = entry.existing_slots(groups, preboot_for=lambda g: entry.preboot_of(g, run, conts, run_ref))
            if not slots:
                return "no remaining OpenBoot install to check"
            gpt = accept.read_gpt(run, disk)
            for vgid, slot in slots:
                v = predict.verdict_for(slot, gpt)
                if v != "window":
                    return "%s: %s" % (vgid, v)
            return "window"
        except (accept.Refused, Stop, OSError, ValueError, KeyError, TypeError, plistlib.InvalidFileException) as e:
            return "gate unreadable (%s)" % e
    return gate


def main(argv, run=subprocess.run, ask=input, out=print, predict=None, raw_reader=None):
    ap = argparse.ArgumentParser(prog="obinstall remove")
    ap.add_argument("--state", default=None, help="state file (default: %s, or $OB_STATE)" % state_mod.DEFAULT_PATH)
    ap.add_argument("--stub-only", action="store_true")
    ap.add_argument("--legacy-vgid")
    ap.add_argument("--other-mount")
    ap.add_argument("--other-dev")
    ap.add_argument("--disk", default="disk0")
    a = ap.parse_args(argv)
    try:
        install = install_record(state_mod.load(a.state or state_mod.default_path()))
    except state_mod.StateError as e:
        out("REFUSED: %s" % e)
        return 2
    if raw_reader is None:
        import accept
        raw_reader = lambda: accept.read_gpt(run, a.disk)  # noqa: E731
    other = {"mount": a.other_mount, "dev": a.other_dev} if a.other_mount and a.other_dev else None
    if a.stub_only and predict is None:
        predict = real_predict(run, a.disk, install.get("vgid"))
    return run_remove(run, ask, out, install, a.stub_only, a.legacy_vgid, other, predict, raw_reader, a.disk, a.state or state_mod.default_path())


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""`obinstall remove-legacy`: delete the legacy volume group after the adopting stub has booted Windows.

Run in the regular macOS as root. The legacy group lives inside the container that also holds the running macOS, so the partition
table is never changed: only `diskutil apfs deleteVolumeGroup <VGID>` (fallback: `deleteVolume` of the System volume, then of the Data
volume, each resolved by VolumeUUID right before the command). The container, a partition or a volume that is not in the legacy
group is never a target: the verbs that could hit them are refused by planner.guard_argv, and this module does not name them.

Every precondition refuses before any write:
  1. the running group is neither the legacy group nor an OpenBoot group;
  2. the state holds an adopt install of this legacy group with the hand-off done, and `obinstall verify` of the stub PASSES
     (the boot proof is `--boot-proof <s8 gate out dir>` judged by gatelines.py g4c1, or the strict disk log; a log that cannot be
     read is replaced by the typed word `boot-proven`; a wrong log is never);
  3. NVRAM boot-volume names the stub's group, and the device `bless --getBoot` names belongs to that group;
  4. the stub's own slot derives `window` on the live raw table (head and tail md5 are recorded);
  5. exactly one System and one Data volume carry the legacy group id, none of them the running system's;
  6. `alt-boot-volume` is absent.
Then the list, the typed word `delete-legacy`, the deletion under a Ctrl-C shield, and the after-checks (no volume with the group id,
raw table md5 equal, stub slot still `window`, boot-volume unchanged).

A locked volume that the system refuses to delete is a clean stop: nothing else runs and the group stays. Unlocking is tried only with
--unlock, through `diskutil apfs unlockVolume` on the terminal; no password is read, stored or printed here.

The deleteVolumeGroup / deleteVolume command shapes and the locked refusal are NOT proven on the real Mac (image tests only).
[SECURITY-CRITICAL: deletes volumes. Opus review.]
"""
import argparse
import contextlib
import hashlib
import json
import os
import plistlib
import re
import signal
import subprocess
import sys
from dataclasses import dataclass
from typing import Callable, Optional

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import bootvol  # noqa: E402
import devmap  # noqa: E402
import diskutil  # noqa: E402
import nvkey  # noqa: E402
import osenum  # noqa: E402
import planner  # noqa: E402
import state as state_mod  # noqa: E402
import sysinfo  # noqa: E402
import vgroups  # noqa: E402

UUID_RE = re.compile(r"^[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}$")
WORD = "delete-legacy"
PROVEN = "boot-proven"
INFO_TIMEOUT = 20
ACCEPT_NAME = "ob-apple-accept"
LEFTOVER_ROOTS = ("/System/Volumes/Preboot", "/System/Volumes/Recovery")


class Refuse(Exception):
    """A precondition failed: nothing was written."""


class Stop(Exception):
    """Stopped cleanly before a write, or after a refused one that left the disk as it was."""


def _text(r):
    return ((getattr(r, "stdout", b"") or b"") + (getattr(r, "stderr", b"") or b"")).decode("utf-8", "replace")


def _info(run, ident):
    """`diskutil info -plist <dev or uuid>` as a dict, None when it does not answer; a hang is a Stop."""
    try:
        r = run(["diskutil", "info", "-plist", ident], capture_output=True, stdin=subprocess.DEVNULL, timeout=INFO_TIMEOUT)
    except subprocess.TimeoutExpired:
        raise Stop("diskutil info %s did not answer within %d s; nothing was deleted" % (ident, INFO_TIMEOUT))
    if r.returncode != 0 or not r.stdout:
        return None
    try:
        d = plistlib.loads(r.stdout)
    except (ValueError, plistlib.InvalidFileException):
        return None
    return d if isinstance(d, dict) else None


def _group_of(run, dev):
    d = _info(run, dev)
    return str((d or {}).get("APFSVolumeGroupID") or "").upper()


def _nv_p(run):
    r = run(["nvram", "-p"], capture_output=True)
    if r.returncode != 0:
        raise Refuse("cannot read NVRAM (nvram -p)")
    return r.stdout.decode("utf-8", "replace") if isinstance(r.stdout, (bytes, bytearray)) else str(r.stdout)


def _nv_value(text, name):
    for line in text.splitlines():
        key, sep, val = line.partition("\t")
        if sep and key == name:
            return val.strip()
    return None


def gpt_md5(run, disk="disk0"):
    """(md5 of the raw head, md5 of the raw tail) of the whole-disk partition table: the same block counts the table reader uses."""
    import gptread
    r = run(["diskutil", "info", "-plist", disk], capture_output=True)
    if r.returncode != 0:
        raise Stop("diskutil info %s failed" % disk)
    info = plistlib.loads(r.stdout)
    size, bs = info.get("TotalSize"), info.get("DeviceBlockSize")
    if not size or not bs or size % bs:
        raise Stop("disk size or block size unknown for %s" % disk)
    nsze = size // bs
    _, hl, tl, _ = gptread.dims(bs)
    raw = "/dev/r" + disk
    head = run(["dd", "if=" + raw, "bs=%d" % bs, "count=%d" % hl], capture_output=True)
    tail = run(["dd", "if=" + raw, "bs=%d" % bs, "skip=%d" % (nsze - tl), "count=%d" % tl], capture_output=True)
    if head.returncode != 0 or tail.returncode != 0:
        raise Stop("raw table read failed")
    return hashlib.md5(head.stdout).hexdigest(), hashlib.md5(tail.stdout).hexdigest()


def stub_verdict(run, vgid, disk="disk0"):
    """The derive verdict of the stub's own slot (the object its policy names, in its own Preboot) on the live raw table."""
    import accept
    import predict
    try:
        slot = accept._find_slot(run, vgid, accept.read_slot)
        return predict.verdict_for(slot, accept.read_gpt(run, disk))
    except (accept.Refused, OSError, ValueError, KeyError) as e:
        raise Refuse("the stub's slot cannot be read: %s" % e)


def run_verify(run, seal_path, out, boot_proof=None):
    """(exit code, [Check]) of `obinstall verify` for the stub's seal.json with the real readers. With boot_proof (the s8 gate's
    output directory) the boot is judged from it and the disk log is not read."""
    import verify
    with open(seal_path) as f:
        seal = json.load(f)
    read_log, apple_state = verify.default_readers(run, seal["vgid"])
    return verify.run_verify(seal, run, read_log, None, apple_state, out, boot_proof=boot_proof)


def leftovers(run, vgid):
    """[(path, KiB text)] of the group's directories in the shared role volumes, when they are mounted and still there."""
    found = []
    for root in LEFTOVER_ROOTS:
        p = os.path.join(root, vgid)
        if os.path.isdir(p):
            r = run(["du", "-sk", p], capture_output=True)
            size = r.stdout.decode("utf-8", "replace").split()[0] if r.returncode == 0 and r.stdout else "?"
            found.append((p, size))
    return found


@contextlib.contextmanager
def ctrl_c_shield():
    """Ignore Ctrl-C while the deletion runs, so an interrupt never stops it half-way."""
    try:
        old = signal.signal(signal.SIGINT, signal.SIG_IGN)
    except ValueError:  # not the main thread
        yield
        return
    try:
        yield
    finally:
        signal.signal(signal.SIGINT, old)


@dataclass
class Deps:
    """Everything that reads or writes outside the injected runner; tests replace them."""
    is_root: Callable = lambda: os.geteuid() == 0
    verify: Optional[Callable] = None        # (run, seal_path, out, boot_proof) -> (rc, checks)
    stub_verdict: Optional[Callable] = None  # (run, vgid, disk) -> verdict text
    gpt_md5: Optional[Callable] = None       # (run, disk) -> (head md5, tail md5)
    leftovers: Optional[Callable] = None     # (run, vgid) -> [(path, size)]
    shield: Optional[Callable] = None        # () -> context manager

    def fill(self):
        self.verify = self.verify or run_verify
        self.stub_verdict = self.stub_verdict or stub_verdict
        self.gpt_md5 = self.gpt_md5 or gpt_md5
        self.leftovers = self.leftovers or leftovers
        self.shield = self.shield or ctrl_c_shield
        return self


def _gb(n):
    return "%.1f GB" % (n / 1e9)


def _groups(run):
    """(containers, vgmap, groups) with the real group ids; the boot policy of every group is read for its coih."""
    r = run(["diskutil", "apfs", "list", "-plist"], capture_output=True)
    if r.returncode != 0 or not r.stdout:
        raise Refuse("cannot read the APFS volumes (diskutil apfs list)")
    conts = diskutil.parse_containers(r.stdout)
    try:
        vgmap = vgroups.volume_groups(run, conts)
    except vgroups.VGroupError as e:
        raise Refuse(str(e))
    texts = {}
    for g in osenum.groups(conts, {}, vgmap):
        b = osenum.bputil_d(run, g.vgid)
        texts[g.vgid] = (b.stdout if b.returncode == 0 else b"").decode("utf-8", "replace")
    return conts, vgmap, osenum.groups(conts, texts, vgmap)


def _check_verify(run, deps, seal_path, ask, out, boot_proof=None):
    """Precondition 2b: `verify` of the stub passes. A log that cannot be read (and nothing else failing) may be replaced by the
    typed word `boot-proven`; a log that reads but disagrees never."""
    try:
        rc, checks = deps.verify(run, seal_path, lambda t: out("verify: " + t), boot_proof)
    except (OSError, ValueError, KeyError) as e:
        raise Refuse("verify of the stub cannot run: %s" % e)
    if rc == 0:
        return
    bad = [c for c in checks if c.status == "fail"]
    only_log = bool(bad) and all(c.name.startswith("log-") and c.detail.startswith("log unreadable") for c in bad)
    if not only_log:
        raise Refuse("verify of the stub does not pass (%s)" % ", ".join(c.name for c in bad))
    out("the OBLLLOG of the stub's boot cannot be read; proof that the stub booted Windows is then the operator's word")
    if ask('Type "%s" if the stub has booted OpenBoot and Windows: ' % PROVEN).strip() != PROVEN:
        raise Refuse("no verified boot of the stub and no `%s`" % PROVEN)


def _volume_rows(run, legacy, grp):
    rows = []
    for role, dev in (("System", grp["system"]), ("Data", grp["data"])):
        d = _info(run, dev)
        if d is None:
            raise Refuse("cannot read volume %s of group %s" % (dev, legacy))
        if str(d.get("APFSVolumeGroupID") or "").upper() != legacy:
            raise Refuse("volume %s is not in group %s" % (dev, legacy))
        uid = str(d.get("VolumeUUID") or d.get("DiskUUID") or "").upper()
        if not UUID_RE.match(uid):
            raise Refuse("volume %s has no VolumeUUID" % dev)
        used = d.get("CapacityInUse") or d.get("TotalSize") or 0
        rows.append({"role": role, "dev": dev, "uuid": uid, "name": str(d.get("VolumeName") or ""),
                     "locked": bool(d.get("Locked")), "size": int(used)})
    return rows


def _resolve(run, row, legacy, disk):
    """The volume's device NOW (by VolumeUUID), checked once more to be in the legacy group."""
    try:
        dev = devmap.resolve_volume(row["uuid"], run, disk)
    except devmap.DevmapError as e:
        raise Stop("%s volume %s not resolved: %s" % (row["role"], row["uuid"], e))
    if _group_of(run, dev) != legacy:
        raise Stop("%s is not in group %s any more; nothing more is deleted" % (dev, legacy))
    return dev


def _locked_refusal(run, rows, r):
    t = _text(r).lower()
    if "locked" in t or "-69582" in t:
        return True
    for row in rows:
        d = _info(run, row["uuid"])
        if d and d.get("Locked"):
            return True
    return False


def _delete(run, out, rows, legacy, disk, unlock, grun):
    """Returns 0 deleted, 3 clean stop (nothing deleted), 4 failed (maybe half done)."""
    argv = ["diskutil", "apfs", "deleteVolumeGroup", legacy]
    r = grun(argv, capture_output=True)
    if r.returncode == 0:
        return 0
    if _locked_refusal(run, rows, r):
        if not unlock:
            out("STOPPED: the system refuses to delete the locked volumes of group %s; nothing was deleted, the group stays "
                "(pass --unlock to unlock them from this terminal first)" % legacy)
            return 3
        for row in sorted(rows, key=lambda x: x["role"] != "Data"):
            dev = _resolve(run, row, legacy, disk)
            if (_info(run, dev) or {}).get("Locked"):
                if grun(["diskutil", "apfs", "unlockVolume", dev]).returncode != 0:  # the terminal asks; nothing is read here
                    out("STOPPED: %s was not unlocked; nothing was deleted, the group stays" % dev)
                    return 3
        r = grun(argv, capture_output=True)
        if r.returncode == 0:
            return 0
        out("STOPPED: deleteVolumeGroup still refused after unlocking (%s); the group stays" % _text(r).strip()[:200])
        return 3
    out("deleteVolumeGroup failed (%s); deleting the System volume, then the Data volume, one by one" % _text(r).strip()[:200])
    for role in ("System", "Data"):
        row = next(x for x in rows if x["role"] == role)
        dev = _resolve(run, row, legacy, disk)
        if grun(["diskutil", "apfs", "deleteVolume", dev]).returncode != 0:
            out("FAILED: deleteVolume %s (%s volume of group %s); check `diskutil apfs list` before anything else" % (dev, role, legacy))
            return 4
    return 0


def _clear_accept(run, out, legacy_iid):
    """Delete ob-apple-accept only when it is bound to the legacy install id."""
    import accept
    try:
        cur = accept.nv_get(run)
    except accept.Refused as e:
        out("note: ob-apple-accept not checked: %s" % e)
        return
    if cur is None:
        out("accept: none stored")
        return
    p = accept.parse_value(cur.upper())
    if p is None or p[0].hex() != str(legacy_iid).lower():
        out("accept: the stored %s is not bound to the legacy install; left as it is" % ACCEPT_NAME)
        return
    if run(["nvram", "-d", nvkey.key(ACCEPT_NAME)]).returncode != 0:
        out("FAILED: could not delete %s" % ACCEPT_NAME)
        return
    out("accept: %s of the legacy install deleted" % ACCEPT_NAME)


def _retire(state_path, st, legacy, stub_vgid):
    inst = st.get("install") or {}
    rec = inst.pop("adopted", None)
    st["install"] = inst
    st.setdefault("history", []).append({"legacy_removed": {"vgid": legacy, "adopted": rec}})
    st["nvram_owner"] = stub_vgid
    state_mod.save(state_path, st)


def run_remove_legacy(run, ask, out, legacy, state_path, dry_run=False, unlock=False, seal_path=None, disk="disk0", deps=None,
                      boot_proof=None):
    """Returns 0 ok (or dry run), 1 not confirmed, 2 refused, 3 stopped (the group stays), 4 command failed, 5 verification failed."""
    deps = (deps or Deps()).fill()
    legacy = str(legacy or "").upper()
    if not UUID_RE.match(legacy):
        out("REFUSED: --legacy-vgid is not a UUID")
        return 2

    def grun(argv, **kw):  # every command of the deletion goes through the verb guard; only the explicit exception is allowed
        planner.guard_argv(argv, allow=planner.REMOVE_LEGACY_ALLOW)
        return run(argv, **kw)

    try:
        return _go(run, grun, ask, out, legacy, state_path, dry_run, unlock, seal_path, disk, deps, boot_proof)
    except Refuse as e:
        out("REFUSED: %s; nothing was deleted" % e)
        return 2
    except Stop as e:
        out("STOPPED: %s" % e)
        return 3
    except (state_mod.StateError, sysinfo.Refused) as e:
        out("REFUSED: %s; nothing was deleted" % e)
        return 2


def _go(run, grun, ask, out, legacy, state_path, dry_run, unlock, seal_path, disk, deps, boot_proof=None):
    if not deps.is_root():
        raise Refuse("remove-legacy runs as root (sudo)")
    st = state_mod.load(state_path)
    conts, vgmap, grps = _groups(run)

    # 1. the running group
    running = sysinfo.running_group(run)
    if not running:
        raise Refuse("cannot read the running volume group (/chosen apfs-preboot-uuid)")
    if running == legacy:
        raise Refuse("the running system is the legacy group itself")
    rg = osenum.find_openboot(grps, running)
    if rg is None:
        raise Refuse("the running group %s is not among the volume groups" % running)
    if rg.coih or rg.label == planner.NEW_LABEL:
        raise Refuse("the running group %s is an OpenBoot group; run this from Macintosh HD" % running)
    out("remove-legacy: running group %s (%s): ok" % (running, rg.label))

    # 2. the adopt install and its verify
    inst = st.get("install") or {}
    ad = inst.get("adopted") or {}
    stub = str(inst.get("vgid") or "").upper()
    if not stub or str(ad.get("from_vgid") or "").upper() != legacy:
        raise Refuse("the state holds no adopt install of group %s" % legacy)
    if stub == legacy or not st.get("handoff_done"):
        raise Refuse("the adopt install's hand-off is not done in the state (step 2 never started)")
    sg = osenum.find_openboot(grps, stub)
    if sg is None or not sg.coih:
        raise Refuse("the stub group %s has no installed OpenBoot object (no coih in its policy)" % stub)
    sp = seal_path or os.path.join(os.path.dirname(os.path.abspath(state_path)), "work", "seal.json")
    try:
        with open(sp) as f:
            sealed = json.load(f)
    except (OSError, ValueError) as e:
        raise Refuse("the stub's seal.json is unreadable (%s)" % e)
    if str(sealed.get("vgid", "")).upper() != stub:
        raise Refuse("seal.json belongs to volume group %s, not the stub %s" % (sealed.get("vgid"), stub))
    _check_verify(run, deps, sp, ask, out, boot_proof)
    out("remove-legacy: adopt install %s (install %s, adopted from %s), step 2 done, verify PASS"
        % (stub, str(sealed.get("install_id8")), legacy))

    # 3. boot-volume
    nvp = _nv_p(run)
    bv = bootvol.parse_nvram_p(nvp)
    if bv is None or bv.vgid != stub:
        raise Refuse("boot-volume does not name the stub group %s" % stub)
    gb = run(["bless", "--getBoot"], capture_output=True)
    devs = [w.replace("/dev/", "") for w in _text(gb).split()] if gb.returncode == 0 else []
    devs = [w for w in devs if re.match(r"^disk\d+s\d+$", w)]
    if not devs or any(_group_of(run, w) != stub for w in devs):
        raise Refuse("the device `bless --getBoot` names is not in the stub group %s" % stub)
    boot_before = _nv_value(nvp, "boot-volume")
    out("remove-legacy: boot-volume -> %s: ok (bless --getBoot %s, group %s)" % (stub, " ".join(devs), stub))

    # 4. the stub's slot on the live table
    v = deps.stub_verdict(run, stub, disk)
    if v != "window":
        raise Refuse("the stub's slot derives %r on the live table, not 'window'" % v)
    h0, t0 = deps.gpt_md5(run, disk)
    out("remove-legacy: %s slot on the live table: window" % stub)
    out("remove-legacy: raw GPT head md5 %s, tail md5 %s (recorded)" % (h0, t0))

    # 5. composition
    grp = vgmap.get(legacy)
    if grp is None:
        raise Refuse("no volume group %s on this Mac" % legacy)
    if len(grp["systems"]) != 1 or len(grp["datas"]) != 1:
        raise Refuse("group %s has %d System and %d Data volumes (exactly one of each expected)"
                     % (legacy, len(grp["systems"]), len(grp["datas"])))
    rows = _volume_rows(run, legacy, grp)

    # 6. alt-boot-volume
    if _nv_value(nvp, "alt-boot-volume") is not None:
        raise Refuse("alt-boot-volume is set; a one-shot boot is pending")

    out("will delete volume group %s (container %s stays, the partition table is not changed):" % (legacy, grp["container"]))
    for row in sorted(rows, key=lambda x: x["role"] != "System"):
        out("  %-8s %-18s %-7s %s  %s%s" % (row["dev"], '"%s"' % row["name"], row["role"], row["uuid"], _gb(row["size"]),
                                            "  locked" if row["locked"] else ""))
    out("  then: report Preboot/Recovery leftovers; LocalPolicy: `bputil -r %s` in a later 1TR; NVRAM %s (legacy id only)" % (legacy, ACCEPT_NAME))
    out("command: diskutil apfs deleteVolumeGroup %s" % legacy)
    if dry_run:
        out("dry run: nothing changed")
        return 0
    try:
        typed = ask('Type "%s" to delete the legacy group: ' % WORD).strip()
    except EOFError:
        typed = ""
    if typed != WORD:
        out("not confirmed, nothing changed")
        return 1

    with deps.shield():
        rc = _delete(run, out, rows, legacy, disk, unlock, grun)
    if rc:
        return rc

    # after: the record first (the volumes are gone), then the checks
    _retire(state_path, st, legacy, stub)
    bad = []
    try:
        left = vgroups.volume_groups(run, diskutil.parse_containers(run(["diskutil", "apfs", "list", "-plist"], capture_output=True).stdout))
        if legacy in left:
            bad.append("a volume with the group id %s is still there" % legacy)
    except (vgroups.VGroupError, ValueError, plistlib.InvalidFileException, KeyError) as e:
        bad.append("the volume list cannot be re-read (%s)" % e)
    try:
        if deps.gpt_md5(run, disk) != (h0, t0):
            bad.append("the raw partition table changed")
        v2 = deps.stub_verdict(run, stub, disk)
        if v2 != "window":
            bad.append("the stub's slot derives %r now" % v2)
    except (Stop, Refuse) as e:
        bad.append(str(e))
    try:
        if _nv_value(_nv_p(run), "boot-volume") != boot_before:
            bad.append("boot-volume changed")
    except Refuse as e:
        bad.append(str(e))
    left_over = deps.leftovers(run, legacy)
    for path, size in left_over:
        out("leftover: %s (%s KiB); removed by `bputil -r %s` / macOS, not here" % (path, size, legacy))
    out("LocalPolicy: in a later 1TR run `bputil -r %s`" % legacy)
    _clear_accept(run, out, ad.get("from_install_id", ""))
    if bad:
        out("VERIFY FAILED: %s" % "; ".join(bad))
        return 5
    out("removed: group %s; GPT unchanged; %s window; boot-volume unchanged; nvram owner = %s" % (legacy, stub, stub))
    return 0


def main(argv, run=subprocess.run, ask=input, out=print, deps=None):
    ap = argparse.ArgumentParser(prog="obinstall remove-legacy")
    ap.add_argument("--legacy-vgid", required=True)
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--unlock", action="store_true", help="on a locked-volume refusal, unlock the volumes (the terminal asks for the password) and retry")
    ap.add_argument("--state", default=None, help="state file (default: %s, or $OB_STATE)" % state_mod.DEFAULT_PATH)
    ap.add_argument("--seal", default=None, help="seal.json of the stub (default: work/seal.json next to the state file)")
    ap.add_argument("--boot-proof", default=None, metavar="DIR",
                    help="output directory of `live-adopt.sh s8` (its PASS report names the stub's id8); the boot is judged from it, "
                         "not from the disk log (a release object writes none)")
    ap.add_argument("--disk", default="disk0")
    a = ap.parse_args(argv)
    return run_remove_legacy(run, ask, out, a.legacy_vgid, a.state or state_mod.default_path(), a.dry_run, a.unlock, a.seal, a.disk, deps,
                             boot_proof=a.boot_proof)


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

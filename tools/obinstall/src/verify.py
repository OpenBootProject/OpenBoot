# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""obinstall verify (Task 4.12): after the first boot of an install, read-only checks against the seal record.

seal.json (written when the slot is sealed; this shape is defined here and must match the sealing code):
  install_id8        8 hex characters of the install id
  vgid               volume group id of the install
  object_md5         md5 of the installed boot object (the 50331648-byte payload)
  mode               log mode of the install (1 = no OBLLLOG)
  window_line        the exact window line `tools/slot/expect.py` predicts
  keyset_line        the exact `sb: keyset pk=... kek=... db=...` line of the enrolled key set
  nvram              {ob-variable: expected value}; absent or empty with nvram_skipped = true when another install owns them
  nvram_skipped      true when this install wrote no ob-* variable

Every check is independent; one failing check never hides another. Mode-1 installs have no log: those checks are `n/a`.
Nothing is written. The OBLLLOG text, the installed object and the Apple-set state come from injected readers.
"""
import argparse
import json
import os
import subprocess
import sys
from dataclasses import dataclass

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import nvkey  # noqa: E402

PAYLOAD = 50331648
WRAP = 75
PREBOOT = "/System/Volumes/Preboot"


@dataclass(frozen=True)
class Check:
    name: str
    status: str  # pass | fail | na
    detail: str = ""


def installed_payload_md5(vgid, coih_words, run=subprocess.run, preboot=None):
    """md5 of the payload of the one kernelcache.custom.<coih> file of this volume group (entry.installed_object), or None.
    The group's own Preboot is used: the running container's, or another container's mounted read-only (entry.preboot_of_vgid).
    `preboot` is a ready path (tests)."""
    import hashlib
    import entry
    try:
        if preboot is not None:
            path = entry.installed_object(vgid, coih_words, preboot)
            with open(path, "rb") as fh:
                b = fh.read()
        else:
            with entry.preboot_of_vgid(run, vgid) as pre:
                with open(entry.installed_object(vgid, coih_words, pre), "rb") as fh:
                    b = fh.read()
    except (entry.EntryError, OSError):
        return None
    if len(b) < WRAP + PAYLOAD:
        return None
    return hashlib.md5(b[WRAP:WRAP + PAYLOAD]).hexdigest()


def run_verify(seal, run=subprocess.run, read_log=None, read_installed=None, apple_state=None, out=print, boot_proof=None):
    """Returns (exit code, [Check]). read_log() -> OBLLLOG text of the last boot (root, raw read); apple_state() -> (equal: bool, accept_present: bool).
    boot_proof: the output directory of the s8 gate (boot_proof.py); when given it replaces the disk-log checks (a release object
    writes no disk log) and the log is not read."""
    checks = []
    vgid = seal["vgid"]

    import osenum
    cp = osenum.bputil_d(run, vgid)
    ctext = cp.stdout.decode("utf-8", "replace") if cp.returncode == 0 else ""
    coih = [l for l in ctext.splitlines() if "coih" in l]
    checks.append(Check("coih", "pass" if coih else "fail", coih[0].strip() if coih else "no coih line in the policy"))

    words = osenum.coih_words(ctext)
    if read_installed is None:
        read_installed = lambda v, w: installed_payload_md5(v, w, run)  # noqa: E731
    md5 = read_installed(vgid, words) if coih else None
    if md5 is None:
        checks.append(Check("installed-object", "fail", "installed object not identified"))
    elif md5 != seal["object_md5"]:
        checks.append(Check("installed-object", "fail", "installed payload md5 %s, sealed %s" % (md5, seal["object_md5"])))
    else:
        checks.append(Check("installed-object", "pass", md5))

    if seal.get("nvram_skipped") or not seal.get("nvram"):
        checks.append(Check("nvram-defaults", "na", "skipped, other install"))
    else:
        bad = []
        for k, v in sorted(seal["nvram"].items()):
            r = run(["nvram", nvkey.key(k)], capture_output=True)
            got = r.stdout.decode("utf-8", "replace").strip().split("\t", 1)[-1] if r.returncode == 0 else None
            if got != v:
                bad.append("%s=%r (want %r)" % (k, got, v))
        checks.append(Check("nvram-defaults", "fail" if bad else "pass", "; ".join(bad)))

    # no log-wlan: `wlan: fw ok` is printed after the last disk-log sync of the boot path, so a disk log can never hold it
    log_names = ("log-obslot", "log-window", "log-mtfw", "log-keyset")
    if boot_proof:
        import boot_proof as bp
        ok, why = bp.check(boot_proof, seal["install_id8"])
        checks.append(Check("boot-proof", "pass" if ok else "fail", why))
    elif int(seal["mode"]) == 1:
        for n in log_names:
            checks.append(Check(n, "na", "no log"))
    else:
        try:
            text = read_log() if read_log else ""
            log_err = ""
        except Exception as e:  # noqa: BLE001 - any reader failure is a failed check, never a crash
            text, log_err = "", "log unreadable: %s" % e
        i = text.rfind("obslot: id=")
        tail = text[i:] if i >= 0 else ""
        lines = [l.strip() for l in tail.splitlines()]
        want = (
            ("log-obslot", "obslot: id=%s vgid=ok mode=%s src=measured" % (seal["install_id8"], seal["mode"])),
            ("log-window", seal["window_line"]),
            ("log-mtfw", "mtfw: load ok src=slot"),
            ("log-keyset", seal["keyset_line"]),
        )
        for n, w in want:
            if i < 0:
                checks.append(Check(n, "fail", log_err or ("no obslot line in the log (%s)" % w)))
            else:
                checks.append(Check(n, "pass" if any(w in l for l in lines) else "fail", w))

    if apple_state is None:
        checks.append(Check("apple-set", "fail", "no reader"))
    else:
        try:
            equal, accepted = apple_state()
            state_err = ""
        except Exception as e:  # noqa: BLE001
            equal, accepted, state_err = False, False, "apple set unreadable: %s" % e
        if state_err:
            checks.append(Check("apple-set", "fail", state_err))
        elif equal:
            checks.append(Check("apple-set", "pass", "equals the slot's set"))
        elif accepted:
            checks.append(Check("apple-set", "pass", "differs, accept value present"))
        else:
            checks.append(Check("apple-set", "fail", "differs from the slot's set and no accept value"))

    for c in checks:
        out("%-4s %-16s %s" % (c.status.upper(), c.name, c.detail))
    failed = [c.name for c in checks if c.status == "fail"]
    out("verify: %s" % ("FAIL (%s)" % ", ".join(failed) if failed else "PASS"))
    return (1 if failed else 0), checks


def default_readers(run, vgid, slot_reader=None, gpt_reader=None):
    """(read_log, apple_state) over the real system, both read-only. The install's slot is read once, from the object the
    group's policy names (coih) in the group's own Preboot (accept._find_slot); the log partition comes from the slot's log GUID."""
    import accept
    import oblog
    slot_reader = slot_reader or accept.read_slot
    gpt_reader = gpt_reader or accept.read_gpt
    cache = []

    def slot():
        if not cache:
            cache.append(accept._find_slot(run, vgid, slot_reader))
        return cache[0]

    def read_log():
        s = slot()
        if s["log_guid"] == accept.ZERO16:
            raise oblog.OblogError("the slot names no log partition")
        return oblog.read_newest_block(s["log_guid"], run)

    def apple_state():
        s = slot()
        g = gpt_reader(run)
        if not accept.diff_lines(s, g):
            return True, False
        try:
            sha, _ = accept.evaluate(s, g)
        except accept.Refused:
            return False, False  # a rule other than the Apple-set rule fails: not acceptable, no accept can help
        want = accept.accept_value(s["install_id"], sha)
        return False, accept.nv_get(run) == want

    return read_log, apple_state


def main(argv, run=subprocess.run, out=print, read_log=None, apple_state=None, read_installed=None):
    ap = argparse.ArgumentParser(prog="obinstall verify")
    ap.add_argument("--seal", required=True, help="seal.json of the install")
    ap.add_argument("--boot-proof", default=None, metavar="DIR",
                    help="output directory of `live-adopt.sh s8` (its PASS report names the install id); replaces the disk-log checks")
    a = ap.parse_args(argv)
    try:
        with open(a.seal) as f:
            seal = json.load(f)
        for k in ("install_id8", "vgid", "object_md5", "mode", "window_line", "keyset_line"):
            if k not in seal:
                raise ValueError("seal.json lacks %s" % k)
    except (OSError, ValueError) as e:
        out("REFUSED: %s" % e)
        return 2
    if read_log is None or apple_state is None:
        d_log, d_state = default_readers(run, seal["vgid"])
        read_log = read_log or d_log
        apple_state = apple_state or d_state
    return run_verify(seal, run, read_log, read_installed, apple_state, out, boot_proof=a.boot_proof)[0]


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

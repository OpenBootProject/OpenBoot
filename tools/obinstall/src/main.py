# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Installer entry: subcommands, preflight, plan, typed confirmation, verified backup, stage 1. Runner and prompts are injected.

  obinstall [install] [--dry-run] [--no-log] [--stub-only] [--stop-before-handoff] [--no-backup] [--shrink-to <size>]
            [--local <release dir>] [--bundle <dir>] [--keyset <id>] [--device <toml>]
  obinstall install --adopt <vgid>             adopt the Windows area and log of the OpenBoot install in that group: only the stub
                                               container is created, no ESP, no Windows partitions; the group stays as the rollback
  obinstall install --adopt <vgid> --placement container --bundle <member-list dir>
                                               the stub is a volume group INSIDE the running macOS's APFS container: no partition is
                                               made, the GPT must stay byte for byte as it is, nothing is written under Preboot or
                                               Recovery from macOS (a 1TR fill does that). The bundle is made by
                                               `local_source.py --member-list <dir> ...` (digests, no copies)
  obinstall fetch [--local <release dir>] [--bundle <dir>] [--keyset <id>] [--device <toml>]
                                               the read-only inputs of an install (release object, pinned bundle, firmware, admin
                                               users) are fetched and checked; nothing is written to the disk
  obinstall update --vgid <install>            update the boot object of an existing OpenBoot group
  obinstall update --legacy-vgid <uuid>        the legacy group (an update target only, never selected by label)
  obinstall check                              derive verdict of every installed slot against the live table (read-only)
  obinstall accept-apple | remove              their own parsers (accept.py, remove.py)
  obinstall remove-legacy --legacy-vgid <uuid> [--dry-run] [--unlock]
                                               delete the legacy volume group after the adopting stub has booted (remove_legacy.py)
  obinstall handoff | verify                   their own parsers (handoff.py, verify.py)
  rollback, fw-refresh, capture                not in this build (exit 3)

Order of an install: preflight (reads only) -> plan -> partition preview (the exact commands and the prediction) -> `--dry-run`
stops here -> hooks available? -> typed `install` -> prepare (release object, bundle, firmware, admin users: reads only) -> verified
backup (or, with `--no-backup`, the loud typed words) -> stage 1 steps: partition (shrink first when asked, prediction gate before,
re-read and recheck after), stub, seal, ESP, step 2. Nothing is written before the typed word.
"""
import argparse
import dataclasses
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import accept  # noqa: E402
import backup  # noqa: E402
import diskutil  # noqa: E402
import entry  # noqa: E402
import hooks as hooks_mod  # noqa: E402
import osenum  # noqa: E402
import partition  # noqa: E402
import gptread  # noqa: E402
import predict  # noqa: E402
import planner  # noqa: E402
import preflight  # noqa: E402
import resize as resize_mod  # noqa: E402
import stage1  # noqa: E402
import state as state_mod  # noqa: E402
import sysinfo  # noqa: E402
import ui  # noqa: E402
import vgroups  # noqa: E402
from sysinfo import Refused  # noqa: E402

DEFAULT_DEVICE = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "devices", "t6050", "j716s.toml")
NOT_IN_BUILD = ("rollback", "fw-refresh", "capture")
SUBCOMMANDS = ("install", "update", "check", "fetch", "accept-apple", "remove", "remove-legacy", "handoff", "verify") + NOT_IN_BUILD


def _out(run, argv):
    r = run(argv, capture_output=True)
    return r.stdout if r.returncode == 0 else b""


def version_check(out=print):
    """Smoke check for the bundled runtime: prints the release version, touches nothing."""
    vf = os.path.join(os.path.dirname(os.path.dirname(os.path.abspath(__file__))), "VERSION")
    try:
        with open(vf, encoding="utf-8") as f:
            ver = f.read().strip()
    except OSError:
        ver = "unknown"
    out("obinstall %s python %s" % (ver, sys.version.split()[0]))
    return 0


def _parser():
    ap = argparse.ArgumentParser(prog="obinstall")
    ap.add_argument("--dry-run", action="store_true")
    ap.add_argument("--vgid")
    ap.add_argument("--legacy-vgid")
    ap.add_argument("--adopt", default=None, metavar="VGID", help="install: adopt the area and log of the OpenBoot install in this volume group (stub only)")
    ap.add_argument("--rollback-object", default=None, metavar="PATH", help="install --adopt: an older slot-capable object (listed in the manifest's rollback_objects) to rebind to the stub as its rollback")
    ap.add_argument("--state", default=None, help="state file (default: %s, or $OB_STATE)" % state_mod.DEFAULT_PATH)
    ap.add_argument("--device", default=DEFAULT_DEVICE, help="device descriptor (devices/<soc>/<board>.toml; default: the release's)")
    ap.add_argument("--installed-keyset", default=None, help="update: the key-set id sealed in the installed seal.json")
    ap.add_argument("--new-keyset", default=None, help="update: the key-set id of the new object (the manifest's secureboot_keyset)")
    ap.add_argument("--backup-ack", action="store_true", help="accepted and ignored (kept for old command lines): the installer takes its own verified backup")
    ap.add_argument("--no-backup", action="store_true", help="skip the installer's own verified backup (loud typed confirmation)")
    ap.add_argument("--shrink-to", default=None, metavar="SIZE", help="shrink the running macOS's container to SIZE (300GB, 280GiB, 322122547200B or min) to make room")
    ap.add_argument("--bundle", default=None, help="a directory that already holds the pinned restore bundle (stub-bundle.json); with --placement container: the member list made by local_source.py --member-list")
    ap.add_argument("--placement", choices=("gap", "container"), default="gap", help="gap (default): the stub is a new partition in a free gap; container: a volume group inside the running macOS's container (needs --adopt and --bundle)")
    ap.add_argument("--keyset", default=None, help="the Secure Boot key-set id of the object (default: the manifest's secureboot_keyset)")
    ap.add_argument("--backup-dir", default=None)
    ap.add_argument("--lab-console-user", default=None, metavar="NAME", help="LAB ONLY: for owner-run sessions over ssh as root (no one logged in at the screen): an existing administrator account NAME (never root) stands in for the console user. A normal install refuses without a logged-in administrator console")
    ap.add_argument("--no-log", action="store_true")
    ap.add_argument("--stub-only", action="store_true")
    ap.add_argument("--stop-before-handoff", action="store_true")
    ap.add_argument("--disk", default="disk0")
    ap.add_argument("--local", default=None, help="the release directory (openboot.bin, manifest.json); default $OB_RELEASE_DIR")
    return ap


def _collect(run, disk):
    si = sysinfo.collect(run)
    disk_raw = _out(run, ["diskutil", "list", "-plist"])
    apfs_raw = _out(run, ["diskutil", "apfs", "list", "-plist"])
    conts = diskutil.parse_containers(apfs_raw)
    try:
        vgmap = vgroups.volume_groups(run, conts)
    except vgroups.VGroupError as e:
        raise Refused(str(e))
    texts = {}
    for g in osenum.groups(conts, {}, vgmap):
        r = osenum.bputil_d(run, g.vgid)
        texts[g.vgid] = (r.stdout if r.returncode == 0 else b"").decode("utf-8", "replace")
    return si, disk_raw, apfs_raw, osenum.groups(conts, texts, vgmap)


def _staged_only(run, si, grps, apfs_raw):
    """The running group's update state for preflight.settle_pending: reads Preboot, `sw_vers` and `bputil -d -v` only.
    Any failure to read is False (the pending-macos-update refusal stays)."""
    try:
        vgid = si.chosen_preboot_uuid
        g = next((x for x in grps if x.vgid.upper() == str(vgid or "").upper()), None)
        if g is None:
            return False
        r = run(["sw_vers", "-buildVersion"], capture_output=True)
        build = r.stdout.decode("utf-8", "replace").strip() if r.returncode == 0 else ""
        b = osenum.bputil_d(run, g.vgid)
        nsih = osenum.nsih_words(b.stdout.decode("utf-8", "replace") if b.returncode == 0 else "")
        conts = diskutil.parse_containers(apfs_raw)
        with entry.preboot_of(g, run, conts, entry.running_container(grps, vgid)) as pre:
            return preflight.staged_not_applied(pre, g.vgid, build, nsih[0] if nsih else None)
    except Exception:
        return False


def main(argv, run=subprocess.run, ask=input, out=print, hooks=None, env=None, password=None, handoff_fn=None, ctx_args=None):
    """ctx_args: overrides of hooks.Ctx fields (tests: ops, esp_ops, transport, sealer, preboot, repair_dir, work_dir)."""
    argv = list(argv)
    if "--version-check" in argv:
        return version_check(out)
    cmd = "install"
    if argv and argv[0] in SUBCOMMANDS:
        cmd, argv = argv[0], argv[1:]
    if cmd == "accept-apple":
        return accept.main(argv, run, ask, out)
    if cmd == "remove":
        import remove
        return remove.main(argv, run, ask, out)
    if cmd == "remove-legacy":
        import remove_legacy
        return remove_legacy.main(argv, run, ask, out)
    if cmd == "handoff":
        import handoff
        return handoff.main(argv, run, ask, password or handoff.tty_password, out)
    if cmd == "verify":
        import verify
        return verify.main(argv, run, out)
    if cmd in NOT_IN_BUILD:
        out("REFUSED: `%s` is not available in this build, nothing changed" % cmd)
        return 3
    a = _parser().parse_args(argv)
    if cmd == "fetch":
        return _fetch(a, run, out, env, ctx_args)
    if cmd == "update" and not (a.vgid or a.legacy_vgid):
        out("REFUSED: update needs --vgid (or --legacy-vgid for the legacy group)")
        return 2
    if a.vgid and a.legacy_vgid:
        out("REFUSED: give --vgid or --legacy-vgid, not both")
        return 2
    if a.rollback_object and not (cmd == "install" and a.adopt):
        out("REFUSED: --rollback-object belongs to `install --adopt`")
        return 2
    if a.adopt and (cmd != "install" or a.vgid or a.legacy_vgid or a.shrink_to or a.stub_only):
        out("REFUSED: --adopt belongs to `install` alone (not with --vgid, --legacy-vgid, --shrink-to or --stub-only: it creates the stub only)")
        return 2
    container = a.placement == "container"
    if container and (cmd != "install" or not a.adopt or a.shrink_to or a.stub_only):
        out("REFUSED: --placement container belongs to `install --adopt` (not with --shrink-to or --stub-only): it adds a volume group "
            "inside the running macOS's container and makes no partition")
        return 2
    if container and not a.bundle:
        out("REFUSED: --placement container needs --bundle <dir>: the member list made by `local_source.py --member-list`")
        return 2
    state_path = a.state or state_mod.default_path()
    try:
        device = sysinfo.load_device(a.device)
        si, disk_raw, apfs_raw, grps = _collect(run, a.disk)
        if a.legacy_vgid:  # the legacy group is chosen by its id from the owner's config, never by its label
            g = osenum.find_openboot(grps, a.legacy_vgid)
            if g is None:
                raise Refused("no volume group with VGID %s" % a.legacy_vgid)
            grps = [dataclasses.replace(x, legacy=True) if x is g else x for x in grps]
        target = a.vgid or a.legacy_vgid
        if cmd == "install" and not target:  # an interrupted install of this tool resumes: its own stub is not "an existing install"
            mine = (state_mod.load(state_path).get("install") or {}).get("vgid")
            if mine:
                grps = [x for x in grps if x.vgid.upper() != mine.upper()]
        if a.vgid and (osenum.find_openboot(grps, a.vgid) or osenum.Group("", "", (), "", False, False, False, False)).legacy:
            raise Refused("group %s is the legacy group: give it as --legacy-vgid" % a.vgid)
        # the installer takes its own verified backup (or `--no-backup` is typed for): the planner's acknowledgement is that
        choice = {"backup_ack": True, "vgid": target, "no_log": a.no_log, "stub_only": a.stub_only}
        if a.adopt and osenum.find_openboot(grps, a.adopt) is None:
            raise Refused("no volume group with VGID %s to adopt" % a.adopt)
        board = os.path.splitext(os.path.basename(a.device))[0]
        hctx = None
        if hooks is None:
            conts = diskutil.parse_containers(apfs_raw)
            run_ref = entry.running_container(grps, si.chosen_preboot_uuid)

            def preboot_for(g):
                return entry.preboot_of(g, run, conts, run_ref)
            kw = dict(run=run, state_path=state_path, out=out, disk=a.disk, si=si, board=board,
                      release_dir=a.local or (env if env is not None else os.environ).get("OB_RELEASE_DIR"),
                      bundle_dir=a.bundle, groups=grps, keyset=a.keyset, adopt=a.adopt, preboot_for=preboot_for,
                      rollback_object=a.rollback_object, placement=a.placement)
            kw.update(ctx_args or {})
            hctx = hooks_mod.Ctx(**kw)
            hooks = entry.default_hooks(run, grps, a.disk, ctx=hctx, preboot_for=hctx.preboot_for)
        envp = hooks.get("ob:partition")
        if a.shrink_to and cmd == "install" and not a.stub_only:
            choice["resize"] = resize_mod.request(run, diskutil.parse_containers(apfs_raw), si.chosen_preboot_uuid, a.shrink_to, grps)
            out("shrink: %s" % resize_mod.describe(choice["resize"], None))
        elif a.shrink_to:
            raise Refused("--shrink-to makes room for a Windows area: it is not used with --stub-only or `%s`" % cmd)
        adopt_fact = None
        if a.adopt:  # the adopted window comes from the measured slot of that group's installed object (by its coih), never a guess
            adopt_fact = _adopt_source(envp, a.adopt)
            slot = adopt_fact["slot"]
            choice["adopt"] = {"vgid": a.adopt}
            if slot is not None and not slot.get("empty") and slot.get("mode"):
                choice["adopt"].update(area=(slot["area_first"], slot["area_last"]), mode=slot["mode"],
                                       log=(slot["log_first"], slot["log_last"]) if slot["mode"] == 2 else None)
        if container:  # the running macOS's container: its free space and its physical store decide the plan
            run_ref = entry.running_container(grps, si.chosen_preboot_uuid)
            run_c = next((c for c in diskutil.parse_containers(apfs_raw) if run_ref and c.ref == run_ref), None)
            if run_c is None:
                raise Refused("the running macOS's container is unknown; container placement needs it")
            choice["placement"] = "container"
            choice["container"] = {"ref": run_c.ref, "store": run_c.store, "free": run_c.free}
        elif cmd == "install":
            prec = (state_mod.load(state_path).get("partition") or {})
            if prec.get("placement") == "container":
                raise Refused("the state file holds a container-placement stage 1; run `install --placement container` to resume it, "
                              "or `remove --stub-only` to take it back")
        opts = planner.partition_opts(choice)

        def space_check(gpt):
            slots = [s for _, s in envp.slots()] if envp is not None else []
            try:
                partition.plan(gpt, slots, opts)
            except partition.PlanRefused as e:
                msg = str(e)
                if msg.startswith("no-fit") and not opts.get("stub_only"):
                    msg += preflight.NO_FIT_HINT
                raise preflight.NoSpace(msg)
        facts = preflight.collect_facts(run, a.disk, read_gpt=lambda: accept.read_gpt(run, a.disk), env=env if env is not None else os.environ)
        lab = a.lab_console_user
        if lab:
            import handoff
            if not handoff.USER_RE.match(lab) or lab in ("root", "nobody"):
                raise Refused("--lab-console-user needs the short name of an existing administrator account, not %r" % lab)
            si = dataclasses.replace(si, console_user=lab)  # the account the stub records as admin and bless uses
            if hctx is not None:  # the hooks' context was built from the real si above: they must see the same account
                hctx.si = si
        facts["console_is_admin"] = preflight.admin_of(run, si.console_user)
        if adopt_fact is not None:
            facts["adopt"] = adopt_fact
        preflight.settle_pending(facts, lambda: _staged_only(run, si, grps, apfs_raw))
        pf = preflight.run(si, device, facts, grps, {"vgid": target, "read_only": cmd == "check", "dry_run": a.dry_run, "adopt": a.adopt,
                                     "lab_console_user": lab},
                           space_check if cmd not in ("update", "check") else None)
        # `check` only reads the installed slots: no plan (it would refuse an existing install, or a missing backup ack)
        pl = planner.plan(si, disk_raw, apfs_raw, grps, choice, device, state_mod.load(state_path)) \
            if not pf.refusals and cmd != "check" else None
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    except (state_mod.StateError, OSError) as e:
        out("REFUSED: %s" % e)
        return 2
    for w in pf.warnings:
        out("warning: %s" % w)
    if pf.refusals:
        for r in pf.refusals:
            out("REFUSED (%s): %s" % (r, pf.messages.get(r, "")))
        return 2
    if cmd == "check":
        return _check(out, envp)
    for w in pl.warnings:
        out("warning: %s" % w)
    ui.show_plan(out, pl.actions)
    if pl.manual_step2:
        out("step 2 is manual in 1TR for this group")
    if pl.mode == "new" and envp is not None and state_mod.load(state_path).get("partition") is None:
        try:  # the exact commands and the prediction, before the typed word (read-only)
            stage1.preview(envp, pl.partition_opts, out)
        except (partition.PlanRefused, predict.PredictRefused, gptread.GptError, Refused) as e:
            out("REFUSED: %s" % e)
            return 2
    if a.dry_run:
        return 0
    if cmd == "update":
        import keyset
        if not keyset.guard(a.installed_keyset, a.new_keyset, ask, out):
            return 2
    for ac in pl.actions:
        if ac.stage == 1 and ac.cmd[0].startswith("ob:") and hooks.get(ac.cmd[0]) is None:
            out("REFUSED: step %s is not available in this build, nothing changed" % ac.cmd[0])
            return 3
    if not ui.confirm_install(ask, out):
        return 1
    if a.no_backup and not ui.confirm_no_backup(ask, out):
        return 1
    if hctx is not None and pl.mode == "new":
        try:  # every input of stages after the partitioning is read and checked now, while nothing has been written
            hooks_mod.prepare(hctx)
        except (hooks_mod.HookError, Refused) as e:
            out("REFUSED: %s; nothing was written" % e)
            return 2
    rc = _backup(run, out, state_path, grps, a)
    if rc:
        return rc
    results = {}
    for ac in pl.actions:
        if ac.stage != 1:
            continue
        if ac.cmd[0] == "ob:partition":
            rc = stage1.run_partition(run, hooks["ob:partition"], state_path, pl.partition_opts, out)
            if rc:
                return rc
        elif ac.cmd[0].startswith("ob:"):
            try:
                results[ac.cmd[0]] = hooks[ac.cmd[0]](ac)
            except Exception as e:  # a hook failed after earlier steps wrote: say where it stands, never traceback
                out("STOPPED at %s: %s" % (ac.cmd[0], e))
                out("the state file records what was done; run the same command again to resume, "
                    "or `obinstall remove --stub-only` to take back the stub and the ESP")
                return 4
        else:
            r = run(list(ac.cmd))
            if r.returncode != 0:
                out("FAILED: %s" % " ".join(ac.cmd))
                return 4
    if container:
        rc = stage1.recheck_container(hooks["ob:partition"], state_path, pl.partition_opts, out)
        if rc:
            return rc
    stub = results.get("ob:build-stub")
    if stub is None:
        if pl.mode == "update":
            out("stage 1 complete (update); step 2 runs in 1TR from the sealed object")
            return 0
        out("STOPPED: the stub step reported no stub, so there is nothing to hand off")
        return 4
    rec = {"vgid": stub.vgid, "system_dev": stub.system_dev, "admin": si.console_user}
    if container:  # the GPT did not change: no accept, no hand-off; the stub's Preboot and Recovery are filled from the 1TR kit
        rec["adopt"] = hooks_mod.adopt_record(hctx) if hctx is not None else {"from_vgid": a.adopt.upper()}
        state_mod.update(state_path, stub=rec, ready_for_1tr=True)
        out("stage 1 complete (container placement); no accept and no hand-off are needed. Next: 1TR visit 1, the command is printed above")
        return 0
    if a.adopt:
        rec["adopt"] = hooks_mod.adopt_record(hctx) if hctx is not None else {
            "from_vgid": a.adopt.upper(), "from_install_id": "", "source_slot": os.path.join(hooks_mod.COPIES_DEFAULT, hooks_mod.ADOPT_SOURCE_COPY)}
        if hctx is not None:
            rc = hooks_mod.adopt_accept(hctx, ask)
            if rc != 0:
                out("STOPPED: the adopt accept was not stored (code %d). Do not hand off. Run `obinstall accept-apple --vgid %s` "
                    "or take the stub back with `obinstall remove --stub-only`" % (rc, a.adopt.upper()))
                state_mod.update(state_path, stub=rec, ready_for_handoff=True, stopped_before_handoff=True)
                return 4
    state_mod.update(state_path, stub=rec, ready_for_handoff=True, stopped_before_handoff=bool(a.stop_before_handoff))
    if a.stop_before_handoff:
        out("stage 1 complete; stopped before the hand-off (--stop-before-handoff); continue with `obinstall handoff`")
        return 0
    import handoff
    return (handoff_fn or handoff.run_handoff)(rec, run, ask, password or handoff.tty_password, out, state_path)


def _fetch(a, run, out, env, ctx_args):
    """`fetch`: hooks.prepare() alone. The release object, the pinned bundle (fetched into the work directory when not given), the
    firmware extract and the admin users are read and checked; no partition, volume, ESP or NVRAM is touched."""
    state_path = a.state or state_mod.default_path()
    try:
        device = sysinfo.load_device(a.device)
        si = sysinfo.collect(run)
        sysinfo.check_device(si, device)
    except Refused as e:
        out("REFUSED: %s" % e)
        return 2
    kw = dict(run=run, state_path=state_path, out=out, disk=a.disk, si=si, board=os.path.splitext(os.path.basename(a.device))[0],
              release_dir=a.local or (env if env is not None else os.environ).get("OB_RELEASE_DIR"), bundle_dir=a.bundle, keyset=a.keyset,
              placement=a.placement)
    kw.update(ctx_args or {})
    ctx = hooks_mod.Ctx(**kw)
    try:
        hooks_mod.prepare(ctx)
    except (hooks_mod.HookError, Refused, OSError) as e:
        out("REFUSED: %s; nothing was written" % e)
        return 2
    finally:
        import shutil
        shutil.rmtree(os.path.join(ctx.work_dir, "fw"), ignore_errors=True)  # firmware bytes do not stay behind
    out("fetch: ok; the bundle is in %s; no disk, volume or NVRAM was touched" % (ctx.bundle_dir or os.path.join(ctx.work_dir, "bundle")))
    return 0


def _adopt_source(envp, vgid):
    """The slot of the install in group `vgid`, read from its installed object: {"slot": dict | None, "error": str}."""
    if envp is None:
        return {"slot": None, "error": "no slot reader"}
    try:
        slots = envp.slots()
    except Exception as e:  # EntryError, Refused, OSError: the preflight names it (adopt-source-unreadable)
        return {"slot": None, "error": str(e)}
    for name, slot in slots:
        if str(name).upper() == vgid.upper():
            return {"slot": slot, "error": ""}
    return {"slot": None, "error": "no installed slot found for the group"}


def _backup(run, out, state_path, grps, a):
    """The backup must be verified before the first write; a run that already started partitioning must have one on record."""
    st = state_mod.load(state_path)
    rec = st.get("backup")
    if rec and rec.get("verified") and not backup.verify(rec["dir"], rec["files"]):
        out("resuming: the recorded backup in %s still verifies" % rec["dir"])
        return 0
    if a.no_backup:
        state_mod.update(state_path, backup={"skipped": True, "verified": False})
        out("no backup taken (--no-backup, confirmed)")
        return 0
    if rec and rec.get("skipped"):
        out("resuming: this install runs without the installer's backup (--no-backup was confirmed before)")
        return 0
    if st.get("partition") is not None:
        out("REFUSED: stage 1 already started but its recorded backup is missing or changed; not taking a new one over a half-done disk")
        return 2
    try:
        rec = backup.take(a.backup_dir or backup.default_dir(), run, grps, a.disk, out=out)
    except (backup.BackupError, OSError, entry.EntryError) as e:
        out("STOPPED before any disk write: %s" % e)
        return 4
    state_mod.update(state_path, backup=rec)
    return 0


def _check(out, envp):
    if envp is None:
        out("check: not available")
        return 3
    gpt = envp.read_gpt()
    import seal
    rc = 0
    for name, slot in envp.slots():
        v = seal.verdict(slot, gpt)
        out("install %s: %s" % (name, v))
        if v != "window":
            rc = 1
    return rc


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))

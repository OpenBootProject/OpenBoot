# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Host tests of `hw-run boot --kc-image --write-image-owner-ok "<reason>"`: the maintainer's opt-in (2026-11-16, "write-image opt-in authorised") to run a WRITE
image in his own Windows. What is waived is exactly the no-write proofs (recorded, not required), the internal-ESP and disk-tripwire aborts (recorded, not raised) and
target=removable on the launch; everything else of the profile is still required, and the default behaviour of every other run is unchanged. No hardware, no network, no real git or make.
"""
import json, os, subprocess

import pytest

import test_hwrun as T
import test_hwrun_open as O
import test_hwrun_tadfu_run as R

hw = T.hw

REASON = "BT bt7 test in the maintainer's Windows"
RELEASE_LINE = "nvme: build WRITE-CAPABLE profile=release"
FLAGS = "OB_PROFILE=release MON_DOCKCHANNEL=1 NATIVE_KIS=1"
NOWRITE = ("check_nvme_nowrite", "nowrite_proof", "kc_check_nvme_nowrite", "kc_nowrite_proof")
FAIL_NOWRITE = {"check_nvme_nowrite": (1, "check_nvme_nowrite: FAIL rule 2: 'nvme: build NO_WRITE=1' found 0 times"),
                "nowrite_proof": (1, "nowrite-proof: FAIL check"),
                "kc_check_nvme_nowrite": (1, "check_nvme_nowrite: FAIL rule 2: 'nvme: build NO_WRITE=1' found 0 times"),
                "kc_nowrite_proof": (1, "kc-nowrite-proof: FAIL check")}


def cp(rc=0, out=""):
    return subprocess.CompletedProcess([], rc, out, "")


# ------------------------------------------------------------------------------------------------ the pure rule
@pytest.mark.parametrize("flags", [["OB_PROFILE=release"], ["X=1", "OB_PROFILE=release", "Y=2"]])
def test_the_opt_in_with_the_release_profile_gives_the_release_class(flags):
    assert hw.write_owner_check("boot", True, REASON, flags) == ("release", None)
    assert hw.write_owner_check("guest-cmd", True, REASON, flags) == ("release", None)      # the carrier's WinPE repairing the maintainer's Windows
    assert hw.write_nvme_line() == RELEASE_LINE


@pytest.mark.parametrize("profile,kc,reason,flags,kind", [
    ("probe", True, REASON, ["OB_PROFILE=release"], "USAGE"),                       # the boot and guest-cmd profiles only
    ("bench", True, REASON, ["OB_PROFILE=release"], "USAGE"),
    ("boot", False, REASON, ["OB_PROFILE=release"], "USAGE"),                       # --kc-image only
    ("boot", True, "", ["OB_PROFILE=release"], "REFUSED"),                          # a reason is recorded, so it is needed
    ("boot", True, "   ", ["OB_PROFILE=release"], "REFUSED"),
    ("boot", True, REASON, ["NVME_WRITE_GATE=G9", "OB_PROFILE=release"], "REFUSED"),                  # the gate id is retired: refused with the migration pointer
    ("boot", True, REASON, ["NVME_NO_WRITE=0"], "REFUSED"),                                            # a write image is the release profile
    ("boot", True, REASON, ["NVME_NO_WRITE=0", "OB_PROFILE=release"], "USAGE"),                         # the release profile carries no NO_WRITE token
    ("boot", True, REASON, ["OB_PROFILE=release", "OB_PROFILE=gate"], "USAGE"),                         # make takes the last of a repeated variable
    ("boot", True, REASON, ["OB_PROFILE=gate"], "USAGE"),
    ("boot", True, REASON, ["NVME_NO_WRITE=1"], "USAGE"),
    ("boot", True, REASON, [], "USAGE")])
def test_the_opt_in_is_refused_unless_it_is_well_formed(profile, kc, reason, flags, kind):
    gate, bad = hw.write_owner_check(profile, kc, reason, flags)
    assert gate is None and bad[0] == kind


def test_the_authorisation_text_is_the_owners_words():
    assert hw.WRITE_OWNER_AUTH == "write-image opt-in authorised" and hw.WRITE_OWNER_DATE == "2026-11-16"


# ------------------------------------------------------------------------------------------------ the command line
def argv(*more, flags=FLAGS):
    return ["boot", "--ref", "main", "--label", "wr1", "--flags", flags] + list(more)


@pytest.mark.parametrize("more,flags,word", [
    (["--write-image-owner-ok", REASON], FLAGS, "kc-image"),                                           # not a KC run
    (["--kc-image", "--write-image-owner-ok", ""], FLAGS, "reason"),
    (["--kc-image", "--write-image-owner-ok", REASON], "NVME_WRITE_GATE=G9", "retired"),              # the gate id is retired
    (["--kc-image", "--write-image-owner-ok", REASON], "NVME_NO_WRITE=0", "docs-src/developers/nvme-write-gate-migration.md"),
    (["--kc-image", "--write-image-owner-ok", REASON], "OB_PROFILE=release OB_PROFILE=gate", "at most one OB_PROFILE")])
def test_the_command_line_refuses_a_malformed_opt_in(capsys, more, flags, word):
    with pytest.raises(SystemExit) as e:
        hw.main(argv(*more, flags=flags))
    assert e.value.code == 2 and word in capsys.readouterr().err


def test_the_probe_profile_has_no_opt_in(capsys):
    with pytest.raises(SystemExit) as e:
        hw.main(["probe", "--ref", "main", "--label", "wr1", "--flags", FLAGS, "--kc-image", "--write-image-owner-ok", REASON])
    assert e.value.code == 2 and "boot or guest-cmd profile" in capsys.readouterr().err


def test_the_command_line_passes_a_well_formed_opt_in_on_and_the_default_is_off(tmp_path, monkeypatch):
    got = []

    class Stub:
        def __init__(self, a, rundir=None):
            got.append(a)

        def run(self):
            return 0
    monkeypatch.setattr(hw, "Run", Stub)
    monkeypatch.setattr(hw, "HWDIR", str(tmp_path))
    monkeypatch.setattr(hw.signal, "signal", lambda *a: None)
    assert hw.main(argv("--kc-image", "--write-image-owner-ok", REASON)) == 0
    assert got[-1].write_image_owner_ok == REASON and got[-1].kc_image is True and got[-1].profile == "boot"
    assert hw.main(["boot", "--ref", "main", "--label", "wr2", "--kc-image", "--flags", "MON_DOCKCHANNEL=1 NATIVE_KIS=1"]) == 0
    assert got[-1].write_image_owner_ok is None


# ------------------------------------------------------------------------------------------------ the launch
@pytest.mark.parametrize("short", [True, False])
def test_the_write_launch_drops_target_removable(short):
    yes = {"launch_target": True}
    assert hw.launch_cmds("a b c d e", short, "boot", yes) == (["uefi launch target=removable"] if short else
                                                               ["uefi prepare a b c d e target=removable", "uefi launch a b c d e target=removable"])
    assert hw.launch_cmds("a b c d e", short, "boot", yes, removable=False) == (["uefi launch"] if short else ["uefi prepare a b c d e", "uefi launch a b c d e"])
    assert hw.launch_cmds("a b c d e", True, "boot", yes, "dbgcore=give", removable=False) == ["uefi launch dbgcore=give"]      # the extra words still follow


# ------------------------------------------------------------------------------------------------ the build: the proofs
class FakeKcBuild(O.FakeBuild):
    """O.FakeBuild plus the KC link and the KC proofs of --kc-image. `verdicts`: proof name (check_nvme_nowrite, nowrite_proof, check_image_layout, kc_link,
    kc_check_nvme_nowrite, kc_nowrite_proof, kc_check_el2_xn_image) -> (rc, line)."""
    LINES = {"check_nvme_nowrite": "check_nvme_nowrite: PASS (1 objects, 2 sections walked)", "nowrite_proof": "nowrite-proof: PASS elf=aaaaaaaaaaaa image=bbbbbbbbbbbb",
             "check_image_layout": "check_image_layout: PASS", "kc_link": "link-kc: PASS kc=cccccccccccc elf=dddddddddddd",
             "kc_check_nvme_nowrite": "check_nvme_nowrite: PASS (1 objects, 2 sections walked)", "kc_nowrite_proof": "kc-nowrite-proof: PASS elf=eeeeeeeeeeee image=ffffffffffff",
             "kc_check_el2_xn_image": "check_el2_xn_image: PASS"}
    BY_SCRIPT = {"nowrite_proof.sh": "nowrite_proof", "check_image_layout.sh": "check_image_layout", "link-kc.sh": "kc_link", "kc_nowrite_proof.sh": "kc_nowrite_proof",
                 "check_el2_xn_image.sh": "kc_check_el2_xn_image"}

    def __init__(self, monkeypatch, tmp_path, **kw):
        super().__init__(monkeypatch, tmp_path, **kw)
        (self.build / "openboot" / "tools" / "tso-kc").mkdir(parents=True)
        (self.build / "openboot" / "tools" / "tso-kc" / "link-kc.sh").write_text("")
        (self.build / "tools").mkdir(exist_ok=True)
        (self.build / "tools" / "kc_nowrite_proof.sh").write_text("")
        self.nowrite_calls = 0

    def sh(self, cmd, **kw):
        if isinstance(cmd, list) and cmd[0] == "bash":
            self.cmds.append(cmd)
            script = os.path.basename(cmd[1])
            if script == "check_nvme_slotgate.sh":
                name = "kc_check_nvme_slotgate" if "nobx-kc" in " ".join(cmd) else "check_nvme_slotgate"
                rc, line = self.verdicts.get(name, (0, "check_nvme_slotgate: PASS"))
                return cp(rc, line + "\n")
            if script == "check_nvme_nowrite.sh":
                name = "kc_check_nvme_nowrite" if "nobx-kc" in kw.get("env", {}).get("NVME_NOWRITE_ELF", "") else "check_nvme_nowrite"
            else:
                name = self.BY_SCRIPT.get(script)
            if name == "kc_link":
                d = self.build / "openboot" / "build" / "tso-kc"
                d.mkdir(parents=True, exist_ok=True)
                (d / "openboot-nobx-kc.macho").write_bytes(b"kc-macho")
                (d / "openboot-nobx-kc.elf").write_bytes(b"kc-elf")
            if name:
                rc, line = self.verdicts.get(name, (0, self.LINES[name]))
                return cp(rc, line + "\n")
        return super().sh(cmd, **kw)


def kc_run(monkeypatch, tmp_path, write=True, verdicts=None, nm="main\nnvme_read\n", flags=FLAGS, label="run", fake=None, **kw):
    """A real Run (profile boot, --kc-image) resolved against the fake build (`fake`: the one of an earlier run, to share its cache); the firmware is cleared by --fd-ok."""
    if fake is None:
        fake = FakeKcBuild(monkeypatch, tmp_path, verdicts=verdicts, nm=nm)
    elif verdicts is not None:
        fake.verdicts = verdicts
    fw = tmp_path / "fw"
    fw.mkdir(exist_ok=True)
    (fw / "OPENBOOT.fd").write_bytes(b"firmware")
    (fw / "OpenBootHandoff.json").write_text("{}")
    extra = {"write_image_owner_ok": REASON} if write else {}
    if not write and flags == FLAGS:
        flags = "MON_DOCKCHANNEL=1 NATIVE_KIS=1"      # a run without the opt-in is a gate-class image
    run = O.a_run(tmp_path / label, "boot", flags=flags, kc_image=True, fd=str(fw / "OPENBOOT.fd"), fd_ok="test firmware", **extra, **kw)
    run.resolve()
    return run, fake


def test_the_failed_no_write_proofs_are_recorded_not_required(monkeypatch, tmp_path):
    run, fake = kc_run(monkeypatch, tmp_path, verdicts=FAIL_NOWRITE)
    run.build()
    for k in NOWRITE:
        assert " FAIL" in run.proofs[k]                                                              # the verdict is there, whatever it says
    for k in ("check_image_layout", "kc_link", "kc_check_el2_xn_image"):
        assert " PASS" in run.proofs[k]
    assert run.proofs["write_image_owner_ok"] is True and run.proofs["no_rehearsal"] is True
    assert run.img.split("/")[-2].endswith("-kc-wr")                                                  # the cache key carries -wr
    make = [" ".join(c) for c in fake.make_lines() if "build/openboot.bin" in c][0]
    assert "OB_PROFILE=release" in make and "NVME_WRITE_GATE" not in make and "NVME_NO_WRITE" not in make
    assert os.path.isfile(os.path.join(os.path.dirname(run.img), "openboot-nobx-kc.macho"))


def test_the_proofs_that_stay_required_still_refuse_in_write_mode(monkeypatch, tmp_path):
    for i, (name, word) in enumerate([("check_image_layout", "check_image_layout did not PASS"), ("kc_link", "link-kc did not PASS"),
                                      ("kc_check_el2_xn_image", "check_el2_xn_image on the KC did not PASS")]):
        run, fake = kc_run(monkeypatch, tmp_path / ("t%d" % i), verdicts=dict(FAIL_NOWRITE, **{name: (1, name + ": FAIL x")}), label="r")
        with pytest.raises(hw.Stop) as e:
            run.build()
        assert e.value.kind == "REFUSED" and word in e.value.reason, (name, e.value.reason)


def test_a_rehearsal_overlay_is_still_refused_in_write_mode(monkeypatch, tmp_path):
    run, fake = kc_run(monkeypatch, tmp_path, verdicts=FAIL_NOWRITE, nm="main\nmed_reh_write\n")
    with pytest.raises(hw.Stop) as e:
        run.build()
    assert e.value.kind == "REFUSED" and "REHEARSAL" in e.value.reason


@pytest.mark.parametrize("name,word", [("check_nvme_nowrite", "check_nvme_nowrite did not PASS"), ("nowrite_proof", "nowrite_proof did not PASS"),
                                       ("kc_check_nvme_nowrite", "check_nvme_nowrite on the KC did not PASS"), ("kc_nowrite_proof", "kc-nowrite-proof on the KC did not PASS")])
def test_without_the_opt_in_every_no_write_proof_still_refuses(monkeypatch, tmp_path, name, word):
    """The default is unchanged: a failed no-write proof refuses the image, whatever the flags say (a write build's flags without the opt-in included)."""
    run, fake = kc_run(monkeypatch, tmp_path, write=False, verdicts={name: FAIL_NOWRITE[name]})
    with pytest.raises(hw.Stop) as e:
        run.build()
    assert e.value.kind == "REFUSED" and word in e.value.reason
    assert not getattr(run, "write_owner")


def test_a_write_cache_entry_is_not_shared_with_a_normal_run_and_back(monkeypatch, tmp_path):
    wr, fake = kc_run(monkeypatch, tmp_path, verdicts=FAIL_NOWRITE, label="w1")
    wr.build()
    d_wr = os.path.dirname(wr.img)
    makes = len(fake.make_lines())
    wr2, _ = kc_run(monkeypatch, tmp_path, label="w2", fake=fake)                                       # the same write run again: the entry is used, nothing is built
    wr2.build()
    assert os.path.dirname(wr2.img) == d_wr and len(fake.make_lines()) == makes
    normal, _ = kc_run(monkeypatch, tmp_path, write=False, verdicts={}, label="n1", fake=fake)
    assert normal.cached(d_wr) is None                                                                 # a normal run never takes the entry whose no-write proofs failed
    normal.build()                                                                                      # it builds its own, all proofs PASS
    d_n = os.path.dirname(normal.img)
    assert d_n != d_wr and d_n.split("/")[-1].endswith("-kc") and not d_n.endswith("-wr")
    assert wr2.cached(d_n) is None                                                                     # and the write run does not take a normal entry
    p = json.load(open(os.path.join(d_wr, "proofs.json")))
    del p["kc_nowrite_proof"]                                                                           # the waived verdict must still be recorded
    json.dump(p, open(os.path.join(d_wr, "proofs.json"), "w"))
    assert wr2.cached(d_wr) is None
    p["kc_nowrite_proof"] = "kc-nowrite-proof: FAIL check"
    p["kc_check_el2_xn_image"] = "check_el2_xn_image: FAIL x"                                           # a required one failed in the entry
    json.dump(p, open(os.path.join(d_wr, "proofs.json"), "w"))
    assert wr2.cached(d_wr) is None


def test_result_and_lock_carry_the_opt_in(monkeypatch, tmp_path):
    monkeypatch.setattr(hw, "LOCK", str(tmp_path / "dut-hw.lock"))
    run, fake = kc_run(monkeypatch, tmp_path, verdicts=FAIL_NOWRITE)
    run.build()
    w = run.res["write_image_owner_ok"]
    assert (w["reason"], w["gate"], w["nvme_line"]) == (REASON, "release", RELEASE_LINE)
    assert w["authorisation"] == "write-image opt-in authorised" and w["authorised_by"] == "owner, 2026-11-16"
    run.take_lock()
    rec = json.load(open(hw.LOCK))
    assert rec["write_image_owner_ok"]["reason"] == REASON and rec["write_image_owner_ok"]["gate"] == "release"
    assert rec["write_image_owner_ok"]["authorisation"] == "write-image opt-in authorised"
    run.lockfd.close()
    plain, _ = kc_run(monkeypatch, tmp_path, write=False, label="n", fake=fake)                       # a run without it records None, as persistent_ok does
    assert plain.res["write_image_owner_ok"] is None and plain.lock_record()["write_image_owner_ok"] is None


def test_resolve_refuses_the_opt_in_without_its_flags(monkeypatch, tmp_path):
    with pytest.raises(hw.Stop) as e:
        kc_run(monkeypatch, tmp_path, flags="MON_DOCKCHANNEL=1 NATIVE_KIS=1")
    assert e.value.kind == "USAGE" and "OB_PROFILE=release" in e.value.reason


# ------------------------------------------------------------------------------------------------ the run: a write image boots the maintainer's Windows
class WriteRun(R.TadfuRun):
    """TadfuRun whose resolve also takes the opt-in the way the real resolve does, with an image that can carry target=removable."""
    def resolve(self):
        super().resolve()
        self.setup_write_owner(hw.parse_flags(self.a.flags))

    def build(self):
        super().build()
        self.proofs["launch_target"] = True
        self.proofs.update({k: FAIL_NOWRITE[k][1] for k in FAIL_NOWRITE})             # what the waived proofs said for this image


class Windows(R.FakeM5):
    """The write image booting the maintainer's internal Windows: the firmware names the internal ESP, the internal disk is read heavily and written."""
    def op_launch(self, kw):
        r = super().op_launch(kw)
        self.pending = [x for x in self.pending if "HD(2,GPT" not in str(x[2])]
        self.emit(self.clock + 1.0, {"t": "con", "l": "[1970-01-01 00:00:05] " + R.INTERNAL})
        self.emit(self.clock + 1.0, {"t": "con", "l": "[1970-01-01 00:00:05] nvme: build WRITE-CAPABLE profile=release lab-hold=0 slot=5a5a5a5a window=1000-2000"})
        return r

    def monitor(self, cmd):
        text = super().monitor(cmd)
        if cmd == "nvme" and self.image == "new" and self.guest:
            text = text.replace("rd=92 bytes=565248 wr=0", "rd=71203 bytes=312475648 wr=3").replace("nvme-dxe: write refused=0", "nvme-dxe: write refused=12")     # run bt7-wr-run3: the read-only DXE
        return text


WR = dict(kc_image=True, write_image_owner_ok=REASON, flags="OB_PROFILE=release", new_nvme=RELEASE_LINE, milestone="kernel")


def launches(link):
    return [k["cmds"] for _, op, k in link.requests if op == "launch"]


def test_a_write_image_boots_the_internal_windows_and_is_left_running(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=Windows, **WR)
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    assert launches(link) == [["uefi launch target=auto"]]                                            # not target=removable; a record-less launch would offer removable media only
    assert res["boot_device"].startswith("internal ")                                                 # the internal-ESP and disk-tripwire aborts are recorded, not raised
    w = res["write_image_owner_ok"]
    assert set(w["recorded_events"]) == {"internal-esp", "disk-tripwire"} and "184DEB02" in w["recorded_events"]["internal-esp"].upper()
    assert w["reason"] == REASON and w["gate"] == "release" and w["verified_no_write"] is False
    assert w["authorisation"] == "write-image opt-in authorised"
    assert w["no_write_proofs_recorded"] == {k: FAIL_NOWRITE[k][1] for k in NOWRITE}                  # the failed verdicts are in result.json, whatever they say
    assert res["tadfu"]["image"]["nvme_build"] == RELEASE_LINE and res["tadfu"]["image"]["verified_no_write"] is False
    names = [c["name"] for c in res["health"]["checks"]]
    assert RELEASE_LINE in names and "nvme-med wr=3 (recorded: write image)" in names and all(c["ok"] for c in res["health"]["checks"])
    assert any(n.startswith("nvme-dxe / nvme-hw refused=12 (recorded") for n in names)                 # the firmware's DXE refused 12 writes of the boot manager: recorded, not a failure
    assert any("recorded, not an abort" in l for l in open(tmp_path / "hw-run.log").read().splitlines())


def test_a_write_image_is_never_counted_verified_so_its_guest_is_never_power_cut(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=Windows, **WR)
    assert run.image_verified is False
    assert [k["cmd"] for _, op, k in link.requests if op == "cycle"] == [k["cmd"] for _, op, k in link.requests if op == "cycle" and k["cmd"].startswith("sideload image")]
    assert "vdm_emergency" not in R.ops(link) and "vdm_recover" not in R.ops(link)                    # no reboot of any kind over the running Windows
    assert res["reboot"]["ours"] is False and res["reboot"]["allowed"] is False
    assert res["left"]["m5"].startswith("LEFT RUNNING") and (res["verdict"], res["exit_code"]) == ("OK", 0)
    assert (R.the_state()["state"], R.the_state()["image"]) == ("guest-running", "write")             # the next run reads a write guest, never `nowrite`


def test_the_same_run_without_the_opt_in_is_unchanged(tmp_path):
    """The control: a no-write image of the same run still launches target=removable, is verified and rebooted, and an internal-ESP boot still aborts."""
    res, link, run = R.replay(tmp_path / "a", "boot", cls=WriteRun, milestone="kernel")
    assert (res["verdict"], res["exit_code"]) == ("OK", 0) and res["write_image_owner_ok"] is None
    assert launches(link) == [["uefi launch target=removable"]] and run.image_verified is False        # reset by the reboot, as always
    assert res["reboot"]["ours"] is True and [k["cmd"] for _, op, k in link.requests if op == "cycle"][-1] == "reboot"
    link2 = Windows("held-idle", object=R.TadfuRun.obj_bytes)
    (tmp_path / "b").mkdir()
    run2 = WriteRun(T.args("boot", milestone="kernel"), link=link2, rundir=str(tmp_path / "b"))
    assert run2.run() == 11                                                                           # INTERNAL_ESP abort, exactly as before
    res, link, run = R.replay(tmp_path / "c", "boot", cls=WriteRun, new_nvme=RELEASE_LINE, milestone="kernel")
    assert res["exit_code"] == 3 and "NO_WRITE=1" in res["reason"] and "launch" not in R.ops(link)    # a write line without the opt-in is refused before the launch


ADDRS = "0x10110000000 0x800000 0x10110011800 0x10110020000 0x7e0000"


def test_the_write_launch_asks_for_target_auto_in_both_forms_and_keeps_the_callers_words(tmp_path):
    """Run bt7-wr-run2: a launch with no policy record offers removable media only (the firmware's EffectiveTarget), so the internal Windows never started."""
    res, link, run = R.replay(tmp_path / "a", "boot", cls=WriteRun, link_cls=Windows, **dict(WR, launch="explicit"))
    assert launches(link) == [["uefi prepare %s target=auto" % ADDRS, "uefi launch %s target=auto" % ADDRS]]
    res, link, run = R.replay(tmp_path / "b", "boot", cls=WriteRun, link_cls=Windows, **dict(WR, launch_extra="dbgcore=give"))
    assert launches(link) == [["uefi launch target=auto dbgcore=give"]]                              # the extra words follow the target
    res, link, run = R.replay(tmp_path / "c", "boot", cls=WriteRun, link_cls=Windows, **dict(WR, launch_extra="target=internal"))
    assert launches(link) == [["uefi launch target=internal"]]                                        # a target of the caller's own is kept, never doubled
    assert all("target=removable" not in c for cs in launches(link) for c in cs)


def test_a_write_image_that_cannot_carry_a_policy_record_launches_nothing(tmp_path):
    class NoTarget(WriteRun):
        def build(self):
            super().build()
            self.proofs["launch_target"] = False
    res, link, run = R.replay(tmp_path, "boot", cls=NoTarget, link_cls=Windows, **WR)
    assert (res["verdict"], res["exit_code"]) == ("REFUSED", 3) and "boot-policy record" in res["reason"] and "launch" not in R.ops(link)


@pytest.mark.parametrize("line", ["nvme: build NO_WRITE=1", "nvme: build NO_WRITE=0 gate=OTHER", "nvme: build WRITE-CAPABLE profile=other"])
def test_a_write_run_launches_nothing_unless_the_image_reports_its_own_gate(tmp_path, line):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=Windows, **dict(WR, new_nvme=line))
    assert (res["verdict"], res["exit_code"]) == ("REFUSED", 3) and RELEASE_LINE in res["reason"]
    assert "launch" not in R.ops(link) and run.image_verified is False


def test_a_write_run_that_failed_before_the_launch_may_still_be_rebooted(tmp_path):
    """Nothing runs when the image never launched a guest: the reboot rule (held, no guest) is the normal one, and the run's verdict is its own failure."""
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=Windows, **dict(WR, new_nvme="nvme: build NO_WRITE=1"))
    assert res["left"]["m5"].startswith("held at the installed OpenBoot") and [k["cmd"] for _, op, k in link.requests if op == "cycle"][-1] == "reboot"


# ------------------------------------------------------------------------------------------------ --launch-via-menu: the image's own autoboot (`boot auto`)
BOOT_AUTO_OK = "boot auto: debug hold released, the stored settings policy runs after the usual delay (console: boot: policy ...)\n"


class MenuBoot(Windows):
    """The new image's `boot auto`: the stored policy runs 10 s later and either jumps to the firmware (internal Windows) or says menu."""
    policy = "autoboot"

    def monitor(self, cmd):
        if cmd != "boot auto":
            return super().monitor(cmd)
        if self.policy == "noreply":
            return ""
        t0 = self.clock
        if self.policy == "menu":
            self.emit(t0 + 10.0, {"t": "con", "l": "boot: policy menu code=0 why=5"})
        else:
            self.guest = True
            self.kernel_at, self.kbd_at = t0 + 16.0, t0 + 19.0
            self.emit(t0 + 10.0, {"t": "con", "l": "boot: policy autoboot target=2"})
            self.emit(t0 + 10.5, {"t": "con", "l": "[uptime 880.0] uefi: jumping to 0x10110011800"})
            self.emit(t0 + 11.0, {"t": "con", "l": "[1970-01-01 00:00:05] " + R.INTERNAL})
            self.emit(t0 + 11.0, {"t": "con", "l": "nvme: build WRITE-CAPABLE profile=release lab-hold=0 slot=5a5a5a5a window=1000-2000"})
            self.emit(t0 + 15.0, {"t": "con", "l": "[uptime 885.0] ExitBootServices -> Success"})
        return BOOT_AUTO_OK


class MenuPolicyMenu(MenuBoot):
    policy = "menu"


class MenuNoReply(MenuBoot):
    policy = "noreply"


def test_launch_via_menu_starts_the_guest_by_boot_auto_not_by_uefi_launch(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=MenuBoot, **dict(WR, launch_via_menu=True))
    assert (res["verdict"], res["exit_code"]) == ("OK", 0), res["reason"]
    assert "launch" not in R.ops(link) and R.mons(link).count("boot auto") == 1                      # hw-run's own `uefi launch` is never sent
    assert res["launch"]["via_menu"] is True and res["launch"]["command"] == "boot auto"
    assert res["milestones"]["launched"] >= res["milestones"]["jump"]                                 # the start is the console's `uefi: jumping to`, not the command's reply
    assert res["boot_device"].startswith("internal ") and res["monitor_commands"]["launcher"]["boot auto"] == 1
    assert R.the_state()["state"] == "guest-running" and R.the_state()["image"] == "write"
    assert res["left"]["m5"].startswith("LEFT RUNNING")                                               # the write guest is still never power-cut


def test_launch_via_menu_says_so_when_the_stored_policy_stays_in_the_menu(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=MenuPolicyMenu, **dict(WR, launch_via_menu=True))
    assert (res["verdict"], res["exit_code"]) == ("FAILED", 5) and "stored policy" in res["reason"] and "says menu" in res["reason"] and "nothing started" in res["reason"]
    assert "jump" not in res["milestones"] and "launch" not in R.ops(link)
    assert res["left"]["m5"].startswith("held at the installed OpenBoot")                             # nothing launched: the normal reboot rule applies


def test_launch_via_menu_needs_boot_auto_to_be_accepted(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=MenuNoReply, **dict(WR, launch_via_menu=True))
    assert res["exit_code"] == 5 and "`boot auto` was not accepted" in res["reason"] and "jump" not in res["milestones"]


def test_launch_via_menu_is_for_the_boot_profile_and_not_with_launch_extra(capsys):
    for more, word in ((["--launch-extra", "dbgcore=give"], "launch-extra"),):
        with pytest.raises(SystemExit) as e:
            hw.main(argv("--kc-image", "--launch-via-menu", *more))
        assert e.value.code == 2 and word in capsys.readouterr().err
    with pytest.raises(SystemExit) as e:
        hw.main(["probe", "--ref", "main", "--label", "wr1", "--launch-via-menu"])
    assert e.value.code == 2 and "boot profile" in capsys.readouterr().err


def test_without_the_option_the_launch_is_hw_runs_own_as_before(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=Windows, **WR)
    assert "launch" in R.ops(link) and "boot auto" not in R.mons(link) and res.get("launch") is None


# ------------------------------------------------------------------------------------------------ --write-pkg-owner-ok (maintainer-authorised 2026-11-17)
def write_pkg(tmp_path, gate="G-N6"):
    d = tmp_path / ("drv-WRITE-" + gate)
    d.mkdir()
    (d / "obans.inf").write_bytes(('DeviceName = "obans WRITE %s"\nDiskName = "obans disk WRITE %s"\n' % (gate, gate)).encode())
    (d / "obans.sys").write_bytes(b"MZ obans-write-gate=%s\x00" % gate.encode())
    for f in ("obans.cat", "obans-test.cer", "rdbench.exe"):
        (d / f).write_bytes(b"x")
    return d


def pkg_run(tmp_path, pkg, **kw):
    cmd = tmp_path / "c.cmd"
    cmd.write_text("exit /b 0\n")
    run = hw.Run(T.args("guest-cmd", cmd=str(cmd), pkg=str(pkg), **kw), link=None, rundir=str(tmp_path / "r"))
    os.makedirs(run.dir, exist_ok=True)
    run.proofs = {"check_stick_files": "PASS", "check_obans_inf": "PASS"}
    run.run_class = "release-window"
    return run


def test_a_write_package_is_refused_without_the_flag(tmp_path):
    run = pkg_run(tmp_path, write_pkg(tmp_path))
    with pytest.raises(hw.Stop) as e:
        run.package()
    assert e.value.kind == "REFUSED" and "read-only packages only" in str(e.value)


def test_a_gated_write_package_is_retired_whatever_the_flag_says(tmp_path):
    run = pkg_run(tmp_path, write_pkg(tmp_path), write_pkg_owner_ok="G-N6 first write test", write_image_owner_ok=REASON)
    with pytest.raises(hw.Stop) as e:
        run.package()
    assert e.value.kind == "REFUSED" and "retired" in str(e.value) and "docs-src/developers/nvme-write-gate-migration.md" in str(e.value)
    assert not os.path.exists(os.path.join(run.dir, "pkgstage-WRITE-G-N6"))


def test_the_flag_does_not_admit_a_read_only_package_as_write(tmp_path):
    d = tmp_path / "ro"
    d.mkdir()
    for f in ("obans.inf", "obans.sys", "obans.cat", "obans-test.cer", "rdbench.exe"):
        (d / f).write_bytes(b"x")
    run = pkg_run(tmp_path, d, write_pkg_owner_ok="r", write_image_owner_ok=REASON)
    with pytest.raises(hw.Stop) as e:
        run.package()
    assert "not the obans release package" in str(e.value)


@pytest.mark.parametrize("more,word", [
    (["guest-cmd", "--cmd", "x", "--pkg", "p", "--write-pkg-owner-ok", "r"], "together with --write-image-owner-ok"),
    (["guest-cmd", "--cmd", "x", "--pkg", "p", "--kc-image", "--write-image-owner-ok", REASON, "--write-pkg-owner-ok", ""], "reason"),
    (["boot", "--pkg", "p", "--kc-image", "--write-image-owner-ok", REASON, "--write-pkg-owner-ok", "r"], "guest-cmd")])
def test_the_write_package_flag_command_line_rules(capsys, more, word):
    with pytest.raises(SystemExit) as e:
        hw.main(more[:1] + ["--ref", "main", "--label", "wp", "--flags", FLAGS] + more[1:])
    assert e.value.code == 2 and word in capsys.readouterr().err


def test_a_release_package_needs_a_window_slot_run(tmp_path):
    for cls in ("gate", "release-readonly", None):
        d = tmp_path / ("c%s" % cls)
        d.mkdir()
        run = pkg_run(d, release_pkg(d), write_pkg_owner_ok="r", write_image_owner_ok=REASON)
        run.run_class = cls
        with pytest.raises(hw.Stop) as e:
            run.package()
        assert e.value.kind == "REFUSED" and "release-window" in str(e.value)


# ------------------------------------------------------------------------------------------------ a release package (one build for every machine, no gate id)
def release_pkg(tmp_path, name="drv-RELEASE"):
    d = tmp_path / name
    d.mkdir()
    (d / "obans.inf").write_bytes(b'DeviceName = "OpenBoot vANS NVMe disk"\nDiskName = "obans driver package"\n')
    (d / "obans.sys").write_bytes(b"MZ obans-profile=release\x00")
    for f in ("obans.cat", "obans-test.cer", "rdbench.exe"):
        (d / f).write_bytes(b"x")
    return d


def test_a_release_package_is_refused_without_the_flag(tmp_path):
    run = pkg_run(tmp_path, release_pkg(tmp_path))
    with pytest.raises(hw.Stop) as e:
        run.package()
    assert e.value.kind == "REFUSED" and "read-only packages only" in str(e.value)


def test_a_release_package_is_staged_to_obans_write_with_the_flag(tmp_path):
    run = pkg_run(tmp_path, release_pkg(tmp_path), write_pkg_owner_ok="release package on the gate image", write_image_owner_ok=REASON)
    run.package()
    assert run.res["write_pkg_owner_ok"]["run_class"] == "release-window"
    assert sorted(os.listdir(os.path.join(run.px, "obans-write"))) == ["obans-test.cer", "obans.cat", "obans.inf", "obans.sys", "rdbench.exe"]
    assert not os.path.exists(os.path.join(run.px, "obans"))
    assert run.res["write_pkg_owner_ok"]["profile"] == "release" and "gate" not in run.res["write_pkg_owner_ok"]
    assert os.path.isdir(os.path.join(run.dir, "pkgstage-WRITE-release"))


@pytest.mark.parametrize("sys_bytes,why", [
    (b"MZ obans-profile=release\x00obans-write-gate=G-N6\x00", "write gate"),         # both profiles in one binary
    (b"MZ obans-profile=other\x00", "profile"),                                        # a profile that is not the release one
    (b"MZ obans-profile=release\x00obans-profile=other\x00", "profile")])
def test_a_mixed_release_package_is_refused(tmp_path, sys_bytes, why):
    d = release_pkg(tmp_path)
    (d / "obans.sys").write_bytes(sys_bytes)
    run = pkg_run(tmp_path, d, write_pkg_owner_ok="r", write_image_owner_ok=REASON)
    with pytest.raises(hw.Stop) as e:
        run.package()
    assert e.value.kind == "REFUSED" and "not the obans release package" in str(e.value) and not os.path.exists(os.path.join(run.dir, "pkgstage-WRITE-release"))


def test_a_release_package_with_a_write_marker_in_its_name_is_refused(tmp_path):
    run = pkg_run(tmp_path, release_pkg(tmp_path, "drv-WRITE-release"), write_pkg_owner_ok="r", write_image_owner_ok=REASON)
    with pytest.raises(hw.Stop):
        run.package()


def test_launch_timeout_adds_t_ms_to_the_launch_line_only_and_defaults_to_nothing():
    yes = {"launch_target": True}
    assert hw.launch_cmds(ADDRS, True, "boot", yes, launch_timeout=12) == ["uefi launch target=removable -t 12000"]
    assert hw.launch_cmds(ADDRS, False, "boot", yes, launch_timeout=12) == ["uefi prepare %s target=removable" % ADDRS,
                                                                           "uefi launch %s target=removable -t 12000" % ADDRS]
    assert hw.launch_cmds(ADDRS, True, "boot", yes) == hw.launch_cmds(ADDRS, True, "boot", yes, launch_timeout=0) == ["uefi launch target=removable"]
    assert hw.mon_budget("uefi launch target=removable -t 12000")[0] >= 12 + hw.MON_T_MARGIN_S      # the agent waits for the reply as long


def test_launch_timeout_reaches_the_monitor_line(tmp_path):
    res, link, run = R.replay(tmp_path, "boot", cls=WriteRun, link_cls=Windows, **dict(WR, launch_timeout=12))
    assert launches(link) == [["uefi launch target=auto -t 12000"]]


def test_launch_timeout_is_bounded_and_not_with_launch_via_menu(capsys):
    for more, word in ((["--launch-timeout", "2"], "6 to 120"), (["--launch-timeout", "500"], "6 to 120"), (["--launch-via-menu", "--launch-timeout", "9"], "launch-via-menu")):
        with pytest.raises(SystemExit) as e:
            hw.main(argv("--kc-image", *more))
        assert e.value.code == 2 and word in capsys.readouterr().err

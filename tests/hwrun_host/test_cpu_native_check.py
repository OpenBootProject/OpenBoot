# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""cpu-native-check.py (the judge of the cpu-native and integrated-object CPU gates): idle and load on the health reads captured on the M5 Pro on 2026-11-14, claim
(the guard and the CPPC applier keep running after obhid.sys claimed the trackpad) on a pair built from the same captures. No hardware.

fixtures/cpu-native/ (copied health files only):
  idle/         cpu-native-idle (282bd57, FD cpc12, idle in Setup)
  load/         the pinned-spinner load with the fans line of the SMC-auto image: health-cpuperf.txt of fan-auto (9252bcb), health-cpuperf-cppc.txt of
                cpu-native-fans-f4 (b8abb33). No single capture has both (the fan-auto run did not read `cpuperf cppc`).
  load-nofans/  cpu-native-load (282bd57): the pinned load of an image without CPUPERF_FANS=1
  claim-input/  c-h4-ptp-read-3 (2d05a6e): `input` after the obhid claim (state handed, claim 0)
"""
import pathlib, re, subprocess, sys

HERE = pathlib.Path(__file__).resolve().parent
FIX = HERE / "fixtures" / "cpu-native"
CHECK = HERE.parent.parent / "tools" / "hw-run" / "cpu-native-check.py"


def check(run, *args):
    r = subprocess.run([sys.executable, "-I", str(CHECK), str(run)] + list(args), capture_output=True, text=True)
    return r.returncode, r.stdout + r.stderr


def rundir(tmp_path, name, **files):
    d = tmp_path / name
    d.mkdir()
    for fn, text in files.items():
        (d / fn.replace("_", "-")).write_text(text)
    return d


def claim_run(tmp_path, input_text=None, rounds=(179, 183), reads=(129021, 134000), host=True, latched=0, age=None, deadman=0):
    """A claim gate run: the `input` read and two (cpuperf, cpuperf cppc) pairs. The captures carry no `host=svc` (the image predates it) and no growth between two reads
    taken seconds apart, so the numbers and the host word are set here."""
    cp, cc = (FIX / "load" / "health-cpuperf.txt").read_text(), (FIX / "load" / "health-cpuperf-cppc.txt").read_text()
    inp = input_text if input_text is not None else (FIX / "claim-input" / "health-input.txt").read_text()
    files = {"health_input.txt": inp}
    for i, sfx in enumerate(("", "-2")):
        t = re.sub(r"(cpuperf gts .*? rounds=)\d+", lambda m: m.group(1) + str(rounds[i]), cp)
        if host:
            t = re.sub(r"(cpuperf gts .*) *\n", lambda m: m.group(1).rstrip() + " host=svc\n", t)
        t = t.replace("latched=0", "latched=%d" % latched)
        t = t.replace("deadman=0", "deadman=%d" % deadman)
        if age is not None:
            t = re.sub(r"^(sensors .*)$", lambda m: re.sub(r"/\d+ms", "/%dms" % age, m.group(1)), t, flags=re.M)
        files["health_cpuperf%s.txt" % sfx] = t
        files["health_cpuperf_cppc%s.txt" % sfx] = re.sub(r"(cppc: window live .*? reads=)\d+", lambda m: m.group(1) + str(reads[i]), cc)
    # rundir() maps "_" to "-" in every name, so the names above are health-cpuperf-cppc-2.txt and so on
    return rundir(tmp_path, "claim", **files)


def test_idle_passes_on_the_282bd57_idle_run():
    rc, out = check(FIX / "idle", "idle")
    assert rc == 0 and "cpu-native-check: PASS" in out, out


def test_load_passes_on_the_pinned_load_with_the_smc_auto_fans():
    rc, out = check(FIX / "load", "load", str(FIX / "idle"))
    assert rc == 0 and "cpu-native-check: PASS" in out, out


def test_load_of_an_image_without_a_fans_line_fails_naming_the_fan_controller():
    rc, out = check(FIX / "load-nofans", "load", str(FIX / "idle"))
    assert rc == 1 and "the fan controller runs" in out and "Traceback" not in out, out


def test_claim_passes_when_rounds_and_reads_grow_and_the_gts_host_is_svc(tmp_path):
    rc, out = check(claim_run(tmp_path), "claim")
    assert rc == 0 and "cpu-native-check: PASS" in out, out


def test_claim_fails_when_gts_rounds_do_not_advance(tmp_path):
    rc, out = check(claim_run(tmp_path, rounds=(179, 179), age=5000), "claim")
    assert rc == 1 and "FAIL gts rounds did not advance after the claim" in out, out


def test_claim_fails_when_cppc_reads_do_not_advance(tmp_path):
    rc, out = check(claim_run(tmp_path, reads=(129021, 129021)), "claim")
    assert rc == 1 and "FAIL CPPC reads did not advance after the claim" in out, out


def test_claim_fails_without_handed_in_input(tmp_path):
    inp = (FIX / "claim-input" / "health-input.txt").read_text().replace("state handed", "state serviced")
    rc, out = check(claim_run(tmp_path, input_text=inp), "claim")
    assert rc == 1 and "FAIL no obhid claim" in out, out


def test_claim_fails_when_the_claim_returned_an_error(tmp_path):
    inp = (FIX / "claim-input" / "health-input.txt").read_text().replace("claim 0 at", "claim -22 at")
    rc, out = check(claim_run(tmp_path, input_text=inp), "claim")
    assert rc == 1 and "FAIL no obhid claim" in out, out


def test_claim_fails_when_the_gts_line_does_not_name_host_svc(tmp_path):
    rc, out = check(claim_run(tmp_path, host=False), "claim")
    assert rc == 1 and "FAIL" in out and "host=svc" in out, out


def test_claim_fails_when_the_guard_is_hard_latched(tmp_path):
    rc, out = check(claim_run(tmp_path, latched=1), "claim")
    assert rc == 1 and "FAIL read 1: guard not HARD-latched (latched=1)" in out, out


def test_claim_fails_without_the_second_read(tmp_path):
    d = claim_run(tmp_path)
    (d / "health-cpuperf-2.txt").unlink()
    (d / "health-cpuperf-cppc-2.txt").unlink()
    rc, out = check(d, "claim")
    assert rc == 1 and "FAIL" in out and "-2.txt" in out, out


def test_claim_passes_when_two_close_reads_show_the_same_round_but_fresh_sensors(tmp_path):
    rc, out = check(claim_run(tmp_path, rounds=(179, 179), age=766), "claim")
    assert rc == 0 and "ok   gts alive after the claim (rounds 179 -> 179, sensor ages 766/766 ms)" in out, out


def test_claim_fails_when_rounds_stand_still_and_one_read_has_a_stale_sensor(tmp_path):
    d = claim_run(tmp_path, rounds=(179, 179), age=766)
    p = d / "health-cpuperf-2.txt"
    p.write_text(re.sub(r"/\d+ms", "/9000ms", p.read_text()))
    rc, out = check(d, "claim")
    assert rc == 1 and "FAIL gts rounds did not advance after the claim (179 -> 179) and the sensors are not fresh" in out, out


def test_claim_fails_when_the_deadman_tripped(tmp_path):
    rc, out = check(claim_run(tmp_path, deadman=1), "claim")
    assert rc == 1 and "FAIL read 1: dead-man not tripped (deadman=1)" in out, out

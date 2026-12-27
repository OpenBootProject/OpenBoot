# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Runs the methods of SmcBattery.asl in acpiexec over scripted page contents (the words EL2 would serve; openboot/src/smc_telem.h).

acpiexec emulates the SystemMemory region, so a helper table writes the page's words and then the methods are evaluated. A stale page is what EL2
serves for one: every channel and the mask 0 (tests/dbg_host/test_smctelem.c checks that side). Skipped with a message without iasl or acpiexec
(IASL / ACPIEXEC or PATH)."""
import os
import pathlib
import re
import shutil
import subprocess
import sys
import tempfile

ASL = pathlib.Path(__file__).resolve().parents[1] / "OpenBootPkg/Drivers/OpenBootAcpiDxe/SmcBattery.asl"
UNK = 0xFFFFFFFF
MAGIC = 0x4D54424F
FIELDS = ["BMGC", "BVER", "BFLG", "BLID", "BMSK", "BMNS", "BCHG", "BPCT", "BCUR", "BVLT", "BFUL", "BDES", "BCYC"]
BIT = {"BMNS": 15, "BCHG": 16, "BPCT": 17, "BCUR": 18, "BVLT": 19, "BFUL": 21, "BDES": 22, "BCYC": 23, "BLID": 24}
ALL = sum(1 << b for b in BIT.values())


EVT = 0x10


def page(magic=MAGIC, ver=1, mask=ALL, mains=1, charging=0, pct=88, cur=0, volt=12895, full=8579, des=8693, cyc=17, flags=9, lid=0):
    return dict(zip(FIELDS, [magic, ver, flags, lid, mask, mains, charging, pct, cur & 0xFFFFFFFF, volt, full, des, cyc]))


STALE = page(mask=0, lid=0, mains=0, charging=0, pct=0, cur=0, volt=0, full=0, des=0, cyc=0)


def helper():
    ext = "".join(f"    External (\\_SB.{f}, FieldUnitObj)\n" for f in FIELDS)
    body = "".join(f"    Method (\\W{f[1:]}, 1) {{ \\_SB.{f} = Arg0 }}\n" for f in FIELDS)
    return f'DefinitionBlock ("", "SSDT", 2, "OPENBT", "TEST    ", 1)\n{{\n{ext}{body}}}\n'


class Run:
    def __init__(self, acpiexec, work):
        self.acpiexec, self.work = acpiexec, work

    def __call__(self, steps):
        """steps: a page dict (written) or a method path (evaluated). Returns one (value, notifies) per evaluated method."""
        cmds, wanted = [], []
        for s in steps:
            if isinstance(s, dict):
                cmds += [f"execute \\W{f[1:]} 0x{v:X}" for f, v in s.items()]
            else:
                cmds.append(f"execute {s}")
                wanted.append(s)
        # on stdin: the -b option's line is too short for a whole sequence
        out = subprocess.run([self.acpiexec, "bat.aml", "helper.aml"], input="\n".join(cmds + ["quit", ""]), cwd=self.work, capture_output=True,
                             text=True, timeout=60).stdout
        assert "AE_" not in out, out
        results = []
        for chunk in out.split("\nEvaluating ")[1:]:
            name = chunk.split("\n", 1)[0].strip()
            if name not in [w.split()[0] for w in wanted]:
                continue
            notes = [(n.rstrip("_"), int(v, 16)) for n, v in re.findall(r"Device Notify on \[(\w+)\] \S+ Value (0x[0-9A-Fa-f]+)", chunk)]
            ints = [int(v, 16) for v in re.findall(r"\[Integer\] = ([0-9A-Fa-f]+)", chunk)]
            strs = re.findall(r'\[String\] Length \w+ = "([^"]*)"', chunk)
            results.append((ints, strs, notes))
        assert len(results) == len(wanted), out
        return results


def main():
    iasl = os.environ.get("IASL") or shutil.which("iasl")
    acpiexec = os.environ.get("ACPIEXEC") or shutil.which("acpiexec")
    if not iasl or not acpiexec:
        print("test_smcbat_aml: iasl or acpiexec not found, skipped")
        return 0
    with tempfile.TemporaryDirectory() as d:
        work = pathlib.Path(d)
        (work / "bat.asl").write_bytes(ASL.read_bytes())
        (work / "helper.asl").write_text(helper())
        for f in ("bat.asl", "helper.asl"):
            subprocess.run([iasl, f], cwd=work, check=True, capture_output=True)
        run = Run(acpiexec, work)
        bst, bix, psr = "\\_SB.BAT0._BST", "\\_SB.BAT0._BIX", "\\_SB.AC0._PSR"
        sta, acsta, ntf = "\\_SB.BAT0._STA", "\\_SB.AC0._STA", "\\_SB.BNTF"

        def check(what, pg, state, rate, remain, volt, online, info=None):
            r = run([pg, bst, psr, bix, sta, acsta])
            assert r[0][0] == [state, rate, remain, volt], (what, r[0][0])
            assert r[1][0] == [online], (what, "_PSR", r[1][0])
            assert r[3][0] == [0x1F] and r[4][0] == [0x0F], (what, "_STA")
            if info:
                ints = r[2][0]
                assert [ints[2], ints[3], ints[8]] == list(info), (what, "_BIX", ints)
                assert ints[:2] == [0, 0] and ints[5] == 11540 and len(ints) == 16 and len(r[2][1]) == 4, (what, ints, r[2][1])

        def mwh(x):
            return x * 11540 // 1000

        full, des = mwh(8579), mwh(8693)
        full_rem = 88 * full // 100
        real = (des, full, 17)
        check("full, on mains: rate 0, not unknown", page(), 0, 0, full_rem, 12895, 1, info=real)
        check("charging", page(charging=1, cur=4761), 2, mwh(4761), full_rem, 12895, 1)
        check("discharging", page(mains=0, cur=-5321), 1, mwh(5321), full_rem, 12895, 0)
        check("draining on a weak charger", page(cur=-700), 1, mwh(700), full_rem, 12895, 1)
        check("-1 mA is not 'unknown'", page(mains=0, cur=-1), 1, mwh(1), full_rem, 12895, 0)
        check("the machine as read", page(full=8629, pct=100), 0, 0, 99578, 12895, 1, info=(des, 99578, 17))
        check("stale page", STALE, 0, UNK, UNK, UNK, 1, info=(UNK, UNK, UNK))
        check("no capacity channels: the percentage alone", page(mask=ALL & ~(7 << 21), full=0, des=0, cyc=0), 0, 0, 88, 12895, 1, info=(100, 100, UNK))
        check("percentage alone, a current: no rate", page(mask=ALL & ~(7 << 21), mains=0, cur=-900), 1, UNK, 88, 12895, 0, info=(100, 100, UNK))
        check("neither capacity nor percentage", page(mask=ALL & ~(1 << 17 | 1 << 21)), 0, 0, UNK, 12895, 1, info=(des, UNK, 17))
        # each invalid bit: only its own values become unknown
        d_ = dict(mains=0, cur=-5321)
        rate = mwh(5321)
        check("no mains bit", page(mask=ALL & ~(1 << 15), **d_), 1, rate, full_rem, 12895, 1)
        check("no mains bit, no current", page(mask=ALL & ~(1 << 15 | 1 << 18), **d_), 0, UNK, full_rem, 12895, 1)
        check("no charging bit", page(mask=ALL & ~(1 << 16), charging=1, cur=4761), 0, mwh(4761), full_rem, 12895, 1)
        check("no percent bit", page(mask=ALL & ~(1 << 17), **d_), 1, rate, UNK, 12895, 0)
        check("no current bit", page(mask=ALL & ~(1 << 18), **d_), 1, UNK, full_rem, 12895, 0)
        check("no voltage bit", page(mask=ALL & ~(1 << 19), **d_), 1, rate, full_rem, UNK, 0)
        check("no full bit", page(mask=ALL & ~(1 << 21)), 0, 0, 88, 12895, 1, info=(100, 100, 17))
        check("no design bit", page(mask=ALL & ~(1 << 22)), 0, 0, full_rem, 12895, 1, info=(UNK, full, 17))
        check("no cycle bit", page(mask=ALL & ~(1 << 23)), 0, 0, full_rem, 12895, 1, info=(des, full, UNK))
        check("a percent of 0 is not passed on", page(pct=0), 0, 0, UNK, 12895, 1)
        check("a percent above 100", page(pct=101), 0, 0, UNK, 12895, 1)
        check("zero capacity and voltage", page(full=0, des=0, volt=0, cyc=0), 0, 0, 88, UNK, 1, info=(100, 100, 0))

        # Windows asked before the first capacity reading: the next _BST asks it to read _BIX again, once
        early = page(mask=ALL & ~(7 << 21), full=0, des=0, cyc=0)
        r = run([page(), bst, early, bix, bst, page(), bst, bst, bix, bst])
        notes = [x[2] for x in r]
        assert notes == [[], [], [], [("BAT0", 0x81)], [], [], []], notes
        assert r[4][0][1] == 0 and r[5][0][2:4] == [des, full], (r[4], r[5])
        # and BNTF does the same
        r = run([early, ntf, page(), ntf, ntf])
        assert ("BAT0", 0x81) in r[1][2] and r[2][2] == [], [x[2] for x in r]

        for what, pg in (("no page", page(magic=0, mask=0)), ("another page version", page(ver=2))):
            r = run([pg, sta, acsta, ntf])
            assert r[0][0] == [0] and r[1][0] == [0] and r[2][2] == [], (what, r)

        # the lid: closed only for a valid raw 1
        lid, lsta = "\\_SB.LID0._LID", "\\_SB.LID0._STA"
        for what, pg, open_, present in (
                ("open", page(lid=0), 1, 0x0F), ("closed", page(lid=1), 0, 0x0F), ("a raw value other than 1", page(lid=2), 1, 0x0F),
                ("stale", page(flags=9, mask=0, lid=0), 1, 0x0F), ("stale page that still held 1", page(mask=0, lid=1), 1, 0x0F),
                ("invalid bit", page(mask=ALL & ~(1 << 24), lid=1), 1, 0x0F), ("no lid field (older EL2)", page(flags=1, mask=ALL & ~(1 << 24), lid=0), 1, 0),
                ("no page", page(magic=0, mask=0, lid=1), 1, 0), ("another page version", page(ver=2, lid=1), 1, 0)):
            r = run([pg, lid, lsta])
            assert r[0][0] == [open_] and r[1][0] == [present], (what, r)

        def lids(x):
            return [n for n in x[2] if n[0] == "LID0"]

        r = run([page(lid=0), ntf, ntf, page(lid=1), ntf, ntf, page(lid=0), ntf, ntf, page(lid=1), ntf, page(mask=0, lid=0), ntf, ntf])
        assert [lids(x) for x in r[1:]] == [[], [("LID0", 0x80)], [], [("LID0", 0x80)], [], [("LID0", 0x80)], [("LID0", 0x80)], []], [x[2] for x in r]
        r = run([page(flags=1, lid=1), ntf])
        assert lids(r[0]) == [], r

        # the event device and the thermal zone's hook: exactly one of them, chosen by header flag bit 4
        ged, evt, pol = "\\_SB.GEDB._STA", "\\_SB.GEDB._EVT 0x95", "\\_SB.BPOL"
        for what, pg, present in (("an EL2 that signals", page(flags=9 | EVT), 0x0F), ("an older EL2", page(flags=9), 0), ("the oldest EL2", page(flags=1), 0),
                                  ("no page", page(magic=0, flags=9 | EVT), 0), ("another page version", page(ver=2, flags=9 | EVT), 0)):
            assert run([pg, ged])[0][0] == [present], what
        r = run([page(flags=9 | EVT, lid=0), evt, evt, pol, page(flags=9 | EVT, lid=1), pol, pol, evt, evt])
        assert [lids(x) for x in r] == [[("LID0", 0x80)], [], [], [], [], [("LID0", 0x80)], []], [x[2] for x in r]
        assert r[2][2] == [] and r[3][2] == [] and r[4][2] == [], [x[2] for x in r]  # with the flag the hook does nothing at all
        r = run([page(flags=9, lid=0), pol, page(flags=9, lid=1), pol, pol])
        assert [lids(x) for x in r] == [[("LID0", 0x80)], [("LID0", 0x80)], []], [x[2] for x in r]

        # notifications: the first poll, then only on a change
        r = run([page(), ntf, ntf, page(cur=-3, volt=12000), ntf, page(mains=0, cur=-900), ntf, page(mains=0, cur=-900, pct=87), ntf,
                 page(mains=0, cur=-900, pct=87, full=8500), ntf, STALE, ntf, ntf])
        notes = [x[2] for x in r]
        assert notes[0] == [("LID0", 0x80), ("BAT0", 0x81), ("AC0", 0x80), ("BAT0", 0x80)], notes[0]
        assert notes[1] == [], notes[1]
        assert notes[2] == [("BAT0", 0x80)], notes[2]  # the state turned to discharging on mains; current and voltage alone say nothing
        assert notes[3] == [("AC0", 0x80), ("BAT0", 0x80)], notes[3]
        assert notes[4] == [("BAT0", 0x80)], notes[4]
        assert notes[5] == [("BAT0", 0x81)], notes[5]
        assert notes[6] == [("BAT0", 0x81), ("AC0", 0x80), ("BAT0", 0x80)], notes[6]  # turned stale: values unknown, source "online"
        assert notes[7] == [], notes[7]
        r = run([page(), ntf, page(cur=4000, volt=13000), ntf])
        assert r[1][2] == [], r[1][2]
    print("test_smcbat_aml: OK")
    return 0


if __name__ == "__main__":
    sys.exit(main())

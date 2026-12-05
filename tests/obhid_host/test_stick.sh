#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Host test for tools/winpe/obhid-stick.sh.
set -eu
root=$(cd "$(dirname "$0")/../.." && pwd)
tool=$root/tools/winpe/obhid-stick.sh
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

. "$root/tools/winpe/obhid-inf-lib.sh"
mkpkg() { # dir name cert
    mkdir -p "$1"
    for f in $2.inf $2.sys $2.cat $3; do echo "$f body" > "$1/$f"; done
}
mkpkg "$tmp/pkg" obhid obhid-test.cer
mkpkg "$tmp/pkg2" obusbc obusbc-test.cer

check_tree() { # outdir name cert srcpkg
    for f in $2.inf $2.sys $2.cat $3; do
        cmp "$4/$f" "$1/\$WinPEDriver\$/$2/$f"
        cmp "$4/$f" "$1/$2/$f"
    done
}

check_xml() { # outdir name...
    local out=$1; shift
    python3 -I -c '
import sys, os, re, xml.etree.ElementTree as ET
out = sys.argv[1]; names = sys.argv[2:]
assert os.path.isfile(os.path.join(out, "Autounattend.xml"))
t = ET.parse(os.path.join(out, "Autounattend.xml"))
comps = {e.get("name"): e for e in t.iter() if e.tag.endswith("component")}
assert sorted(comps) == ["Microsoft-Windows-Deployment", "Microsoft-Windows-PnpCustomizationsNonWinPE",
                         "Microsoft-Windows-PnpCustomizationsWinPE"], sorted(comps)
passes = {}
for s in t.iter():
    if s.tag.endswith("settings"):
        for c in s:
            passes[c.get("name")] = s.get("pass")
assert passes["Microsoft-Windows-PnpCustomizationsWinPE"] == "windowsPE"
assert passes["Microsoft-Windows-PnpCustomizationsNonWinPE"] == "offlineServicing"
assert passes["Microsoft-Windows-Deployment"] == "specialize"
# the specialize pass (cpuperf-r2): exactly the six platform-default commands, each within the 259 characters of RunSynchronousCommand/Path
dep = comps.pop("Microsoft-Windows-Deployment")
assert dep.get("processorArchitecture") == "arm64"
cmds = [c for c in dep.iter() if c.tag.endswith("RunSynchronousCommand")]
assert len(cmds) == 6, len(cmds)
ns = "{urn:schemas-microsoft-com:unattend}"
Q, BS = chr(34), chr(92)
key = BS.join(["HKLM", "SYSTEM", "CurrentControlSet", "Control", "Power", "PowerSettings", "54533251-82be-4824-96c1-47b60b740d00",
               "93b8b6dc-0698-4d1c-9ee4-0644e900c85d", "DefaultPowerSchemeValues"])
plans = ["381b4222-f694-41f0-9685-ff5bb260df2e", "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c", "a1841308-3541-4fab-bc81-f71556f20b4a"]
want_cmds = ["reg add " + Q + key + BS + g + Q + " /v " + v + "SettingIndex /t REG_DWORD /d 2 /f" for g in plans for v in ("AC", "DC")]
for i, c in enumerate(cmds, 1):
    assert c.find(ns + "Order").text == str(i), "Order"
    assert len(c.find(ns + "Path").text) <= 259, len(c.find(ns + "Path").text)
assert [c.find(ns + "Path").text for c in cmds] == want_cmds
for n, c in comps.items():
    assert c.get("processorArchitecture") == "arm64", n
    paths = [e.text for e in c.iter() if e.tag.endswith("}Path")]
    assert len(paths) == len(set(paths)), "duplicate paths"
    want = {d + ":\\" + nm for nm in names for d in "CDEFGHIJK"}
    assert set(paths) == want, sorted(set(paths) ^ want)
    for p in paths:
        assert os.path.isdir(os.path.join(out, p[3:])), p
    keys = [e.get("{http://schemas.microsoft.com/WMIConfig/2002/State}keyValue")
            for e in c.iter() if e.tag.endswith("PathAndCredentials")]
    assert keys == [str(i) for i in range(1, len(paths) + 1)], keys
# no other settings: only the two components, and no disk/key/account elements
assert not re.search(r"DiskConfiguration|ProductKey|UserAccounts|LocalAccount",
                     open(os.path.join(out, "Autounattend.xml")).read())
' "$out" "$@"
}

bash "$tool" "$tmp/pkg" "$tmp/out"
check_tree "$tmp/out" obhid obhid-test.cer "$tmp/pkg"
check_xml "$tmp/out" obhid
for k in 'testsigning on' '/enum all' 'citool -lp' 'setupact.log' 'setupapi.dev.log' '/NoReboot' 'untested' 'documented'; do
    grep -q -- "$k" "$tmp/out/OWNER-STEPS.txt" || { echo "OWNER-STEPS lacks: $k"; exit 1; }
done
grep -q '^1\. ' "$tmp/out/OWNER-STEPS.txt"
# power-defaults.cmd for an installed OS: the same six commands (CRLF), the effective value printed, no WinPE-only tools
python3 -I -c '
import sys
Q, BS = chr(34), chr(92)
key = BS.join(["HKLM", "SYSTEM", "CurrentControlSet", "Control", "Power", "PowerSettings", "54533251-82be-4824-96c1-47b60b740d00",
               "93b8b6dc-0698-4d1c-9ee4-0644e900c85d", "DefaultPowerSchemeValues"])
plans = ["381b4222-f694-41f0-9685-ff5bb260df2e", "8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c", "a1841308-3541-4fab-bc81-f71556f20b4a"]
b = open(sys.argv[1], "rb").read()
assert b.count(b"\r\n") == b.count(b"\n"), "not CRLF"
lines = b.decode().replace("\r", "").split("\n")
want = ["reg add " + Q + key + BS + g + Q + " /v " + v + "SettingIndex /t REG_DWORD /d 2 /f || set RC=1" for g in plans for v in ("AC", "DC")]
assert [l for l in lines if l.startswith("reg add ")] == want
assert "powercfg /setactive SCHEME_CURRENT" in lines
assert any(l.startswith("powercfg /qh SCHEME_CURRENT SUB_PROCESSOR 93b8b6dc-0698-4d1c-9ee4-0644e900c85d | findstr") for l in lines)
assert lines[-2] == "exit /b %RC%" or lines[-1] == "exit /b %RC%"
' "$tmp/out/power-defaults.cmd"
! grep -qiE 'certutil|drvload' "$tmp/out/power-defaults.cmd" || { echo "power-defaults.cmd uses a tool it does not need"; exit 1; }
# WinPE script: drvload only, no certificate tools. Installed-OS script: certutil, not for WinPE.
grep -qi 'drvload' "$tmp/out/winpe-load.cmd"
grep -q 'obhid.inf' "$tmp/out/winpe-load.cmd"
! grep -qi 'certutil\|certmgr' "$tmp/out/winpe-load.cmd" || { echo "winpe-load.cmd uses a certificate tool WinPE lacks"; exit 1; }
grep -q 'obhid-test.cer' "$tmp/out/trust-cert.cmd"
grep -q 'obhid.inf' "$tmp/out/trust-cert.cmd"
grep -qi 'certutil -addstore' "$tmp/out/trust-cert.cmd"
! grep -qi 'certmgr\|where ' "$tmp/out/trust-cert.cmd" || { echo "trust-cert.cmd still probes for certmgr"; exit 1; }
grep -qi 'installed' "$tmp/out/trust-cert.cmd"
grep -qi 'untested' "$tmp/out/trust-cert.cmd" "$tmp/out/winpe-load.cmd"
O=$tmp/out/OWNER-STEPS.txt
for k in '7619dcc9-fafe-11d9-b411-000476eba25f' '/set {default} testsigning on' '/enum {default}' 'testsigning             Yes' \
         'Rufus-style' 'host-tested only' 'inferred' 'dir <stick>:\EFI\Microsoft\Boot\BCD' 'assign letter=S' 'remove letter=S' 'select volume N' 'OWNER-ONLY' 'in one piece' 'NTFS data partition' 'UEFI:NTFS' '7.09 GiB' '\EFI\Microsoft\Boot\BCD' 'build 26100' '26300' 'KMDF 1.35' 'winpe-load.cmd' 'MsHidKmdf.inf' 'NO certificate step in'; do
    grep -qF -- "$k" "$O" || { echo "OWNER-STEPS lacks: $k"; exit 1; }
done
for g in "$O" "$tool" "$root/docs/obhid.md"; do
    ! grep -qiE 'mkstick|\.swm|split' "$g" || { echo "$g still mentions mkstick / .swm / split"; exit 1; }
done
# step 6: the ESP gets its letter before bcdedit uses it, and loses it afterwards
a=$(grep -n 'assign letter=S' "$O" | head -1 | cut -d: -f1); b=$(grep -n 'bcdedit /store S:' "$O" | head -1 | cut -d: -f1)
c=$(grep -n 'remove letter=S' "$O" | head -1 | cut -d: -f1)
[ -n "$a" ] && [ -n "$b" ] && [ -n "$c" ] && [ "$a" -lt "$b" ] && [ "$b" -lt "$c" ] || { echo "OWNER-STEPS step 6 order is not assign, bcdedit, remove"; exit 1; }
! grep -q '<esp>' "$O" || { echo "OWNER-STEPS still uses an unassigned <esp> letter"; exit 1; }
! grep -q 'certutil' <(sed -n '/^4\. /,/^5\. /p' "$O" | grep -v 'neither certutil') || { echo "OWNER-STEPS step 4 (WinPE) still uses certutil"; exit 1; }
! grep -qi 'remove-policy' "$tmp/out/trust-cert.cmd" "$tmp/out/OWNER-STEPS.txt" || { echo "policy removal scripted"; exit 1; }

# two driver directories
bash "$tool" "$tmp/pkg" "$tmp/pkg2" "$tmp/out2"
check_tree "$tmp/out2" obhid obhid-test.cer "$tmp/pkg"
check_tree "$tmp/out2" obusbc obusbc-test.cer "$tmp/pkg2"
check_xml "$tmp/out2" obhid obusbc
grep -q 'obusbc-test.cer' "$tmp/out2/trust-cert.cmd"
grep -q 'obusbc.inf' "$tmp/out2/trust-cert.cmd"
grep -q 'obusbc.inf' "$tmp/out2/winpe-load.cmd"

# missing file, duplicate driver name
rm "$tmp/pkg2/obusbc.cat"
if bash "$tool" "$tmp/pkg" "$tmp/pkg2" "$tmp/out3" 2>/dev/null; then echo "incomplete package accepted"; exit 1; fi
if bash "$tool" "$tmp/pkg" "$tmp/pkg" "$tmp/out4" 2>/dev/null; then echo "duplicate package accepted"; exit 1; fi

if bash "$tool" "$tmp/pkg" "$tmp/stick.img" 2>/dev/null; then echo ".img outdir accepted"; exit 1; fi
# an INF that pulls MsHidKmdf.inf in through Include/Needs cannot install in WinPE: the tool refuses it
mkpkg "$tmp/pkgbad" obhid obhid-test.cer
printf 'Include=MsHidKmdf.inf\nNeeds=MsHidKmdf.NT.Services\n' >> "$tmp/pkgbad/obhid.inf"
if bash "$tool" "$tmp/pkgbad" "$tmp/outbad" 2>/dev/null; then echo "Include/Needs MsHidKmdf.inf INF accepted"; exit 1; fi
# the same text in a comment is fine
mkpkg "$tmp/pkgok" obhid obhid-test.cer
printf '; Include=MsHidKmdf.inf\n; Needs=MsHidKmdf.NT.Services\n' >> "$tmp/pkgok/obhid.inf"
bash "$tool" "$tmp/pkgok" "$tmp/outok" >/dev/null
# the stick tool uses the shared check: a package that copies the inbox mshidkmdf.sys is refused too
mkpkg "$tmp/pkgcp" obhid obhid-test.cer
printf 'CopyFiles=@mshidkmdf.sys\n' >> "$tmp/pkgcp/obhid.inf"
if bash "$tool" "$tmp/pkgcp" "$tmp/outcp" 2>/dev/null; then echo "CopyFiles=@mshidkmdf.sys INF accepted"; exit 1; fi
# the real INF passes the shared check
[ -z "$(obhid_inf_problems "$root/win/input/obhid/obhid.inf")" ] || { echo "real obhid.inf fails the INF check"; exit 1; }
if bash "$tool" "$tmp/pkg" /dev/null 2>/dev/null; then echo "block/char device accepted"; exit 1; fi
echo "test_stick: PASS"

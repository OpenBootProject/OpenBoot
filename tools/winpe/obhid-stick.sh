#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Lay out driver packages for the Windows Setup stick under <outdir>.
# Copy the tree onto the root of the NTFS data partition of the Rufus-style stick (install.wim in one piece; the small FAT UEFI:NTFS
# partition is not touched) by hand; this script never writes a device or an image.
# usage: obhid-stick.sh [<pkgdir>...] <outdir>
# Each <pkgdir> holds <name>.inf, <name>.sys, <name>.cat and one or more *.cer (the test certificate).
# Default pkgdir: out/obhid-vm/release (tools/win/build-obhid-vm.sh release). More than one pkgdir
# (e.g. win/usb/obusbc later) is laid out as a second driver folder next to the first.
# stock-media-facts.md (nothing verified on real media).
# Stock Setup image (boot.wim idx 2, build 26100) has pnputil, drvload, bcdedit, mshidkmdf.sys, KMDF 1.35 but NO certutil, certmgr,
# citool and NO INF\MsHidKmdf.inf: so the package INF must be self-contained (no Include=MsHidKmdf.inf), and certificate trust
# is done in the installed OS (trust-cert.cmd), not in WinPE (winpe-load.cmd only drvloads).
set -eu

top=$(cd "$(dirname "$0")/../.." && pwd)
args=()
for a in "$@"; do
    case $a in
        -*) echo "unknown option: $a" >&2; exit 2 ;;
        *) args+=("$a") ;;
    esac
done
n=${#args[@]}
[ "$n" -ge 1 ] || { echo "usage: $0 [<pkgdir>...] <outdir>" >&2; exit 2; }
out=${args[$((n-1))]}
if [ "$n" -eq 1 ]; then pkgs=("$top/out/obhid-vm/release"); else pkgs=("${args[@]:0:$((n-1))}"); fi

if [ -b "$out" ] || [ -c "$out" ] || [[ $out == *.img ]]; then
    echo "refusing outdir $out: device or image file" >&2
    exit 1
fi

# validate every package first: name from its single .inf
names=()
for pkg in "${pkgs[@]}"; do
    infs=("$pkg"/*.inf)
    [ ${#infs[@]} -eq 1 ] && [ -f "${infs[0]}" ] || { echo "$pkg: need exactly one .inf" >&2; exit 1; }
    name=$(basename "${infs[0]}" .inf)
    for f in $name.sys $name.cat; do
        [ -f "$pkg/$f" ] || { echo "missing $pkg/$f" >&2; exit 1; }
    done
    cers=("$pkg"/*.cer)
    [ -f "${cers[0]}" ] || { echo "missing $pkg/*.cer" >&2; exit 1; }
    for e in ${names[@]+"${names[@]}"}; do
        [ "$e" != "$name" ] || { echo "duplicate driver name $name" >&2; exit 1; }
    done
    names+=("$name")
done

letters="C D E F G H I J K"
cers_all=()
for i in "${!pkgs[@]}"; do
    pkg=${pkgs[$i]}; name=${names[$i]}
    for dir in "$out/\$WinPEDriver\$/$name" "$out/$name"; do
        mkdir -p "$dir"
        for f in $name.inf $name.sys $name.cat "$pkg"/*.cer; do cp "$pkg/$(basename "$f")" "$dir/"; done
    done
    for c in "$pkg"/*.cer; do cers_all+=("$name/$(basename "$c")"); done
done

# Platform defaults (cpuperf-r2): the heterogeneous thread scheduling policy of the three built-in power plans (Balanced, High performance, Power saver), AC and DC, = 2
# "Prefer performant processors". Why: on the M5 Pro the 12 M cores are about 0.72 of a P core, not little cores, and with the stock default 5 "Automatic" Windows demotes
# a thread of a process in session 0 (services, ssh) or with default power throttling to the M cores after about 2.75 s (Geekbench single-core 2383 from ssh against
# 3008 from the console session, 2901 from ssh with this setting; hetero-sched.md of the cpu-gb7 study). Where: the DEFAULT values of the plans, HKLM\SYSTEM\CurrentControlSet\
# Control\Power\PowerSettings\<subgroup>\<setting>\DefaultPowerSchemeValues\<plan>\{AC,DC}SettingIndex, which powrprof returns for a plan with no value of its own
# (measured on the build VM, Windows 11 26300: no User\PowerSchemes entry, the effective index follows the default at once); a value the user or an admin sets on a plan
# stays untouched. Why not the driver INF: a HKLM write from an INF is not isolated to HKR (infverif /w ERROR(1321), the INF is also the boot-critical storage / keyboard
# package); why not only powercfg: a plan reset (powercfg /restoredefaultschemes) would bring 5 back. The same six lines go three ways, from this one table: the specialize
# pass of Autounattend.xml (Setup runs them once in the new OS), power-defaults.cmd for an installed OS (elevated; the CKS installer can call it), OWNER-STEPS.txt.
power_key='SYSTEM\CurrentControlSet\Control\Power\PowerSettings\54533251-82be-4824-96c1-47b60b740d00\93b8b6dc-0698-4d1c-9ee4-0644e900c85d\DefaultPowerSchemeValues'
power_plans="381b4222-f694-41f0-9685-ff5bb260df2e 8c5e7fda-e8bf-4a96-9a85-a6e23a8c635c a1841308-3541-4fab-bc81-f71556f20b4a"
power_cmds() {
    local g v
    for g in $power_plans; do
        for v in ACSettingIndex DCSettingIndex; do
            printf 'reg add "HKLM\\%s\\%s" /v %s /t REG_DWORD /d 2 /f\n' "$power_key" "$g" "$v"
        done
    done
}
xml_power() {
    local k=1 c
    while IFS= read -r c; do
        printf '        <RunSynchronousCommand wcm:action="add"><Order>%d</Order><Path>%s</Path><Description>Prefer performant processors (heterogeneous scheduling policy 2) in the default of plan %d</Description></RunSynchronousCommand>\n' "$k" "$c" "$(( (k + 1) / 2 ))"
        k=$((k+1))
    done < <(power_cmds)
}

# Autounattend.xml: exact root file name; windowsPE and offlineServicing driver paths, and the specialize pass of the platform defaults above.
xml_paths() {
    local k=1 nm d
    for nm in "${names[@]}"; do
        for d in $letters; do
            printf '          <PathAndCredentials wcm:keyValue="%d" wcm:action="add"><Path>%s:\\%s</Path></PathAndCredentials>\n' "$k" "$d" "$nm"
            k=$((k+1))
        done
    done
}
{
    cat <<'XML'
<?xml version="1.0" encoding="utf-8"?>
<unattend xmlns="urn:schemas-microsoft-com:unattend" xmlns:wcm="http://schemas.microsoft.com/WMIConfig/2002/State">
  <!-- Driver paths, and one specialize pass with the platform defaults (power plan scheduling policy). The stick's drive letter in Setup is
       not known in advance, so each driver folder is listed on several letters. Not verified on real media. -->
  <settings pass="windowsPE">
    <component name="Microsoft-Windows-PnpCustomizationsWinPE" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <DriverPaths>
XML
    xml_paths
    cat <<'XML'
      </DriverPaths>
    </component>
  </settings>
  <settings pass="offlineServicing">
    <component name="Microsoft-Windows-PnpCustomizationsNonWinPE" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <DriverPaths>
XML
    xml_paths
    cat <<'XML'
      </DriverPaths>
    </component>
  </settings>
  <settings pass="specialize">
    <component name="Microsoft-Windows-Deployment" processorArchitecture="arm64" publicKeyToken="31bf3856ad364e35" language="neutral" versionScope="nonSxS">
      <RunSynchronous>
XML
    xml_power
    cat <<'XML'
      </RunSynchronous>
    </component>
  </settings>
</unattend>
XML
} > "$out/Autounattend.xml"

# An INF that cannot install in WinPE is a build error here, not a surprise at the stick: Include/Needs of MsHidKmdf.inf cannot
# resolve in boot.wim (no INF\MsHidKmdf.inf there), and mshidkmdf.sys is inbox (no CopyFiles). Shared check, comments ignored.
. "$top/tools/winpe/obhid-inf-lib.sh"
for pkg in "${pkgs[@]}"; do
    inf=$(ls "$pkg"/*.inf)
    probs=$(inf_winpe_problems "$inf")
    if [ -n "$probs" ]; then
        echo "$inf: $probs" >&2
        exit 1
    fi
done

# winpe-load.cmd for the WinPE prompt (Shift+F10), run from the stick: drvload only. No certificate step: WinPE has no
# certutil / certmgr; trust is done in the installed OS (trust-cert.cmd).
{
    cat <<'CMD'
@echo off
rem Run from the stick's NTFS data partition at the WinPE prompt (Shift+F10): <stick>:\winpe-load.cmd
rem drvload loads the INF into the running WinPE (drvload.exe and pnputil.exe are in boot.wim). No certificate tools exist in WinPE.
rem Needs testsigning on in the stick BCD (OWNER-STEPS.txt step 2). UNTESTED on real media.
set S=%~dp0
CMD
    for nm in "${names[@]}"; do
        cat <<CMD
rem untested: load $nm.inf into WinPE (pnputil is the fallback if drvload fails)
drvload "%S%$nm\\$nm.inf" || pnputil /add-driver "%S%$nm\\$nm.inf" /install
CMD
    done
} | sed 's/$/\r/' > "$out/winpe-load.cmd"

# trust-cert.cmd for the INSTALLED OS (elevated prompt): certutil exists there (build 26300), not in WinPE.
{
    cat <<'CMD'
@echo off
rem Run in the INSTALLED Windows, elevated prompt, from the stick: <stick>:\trust-cert.cmd
rem Not for WinPE (it has no certificate tools). The installed OS has certutil. UNTESTED on real media.
set S=%~dp0
CMD
    for c in "${cers_all[@]}"; do
        w=${c//\//\\}
        cat <<CMD
rem untested: certificate $w to Trusted Root and Trusted Publishers
certutil -addstore -f Root "%S%$w"
certutil -addstore -f TrustedPublisher "%S%$w"
CMD
    done
    for nm in "${names[@]}"; do
        cat <<CMD
rem untested: (re)install $nm.inf into the driver store and bind it
pnputil /add-driver "%S%$nm\\$nm.inf" /install
CMD
    done
} | sed 's/$/\r/' > "$out/trust-cert.cmd"

# power-defaults.cmd for an INSTALLED OS (elevated prompt): the platform defaults above, then the effective value of the current plan printed. For a Windows that was not
# installed from this stick's Autounattend.xml, or that the CKS installer is configuring. Idempotent; a plan the user changed (its own value) is not touched.
{
    cat <<'CMD'
@echo off
rem Run in the INSTALLED Windows, elevated prompt: <stick>:\power-defaults.cmd
rem Sets the DEFAULT heterogeneous thread scheduling policy (SCHEDPOLICY 93b8b6dc-0698-4d1c-9ee4-0644e900c85d) of the Balanced, High performance and Power saver plans to 2
rem (Prefer performant processors), AC and DC. A value the user or an admin set on a plan itself is not changed. Takes effect for plans without a value of their own at once;
rem `powercfg /setactive SCHEME_CURRENT` or a restart applies it to the running plan. Verified on the build VM (Windows 11 26300 x64), not on the M5.
set RC=0
CMD
    while IFS= read -r c; do
        printf '%s || set RC=1\n' "$c"
    done < <(power_cmds)
    cat <<'CMD'
powercfg /setactive SCHEME_CURRENT
powercfg /qh SCHEME_CURRENT SUB_PROCESSOR 93b8b6dc-0698-4d1c-9ee4-0644e900c85d | findstr /C:"Current"
echo power-defaults: RC=%RC%
exit /b %RC%
CMD
} | sed 's/$/\r/' > "$out/power-defaults.cmd"

cat > "$out/OWNER-STEPS.txt" <<'STEPS'
Maintainer-only steps. Our tools only made this tree. Source: testsigned-in-setup.md, stock-media-facts.md; nothing
here is verified on real media. "documented" = a Microsoft page says so (often Windows Server scope);
"untested" = our inference or undocumented. <stick> is the stick's drive letter on the machine where you
edit it; <letter> is its letter inside Setup (unknown in advance).

Facts about the stock Windows 11 ARM64 media (build 26300 ISO, from the image listings):
  - Setup runs from boot.wim index 2 "Windows Setup" = build 26100 (SP build 9457); the installed OS in
    install.wim is build 26300. Both carry KMDF 1.35 (Wdf01000.sys), so obhid's KmdfLibraryVersion 1.15 binds in both.
  - boot.wim HAS: mshidkmdf.sys, hidclass.sys, hidparse.sys, kbdhid.sys, mouhid.sys, MTConfig.sys, pnputil.exe,
    drvload.exe, bcdedit.exe.
  - boot.wim LACKS: INF\MsHidKmdf.inf, certutil.exe, certmgr.exe, CiTool.exe. So obhid.inf is self-contained
    (it adds the inbox mshidkmdf service itself) and certificate trust is done in the installed OS, not in WinPE.
  - install.wim HAS certutil.exe, CiTool.exe and INF\MsHidKmdf.inf.
  - Stock BCD (\EFI\Microsoft\Boot\BCD): default entry {7619dcc9-fafe-11d9-b411-000476eba25f} "Windows Setup",
    no testsigning element.

1. [maintainer decision 2026-11-10: "the working path"; host-tested only, efi/tests/test_windows_media_e2e.py test_rufus_ntfs_gpt;
   no hardware run of this layout is recorded in the repo] The stick is Rufus-style: TWO partitions.
     - Big NTFS data partition: the whole ISO tree, install.wim (7.09 GiB, 7612941295 bytes) in one piece, plus everything
       in this directory. NTFS has no 4 GiB file limit, so install.wim stays whole. Copy the contents of this directory to the
       root of THIS partition: $WinPEDriver$\, obhid\, Autounattend.xml (exact name, at the root), winpe-load.cmd,
       trust-cert.cmd, power-defaults.cmd, OWNER-STEPS.txt.
     - Small FAT partition (UEFI:NTFS loader, about 1 MiB): holds only the NTFS loader that boots from the NTFS partition.
       Do not edit it and do not copy anything into it.
   <stick> below means the drive letter of the NTFS data partition on the machine where you edit it. boot.wim is not modified.

2. Testsigning on the stick BCD. [inferred, not in any repo record] the BCD to edit is the one on the NTFS data partition,
   <stick>:\EFI\Microsoft\Boot\BCD (the ISO tree is copied there; the FAT loader partition has no BCD to edit). Check
   first that it exists:
     dir <stick>:\EFI\Microsoft\Boot\BCD
   If it is not there, stop and tell us (do not edit another BCD). [documented] the bcdedit commands, from an elevated prompt
   on Windows:
     bcdedit /store <stick>:\EFI\Microsoft\Boot\BCD /enum all
     bcdedit /store <stick>:\EFI\Microsoft\Boot\BCD /set {default} testsigning on
     bcdedit /store <stick>:\EFI\Microsoft\Boot\BCD /enum {default}
   {default} is {7619dcc9-fafe-11d9-b411-000476eba25f} "Windows Setup" (stock BCD); if bcdedit does not resolve {default},
   use that id literally: /set {7619dcc9-fafe-11d9-b411-000476eba25f} testsigning on.
   Verify: the last output must contain the line "testsigning             Yes". If /enum all lists another
   loader entry that is booted instead, set the same flag on it with its id.
   If bcdedit says the value is protected by Secure Boot policy, stop and tell us.

3. [untested] Boot the stick (UEFI:NTFS loader, then the NTFS partition's Windows Setup). Autounattend.xml (documented route for client Setup: root of removable media;
   windowsPE DriverPaths) points at <letter>:\obhid on letters C-K. The $WinPEDriver$ copy is a second route that
   is documented for Windows Server only. How Setup treats a folder that does not exist on a given letter is
   untested.

4. [untested] If the built-in keyboard does not work in Setup, use an external USB keyboard to open the prompt
   (Shift+F10) and run:
     <letter>:\winpe-load.cmd
   It runs drvload on <letter>:\obhid\obhid.inf (pnputil /add-driver as fallback). There is NO certificate step in
   WinPE: boot.wim has neither certutil nor certmgr. Whether Setup/WinPE accepts the test-signed catalog with
   testsigning on and the test root untrusted is untested; if drvload reports a signature problem, report the
   text, then continue with step 7 (trust in the installed OS).

5. [documented, Windows Server 2016/2019 scope] Windows Driver Policy: this may block kernel drivers that
   are not WHCP-signed, and the Microsoft page does not say whether testsigning exempts them
   [untested]. DIAGNOSIS ONLY, in the installed OS (CiTool.exe is in install.wim, not in boot.wim):
     citool -lp
   (citool -lp -json for detail). If a Windows Driver Policy is listed as enforced, report it.
   Removing a policy is your decision; this tree does not do it.

6. OWNER-ONLY, touches the internal disk. [documented, Server scope] Installed OS testsigning BEFORE first boot. Start Setup
   with setup.exe /NoReboot (SetupConfig NoReboot also works), let the copy finish, then at the WinPE prompt (Shift+F10).
   The new install's ESP (the ~100 MB FAT32 "System" partition on the internal disk) has no drive letter in WinPE; give it
   one, edit its BCD, take the letter away again. Use S: if free (check with: diskpart, list volume).
     diskpart
       list volume                  (find the ~100 MB FAT32 volume labelled System on the INTERNAL disk, not the stick;
                                     note its number N; if unsure, "detail disk" per disk first; touch no other volume)
       select volume N
       assign letter=S
       exit
     dir S:\EFI\Microsoft\Boot\BCD                  (must exist; if not, stop: wrong volume)
     bcdedit /store S:\EFI\Microsoft\Boot\BCD /set {default} testsigning on
     bcdedit /store S:\EFI\Microsoft\Boot\BCD /enum {default}     (must show "testsigning             Yes")
     diskpart
       select volume N
       remove letter=S
       exit
   Then reboot. Do not turn testsigning off later without thought: the machine may fail to boot.
   Look for the "Test Mode" watermark on the desktop.

7. [documented] Certificate trust and fallback after first boot (keep an external USB keyboard for OOBE, the
   built-in one needs obhid loaded, which needs testsigning). Elevated prompt in the installed OS, where certutil
   exists:
     bcdedit /set testsigning on          (restart; skip if step 6 was done)
     <stick>:\trust-cert.cmd              (certutil -addstore -f Root / TrustedPublisher <cer>, then pnputil /add-driver /install)
   The same by hand:
     certutil -addstore -f Root <path>\obhid-test.cer
     certutil -addstore -f TrustedPublisher <path>\obhid-test.cer
     pnputil /add-driver <path>\obhid.inf /install

8. How to tell obhid loaded (all [untested] on this hardware):
   - Setup screen: the built-in keyboard types in Setup (first page, or Shift+F10 prompt); the
     trackpad moves the pointer.
   - X:\Windows\Panther\setupact.log (WinPE) / C:\Windows\Panther\setupact.log: search for obhid and
     for driver path / PnpCustomizations lines.
   - X:\Windows\INF\setupapi.dev.log (WinPE) / C:\Windows\INF\setupapi.dev.log: search for obhid.inf;
     look for the install section completing and for signature / untrusted-publisher lines.
   - In the installed OS: Device Manager, device ACPI\OBHD0001 without a yellow mark; Test Mode
     watermark present.

9. Platform default: heterogeneous thread scheduling policy 2 ("Prefer performant processors") in the Balanced, High performance and
   Power saver plans (AC and DC). Why: with the stock default 5 "Automatic" Windows moves a thread of a process in session 0 (services,
   ssh) or with default power throttling from the P to the M cores after about 2.75 s, and on this machine the M cores are about 0.72 of
   a P core, not little cores (Geekbench single-core 2383 from ssh against 3008 from the console session, 2901 from ssh with the policy 2).
   [verified on the build VM, Windows 11 26300 x64: the written value is the effective one at once; NOT run on the M5 from this tree]
     - Fresh install: the specialize pass of Autounattend.xml writes the six DEFAULT values (HKLM\SYSTEM\CurrentControlSet\Control\Power\
       PowerSettings\54533251-...\93b8b6dc-...\DefaultPowerSchemeValues\<plan>\ACSettingIndex and DCSettingIndex = 2) once in the new
       OS [untested on real media: the specialize pass of an answer file on the stick root is documented, not tried here].
     - A Windows that is already installed (or that the CKS installer is setting up): elevated prompt, <stick>:\power-defaults.cmd (the
       same six values, then powercfg /setactive and the effective value printed; it ends with "power-defaults: RC=0").
     - A value that the user or an administrator sets on a plan itself is never touched, only the defaults. Undo: set the six values
       back to 5 (the stock default) and run powercfg /setactive SCHEME_CURRENT.
STEPS

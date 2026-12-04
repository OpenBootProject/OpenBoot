#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The firmware's N1 lookup (installer plan 5.2) in uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/WlanPt.c, as a static rule (the EDK2 tree is not needed):
#   1. with a pin in the record the file is \EFI\OpenBoot\fw\n1-<pin>.bin on the file system of the partition named by EspGuid, of exactly N1Size bytes;
#   2. a record that requires the pin (release) and carries none loads nothing: the legacy name is reachable only in the branch after that refusal;
#   3. the lookup does not depend on the install window: nothing in this file reads a window or a verdict;
#   4. the handoff producer sets the pin-required flag in the release profile only, and takes the pin from the slot whatever the window said.
# Self-test: planted sources must each fail.
# Usage: check_wlanpt_source.sh [WlanPt.c [uefi_launch.c]]
set -u
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
src=${1:-$root/uefi/OpenBootPkg/Drivers/OpenBootAcpiDxe/WlanPt.c}
launch=${2:-$root/openboot/src/uefi_launch.c}
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT

has() { grep -qF -- "$2" "$1"; }
check() { # WlanPt.c uefi_launch.c
    local f=$1 l=$2 bad=0 rd
    rd=$(awk 'index($0, "WlanFwRead (") && !/;/ { n++ } n >= 1 && /^\{/ { on = 1 } on { print } on && $0 == "}" { exit }' "$f")
    [ -n "$rd" ] || { echo "WlanFwRead not found"; return 1; }
    has "$f" 'L"\\EFI\\OpenBoot\\fw\\n1-"' || { echo "the pinned directory prefix is gone"; bad=1; }
    grep -qF 'if (Pinned && !WlanFsIsEsp (Handles[Index], &mWlan.EspGuid)) {' <<<"$rd" || { echo "a pinned lookup is not restricted to the pin's ESP"; bad=1; }
    grep -qF 'Info->FileSize == mWlan.N1Size' <<<"$rd" || { echo "the pinned file's size is not compared with N1Size"; bad=1; }
    grep -qF 'MEDIA_HARDDRIVE_DP' "$f" && grep -qF 'SIGNATURE_TYPE_GUID' "$f" || { echo "the ESP is not identified by its GPT partition GUID"; bad=1; }
    # the refusal comes before the legacy path is chosen
    local i_ref i_leg
    i_ref=$(grep -nF 'OPENBOOT_WLAN_PIN_REQUIRED' <<<"$rd" | head -1 | cut -d: -f1)
    i_leg=$(grep -nF 'Path = WLAN_FW_PATH;' <<<"$rd" | head -1 | cut -d: -f1)
    if [ -z "$i_ref" ] || [ -z "$i_leg" ] || [ "$i_ref" -ge "$i_leg" ]; then echo "the legacy name is reachable without the PIN_REQUIRED refusal in front of it"; bad=1; fi
    [ "$(grep -cF 'WLAN_FW_PATH' <<<"$rd")" = 1 ] || { echo "the legacy name is used more than once in the lookup"; bad=1; }
    if grep -qiE 'window|verdict|esp_out|EspOut' <<<"$rd"; then echo "the lookup reads the window or its verdict"; bad=1; fi
    grep -qF 'layout.WlanPinRequired = 1;' "$l" || { echo "uefi_launch.c does not set WlanPinRequired"; bad=1; }
    awk '/#ifdef OB_RELEASE_PROFILE/ { on = 1; next } /#endif|#else/ { on = 0 } on { print }' "$l" | grep -qF 'layout.WlanPinRequired = 1;' || { echo "WlanPinRequired is not set under OB_RELEASE_PROFILE only"; bad=1; }
    grep -qF 'layout.WlanN1Size = sv->n1_size;' "$l" || { echo "the pin is not taken from the slot view"; bad=1; }
    return $bad
}

fail=0
out=$(check "$src" "$launch") || { echo "check_wlanpt_source: FAIL: $out" >&2; fail=1; }
plant() { # name file-var sed
    local f=$src l=$launch
    if [ "$2" = src ]; then sed "$3" "$src" >"$tmp/w.c"; f=$tmp/w.c; else sed "$3" "$launch" >"$tmp/l.c"; l=$tmp/l.c; fi
    check "$f" "$l" >/dev/null 2>&1 && { echo "check_wlanpt_source: self-test: the plant '$1' passed" >&2; fail=1; }
}
plant 'any file system' src 's/if (Pinned \&\& !WlanFsIsEsp (Handles\[Index\], \&mWlan.EspGuid)) {/if (0) {/'
plant 'size not compared' src 's/ \&\& (!Pinned || (Info->FileSize == mWlan.N1Size))//'
plant 'legacy name without refusal' src 's/} else if ((mWlan.Flags \& OPENBOOT_WLAN_PIN_REQUIRED) != 0) {/} else if (0) {/'
plant 'lookup reads the window' src 's/Pinned  = (mWlan.N1Size != 0);/Pinned  = (mWlan.N1Size != 0); \/* window *\//'
plant 'pin required always' launch 's/^#ifdef OB_RELEASE_PROFILE$/#if 0/'
plant 'pin not from the slot' launch 's/layout.WlanN1Size = sv->n1_size;/layout.WlanN1Size = 0;/'
[ "$fail" -eq 0 ] && echo "check_wlanpt_source: pinned lookup by esp_guid and size; no legacy path in a release record (6 plants refused)"
exit "$fail"

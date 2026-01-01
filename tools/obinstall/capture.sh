#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Read-only capture pack from the maintainer's macOS. Usage: sudo sh capture.sh <outdir>
# Runs only: diskutil list/apfs list/info (-plist), bputil -d -v / -h, kmutil help configure-boot,
# nvram -p, ioreg (read forms), md5 -q, ls. Writes only new files inside <outdir>.
set -u
out=${1:-}
[ -n "$out" ] || { echo "usage: capture.sh <outdir>" >&2; exit 2; }
mkdir -p "$out" || exit 1
PB=${OB_PREBOOT:-/System/Volumes/Preboot}
ISC=${OB_ISCPREBOOT:-/System/Volumes/iSCPreboot}
written=""
note() { written="$written $1"; }

# copy a text/XML file using shell reads only
copy() { # src dst
    [ -r "$1" ] || return 1
    while IFS= read -r l || [ -n "$l" ]; do printf '%s\n' "$l"; done < "$1" > "$2" && note "$2"
}
cap() { # dst cmd...
    d=$1; shift
    "$@" > "$out/$d" 2>&1 || true
    note "$out/$d"
}

cap diskutil-list.plist diskutil list -plist
cap diskutil-apfs-list.plist diskutil apfs list -plist
cap diskutil-info-disk0.plist diskutil info -plist disk0
cap bputil-h.txt bputil -h
cap kmutil-configure-boot-help.txt kmutil help configure-boot
nvram -p 2>/dev/null | grep -E '^(ob-|boot-volume)' > "$out/nvram-p.txt"; note "$out/nvram-p.txt"
cap ioreg-chosen.txt ioreg -p IODeviceTree -l -n chosen
ioreg -r -c IONVMeController -l 2>/dev/null | grep -Ei 'NGUID|EUI64|"Model Number"|"Serial' | sed 's/"Serial Number" = .*/"Serial Number" = <redacted>/' > "$out/ioreg-nvme.txt"; note "$out/ioreg-nvme.txt"

# volume groups from the APFS plist
vgids=$(grep -A1 '<key>APFSVolumeGroupID</key>' "$out/diskutil-apfs-list.plist" 2>/dev/null \
    | sed -n 's|.*<string>\(.*\)</string>.*|\1|p' | sort -u)
: > "$out/preboot-fw-paths.txt"; : > "$out/installed-object.txt"; : > "$out/sfr-version.txt"
note "$out/preboot-fw-paths.txt"; note "$out/installed-object.txt"; note "$out/sfr-version.txt"
for v in $vgids; do
    cap "bputil-d-$v.txt" bputil -d -v "$v"
    for f in "$PB/$v"/restore/SystemVersion.plist "$PB/$v"/boot/*/System/Library/CoreServices/SystemVersion.plist; do
        [ -r "$f" ] || continue
        copy "$f" "$out/group-$v-SystemVersion.plist" && break
    done
    for f in "$PB/$v"/restore/SystemVersion.plist; do
        [ -r "$f" ] && { echo "== $v $f"; while IFS= read -r l || [ -n "$l" ]; do printf '%s\n' "$l"; done < "$f"; } >> "$out/sfr-version.txt"
    done
    for f in "$PB/$v"/boot/*/System/Library/Caches/com.apple.kernelcaches/kernelcache.custom*; do
        [ -f "$f" ] || continue
        printf '%s  %s\n' "$(md5 -q "$f")" "$f" >> "$out/installed-object.txt"
    done
    for d in "$PB/$v/restore" "$PB/$v/boot"; do
        [ -d "$d" ] || continue
        ls -lnR "$d" 2>/dev/null | grep -Ei 'Multitouch|Centauri|^/|^$' >> "$out/preboot-fw-paths.txt"
    done
done
if [ -d "$ISC" ]; then
    ls -lnR "$ISC" 2>/dev/null | grep -Ei 'Multitouch|Centauri|^/|^$' >> "$out/preboot-fw-paths.txt"
fi

echo "capture manifest (all inside $out):"
for f in $written; do
    if [ -e "$f" ]; then ls -ln "$f"; fi
done
echo "capture done; nothing outside $out was written"

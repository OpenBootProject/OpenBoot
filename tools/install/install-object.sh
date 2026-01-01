#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Install a boot object as the custom object of the m1n1boot volume group. Run in the 1TR terminal of that group:
#   sh install-object.sh <object> <sha256 of the object>
# Checks, in order: 1TR and paired, volume mounted, sha256 argument (64 hex) and object, sha256; then waits for Enter, runs kmutil, prints the coih line.
# No bputil -n/-c (the policy is already permissive), no reboot. OB_DRYRUN=1 prints the kmutil line and does not run it;
# OB_VOLUME replaces /Volumes/m1n1boot (tests only). OB_VGID is the volume-group UUID of the m1n1boot group (`bputil -d -v` shows it);
# there is no default: set OB_VGID (OB_VGID=<uuid> sh install-object.sh ...).
set -u
PATH=$PATH:/usr/bin:/bin:/usr/sbin:/sbin
export PATH
VGID=${OB_VGID:-}
VOL=${OB_VOLUME:-/Volumes/m1n1boot}

[ $# -eq 2 ] || { echo "usage: sh install-object.sh <object> <sha256>" >&2; exit 64; }
[ -n "$VGID" ] || { echo "REFUSED: set OB_VGID to the volume-group UUID of the m1n1boot group" >&2; exit 64; }
obj=$1
want=$2

pol=$(bputil -d -v "$VGID" 2>&1)
echo "$pol" | grep Paired | grep -vq 'Not Paired' && echo "$pol" | grep -q 'one true recoveryOS' || {
    echo "REFUSED: not 1TR or not paired"; exit 2; }
[ -d "$VOL" ] || { echo "REFUSED: m1n1boot is not mounted"; exit 2; }
# the checksum argument: 32 hex digits = md5 (recoveryOS has /sbin/md5), 64 = sha256; the object a readable file
case $want in *[!0-9a-fA-F]*) want= ;; esac
want=$(echo "$want" | tr 'A-F' 'a-f')
[ ${#want} -eq 32 ] || [ ${#want} -eq 64 ] || { echo "REFUSED: checksum argument is not 32 (md5) or 64 (sha256) hex digits"; exit 3; }
[ -f "$obj" ] && [ -r "$obj" ] || { echo "REFUSED: object is missing or unreadable"; exit 3; }
got=
if [ ${#want} -eq 32 ]; then
    got=$(md5 -q "$obj" 2>/dev/null)
else
    command -v shasum >/dev/null 2>&1 && got=$(shasum -a 256 "$obj" 2>/dev/null | awk '{print $1}')
    [ -n "$got" ] || { command -v openssl >/dev/null 2>&1 && got=$(openssl dgst -sha256 -r "$obj" 2>/dev/null | awk '{print $1}'); }
fi
got=$(echo "$got" | tr 'A-F' 'a-f')
[ "$got" = "$want" ] || { echo "REFUSED: checksum (computed: '${got:-no tool}', expected: $want)"; exit 3; }

line="kmutil configure-boot -c \"$obj\" --raw --entry-point 2048 --lowest-virtual-address 0 -v $VOL"
echo "About to run, press Enter to go on or Ctrl-C to stop:"
echo "$line"
read -r _ || { echo "REFUSED: no Enter"; exit 4; }
if [ -n "${OB_DRYRUN:-}" ]; then
    echo "OB_DRYRUN=1, not run: $line"
else
    kmutil configure-boot -c "$obj" --raw --entry-point 2048 --lowest-virtual-address 0 -v "$VOL" || exit $?
fi
# informational: the install itself succeeded when kmutil did
bputil -d -v "$VGID" 2>&1 | grep coih || echo "no coih line in bputil -d (the install itself succeeded, check bputil -d by hand)"
exit 0

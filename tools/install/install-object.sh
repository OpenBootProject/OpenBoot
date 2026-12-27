#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Install a boot object as the custom object of the m1n1boot volume group. Run in the 1TR terminal of that group:
#   sh install-object.sh <object> <sha256 of the object>
# Checks, in order: 1TR and paired, volume mounted, sha256 argument (64 hex) and object, sha256, no lab image; then waits for Enter, runs kmutil, prints the coih line.
# No bputil -n/-c (the policy is already permissive), no reboot. OB_DRYRUN=1 prints the kmutil line and does not run it;
# The volume-group UUID is read from the install slot of the object (OBSLOT01 at the package offset + 0x4000, the vgid field; the slot is filled by the installer
# from the very group this object is for); OB_VGID=<uuid> overrides it and must then equal the slot's when the object has one. The volume is the one of that group
# (`diskutil info -plist` APFSVolumeGroupID) that holds the system: nothing about the machine is named in this script. OB_VOLUME overrides the volume (tests only).
set -u
PATH=$PATH:/usr/bin:/bin:/usr/sbin:/sbin
export PATH
OB_SLOT_OFF=41664512                   # OBFDPKG1 header at 41648128 (layout 3), the install slot 0x4000 behind it
VGID=${OB_VGID:-}
VOL=${OB_VOLUME:-}

[ $# -eq 2 ] || { echo "usage: sh install-object.sh <object> <sha256>" >&2; exit 64; }
obj=$1
want=$2

# the vgid of the slot of <object> as an upper-case UUID text (the slot keeps the GUID in the mixed-endian order of the GPT); empty when the object has no filled slot
slot_vgid() {
    [ -f "$1" ] && [ "$(dd if="$1" bs=1 skip=$OB_SLOT_OFF count=8 2>/dev/null)" = OBSLOT01 ] || return 0
    h=$(dd if="$1" bs=1 skip=$((OB_SLOT_OFF + 36)) count=16 2>/dev/null | od -An -tx1 | tr -d ' \n' | tr 'a-f' 'A-F')
    [ ${#h} -eq 32 ] || return 0
    a=$(echo "$h" | cut -c1-8); b=$(echo "$h" | cut -c9-12); c=$(echo "$h" | cut -c13-16)
    rev4=$(echo "$a" | cut -c7-8)$(echo "$a" | cut -c5-6)$(echo "$a" | cut -c3-4)$(echo "$a" | cut -c1-2)
    rev2b=$(echo "$b" | cut -c3-4)$(echo "$b" | cut -c1-2)
    rev2c=$(echo "$c" | cut -c3-4)$(echo "$c" | cut -c1-2)
    echo "$rev4-$rev2b-$rev2c-$(echo "$h" | cut -c17-20)-$(echo "$h" | cut -c21-32)"
}
sv=$(slot_vgid "$obj")
if [ -n "$sv" ]; then
    if [ -n "$VGID" ] && [ "$(echo "$VGID" | tr 'a-f' 'A-F')" != "$sv" ]; then echo "REFUSED: OB_VGID is not the volume group this object's install slot belongs to ($sv)" >&2; exit 64; fi
    VGID=$sv
fi
[ -n "$VGID" ] || { echo "REFUSED: the object has no filled install slot to read the volume group from: set OB_VGID=<uuid> (bputil -d -v shows it)" >&2; exit 64; }

pol=$(bputil -d -v "$VGID" 2>&1)
# pairing (measured on Mac17,8, C1): bputil -j has properly_paired; the text line "OS Pairing Status : Not Paired" is printed for every
# group, so it is no evidence. JSON first; without the key the text "Pairing Integrity : Valid" (older text form: a Paired line).
pp=$(bputil -j -d -v "$VGID" 2>/dev/null </dev/null | tr '\n' ' ' | sed -n 's/.*"properly_paired"[[:space:]]*:[[:space:]]*\(true\|false\).*/\1/p')
if [ -n "$pp" ]; then [ "$pp" = true ] && pair_ok=1 || pair_ok=0
elif echo "$pol" | grep -Eq '^Pairing Integrity[[:space:]]*:[[:space:]]*Valid' || { echo "$pol" | grep Paired | grep -vq 'Not Paired'; }; then pair_ok=1
else pair_ok=0; fi
[ "$pair_ok" = 1 ] && echo "$pol" | grep -q 'one true recoveryOS' || {
    echo "REFUSED: not 1TR or not paired"; exit 2; }
if [ -z "$VOL" ]; then # the mounted volume of the group that holds the system
    n=0
    for d in /Volumes/*; do
        [ -d "$d/System/Library" ] || continue
        diskutil info -plist "$d" 2>/dev/null | tr -d '\n\t' | grep -qi "<key>APFSVolumeGroupID</key><string>$VGID</string>" || continue
        VOL=$d; n=$((n + 1))
    done
    [ $n -eq 1 ] || { VOL=; [ $n -eq 0 ] || { echo "REFUSED: $n mounted system volumes of group $VGID"; exit 2; }; }
fi
[ -n "$VOL" ] && [ -d "$VOL" ] || { echo "REFUSED: the volume of group $VGID is not mounted"; exit 2; }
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
# A lab image (marker `ob-lab-image: 1`, openboot/src/el2_smctelem.c) is for one boot over the cable: installed, it would ask Windows' GPU driver for its lab mode at every boot. Counted, not
# just looked for, and the banner that every OpenBoot image has first: a file or a grep that gives no number proves nothing, and then nothing is installed. The old proxy stage of
# rollback-proxy.sh (5046272 bytes, no OpenBoot object has that size) has no banner; the marker is looked for in it as well.
cnt() { LC_ALL=C grep -acF "$1" "$obj" 2>/dev/null; }
size=$(wc -c < "$obj") || size=0
if [ "$((size + 0))" -ne 5046272 ]; then
    case $(cnt 'nvme: build ') in '' | 0 | *[!0-9]*) echo "REFUSED: this object cannot be checked for the lab marker (the text of an OpenBoot image is not found in it)"; exit 3 ;; esac
fi
[ "$(cnt 'ob-lab-image: 1')" = 0 ] || { echo "REFUSED: this is a lab image (ob-lab-image: 1): never to be installed"; exit 3; }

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

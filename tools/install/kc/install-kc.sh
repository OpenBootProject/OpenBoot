#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# 1TR terminal of the OpenBoot volume group:  sh install-kc.sh <object> <md5 or sha256>
# 32 hex = md5 (checked with `md5 -q`, the only tool recoveryOS has), 64 hex = sha256 (needs shasum or openssl).
# KC form (no --raw, no --entry-point). Checks: 1TR+paired, volume mounted, checksum arg, object, size, checksum, no lab image; Enter; kmutil; coih line.
# No bputil -n/-c, no reboot. OB_DRYRUN=1 prints the kmutil line only; OB_VOLUME and OB_VGID override the generated volume path and volume-group UUID.
set -u
PATH=$PATH:/usr/bin:/bin:/usr/sbin:/sbin
export PATH
VGID=${OB_VGID:-@OB_VGID@}
VOL=${OB_VOLUME:-@OB_VOLUME@}
case "$VGID$VOL" in *@*) echo "REFUSED: kit not generated (VGID/volume unset)"; exit 2 ;; esac
[ $# -eq 2 ] || { echo "usage: sh install-kc.sh <object> <md5|sha256>" >&2; exit 64; }
obj=$1
want=$2
pol=$(bputil -d -v "$VGID" 2>&1)
# pairing (measured on Mac17,8, C1): bputil -j has properly_paired; the text line "OS Pairing Status : Not Paired" is printed for every
# group, so it is no evidence. JSON first; without the key the text "Pairing Integrity : Valid" (older text form: a Paired line).
pp=$(bputil -j -d -v "$VGID" 2>/dev/null </dev/null | tr '\n' ' ' | sed -n 's/.*"properly_paired"[[:space:]]*:[[:space:]]*\(true\|false\).*/\1/p')
if [ -n "$pp" ]; then [ "$pp" = true ] && pair_ok=1 || pair_ok=0
elif echo "$pol" | grep -Eq '^Pairing Integrity[[:space:]]*:[[:space:]]*Valid' || { echo "$pol" | grep Paired | grep -vq 'Not Paired'; }; then pair_ok=1
else pair_ok=0; fi
[ "$pair_ok" = 1 ] && echo "$pol" | grep -q 'one true recoveryOS' || {
    echo "REFUSED: not 1TR or not paired"; exit 2; }
[ -d "$VOL" ] || { echo "REFUSED: $VOL is not mounted"; exit 2; }
case $want in *[!0-9a-fA-F]*) want= ;; esac
want=$(echo "$want" | tr 'A-F' 'a-f')
[ ${#want} -eq 32 ] || [ ${#want} -eq 64 ] || { echo "REFUSED: checksum argument is not 32 (md5) or 64 (sha256) hex digits"; exit 3; }
[ -f "$obj" ] && [ -r "$obj" ] || { echo "REFUSED: object is missing or unreadable"; exit 3; }
size=$(wc -c < "$obj" | tr -d ' ')
[ "$size" = 50331648 ] || { echo "REFUSED: size $size is not 50331648"; exit 3; }
got=
if [ ${#want} -eq 32 ]; then
    if command -v md5 >/dev/null 2>&1; then got=$(md5 -q "$obj" 2>/dev/null)
    elif command -v md5sum >/dev/null 2>&1; then got=$(md5sum "$obj" 2>/dev/null | awk '{print $1}'); fi
else
    command -v shasum >/dev/null 2>&1 && got=$(shasum -a 256 "$obj" 2>/dev/null | awk '{print $1}')
    [ -n "$got" ] || { command -v openssl >/dev/null 2>&1 && got=$(openssl dgst -sha256 -r "$obj" 2>/dev/null | awk '{print $1}'); }
fi
got=$(echo "$got" | tr 'A-F' 'a-f')
[ "$got" = "$want" ] || { echo "REFUSED: checksum (computed: '${got:-no tool}', expected: $want)"; exit 3; }
echo "checksum OK: $got"
# A lab image (marker `ob-lab-image: 1`, openboot/src/el2_smctelem.c) is for one boot over the cable: installed, it would ask Windows' GPU driver for its lab mode at every boot. Counted, not
# just looked for, and the banner that every OpenBoot image has first: a file or a grep that gives no number proves nothing, and then nothing is installed.
cnt() { LC_ALL=C grep -acF "$1" "$obj" 2>/dev/null; }
case $(cnt 'nvme: build ') in '' | 0 | *[!0-9]*) echo "REFUSED: this object cannot be checked for the lab marker (the text of an OpenBoot image is not found in it)"; exit 3 ;; esac
[ "$(cnt 'ob-lab-image: 1')" = 0 ] || { echo "REFUSED: this is a lab image (ob-lab-image: 1): never to be installed"; exit 3; }
echo "About to run, press Enter to go on or Ctrl-C to stop:"
echo "kmutil configure-boot -c \"$obj\" -v $VOL"
read -r _ || { echo "REFUSED: no Enter"; exit 4; }
if [ -n "${OB_DRYRUN:-}" ]; then
    echo "OB_DRYRUN=1, not run"
else
    kmutil configure-boot -c "$obj" -v "$VOL" || exit $?
fi
bputil -d -v "$VGID" 2>&1 | grep coih || echo "no coih line in bputil -d (kmutil itself succeeded, check by hand)"
exit 0

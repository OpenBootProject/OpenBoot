#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The install kit (tools/install): install-object.sh and rollback-proxy.sh with stub bputil/kmutil/shasum and OB_DRYRUN=1,
# extract-fuos.py on synthetic IM4P files, mk-install-media.sh with a stub obpack. Nothing here touches a boot volume.
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
kit=$here/../../tools/install
tmp=$(mktemp -d); trap 'rm -rf "$tmp"' EXIT
fail() { echo "test_install_scripts: FAIL $*"; exit 1; }
PROXY_SIZE=5046272

# stubs: bputil prints $BPUTIL_FILE; kmutil leaves a marker; shasum is sha256sum in shasum's format
mkdir -p "$tmp/bin" "$tmp/vol"
printf '#!/bin/sh\necho "bputil $*" >> "$BPUTIL_LOG"\ncat "$BPUTIL_FILE"\n' > "$tmp/bin/bputil"
printf '#!/bin/sh\necho called > "%s/kmutil.called"\n' "$tmp" > "$tmp/bin/kmutil"
printf '#!/bin/sh\nshift 2\nsha256sum "$@"\n' > "$tmp/bin/shasum"
chmod +x "$tmp/bin/"*
printf 'OS Pairing Status : Paired\nBoot Environment : one true recoveryOS (1TR)\ncoih: 9850DE89\n' > "$tmp/bp_good"
printf 'OS Pairing Status : Paired\nBoot Environment : recoveryOS\n' > "$tmp/bp_notr"
printf 'OS Pairing Status : Not Paired\nBoot Environment : one true recoveryOS (1TR)\n' > "$tmp/bp_unpaired"
export BPUTIL_LOG=$tmp/bputil.log OB_DRYRUN=1 OB_VOLUME="$tmp/vol" PATH="$tmp/bin:$PATH" OB_VGID=2F000001-0000-4000-8000-AF000000001C

BANNER='nvme: build NO_WRITE=1\0'   # every OpenBoot image has it: the scripts look for it before they believe that there is no lab marker
{ head -c 1024 /dev/urandom; printf "$BANNER"; } > "$tmp/obj.bin"
sum=$(sha256sum "$tmp/obj.bin" | cut -d' ' -f1)
line="kmutil configure-boot -c \"$tmp/obj.bin\" --raw --entry-point 2048 --lowest-virtual-address 0 -v $tmp/vol"

# not 1TR
BPUTIL_FILE=$tmp/bp_notr sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < /dev/null > "$tmp/out" 2>&1; st=$?
[ $st -eq 2 ] && grep -qx 'REFUSED: not 1TR or not paired' "$tmp/out" || fail "not 1TR: status $st"
# "Not Paired" is not paired
BPUTIL_FILE=$tmp/bp_unpaired sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < /dev/null > "$tmp/out" 2>&1; st=$?
[ $st -eq 2 ] && grep -qx 'REFUSED: not 1TR or not paired' "$tmp/out" || fail "not paired: status $st"
# volume missing
BPUTIL_FILE=$tmp/bp_good OB_VOLUME="$tmp/none" sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < /dev/null > "$tmp/out" 2>&1; st=$?
[ $st -eq 2 ] && grep -q '^REFUSED: the volume of group .* is not mounted' "$tmp/out" || fail "no volume: status $st"
# wrong sha
zeros=0000000000000000000000000000000000000000000000000000000000000000
BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/obj.bin" $zeros < /dev/null > "$tmp/out" 2>&1; st=$?
[ $st -eq 3 ] && grep -q '^REFUSED: checksum (computed' "$tmp/out" || fail "wrong sha: status $st"
# empty, short, non-hex and over-long sha arguments are refused before any kmutil line, with a real object and with a missing one
for badsum in "" 0000 "${sum%?}g" "${sum}0"; do
    for o in "$tmp/obj.bin" "$tmp/nonexistent.bin"; do
        echo > "$tmp/enter"
        BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$o" "$badsum" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
        [ $st -eq 3 ] && grep -q '^REFUSED: checksum argument' "$tmp/out" && ! grep -q kmutil "$tmp/out" || fail "bad sha '$badsum' for $o: status $st: $(cat "$tmp/out")"
    done
done
# a missing object or a directory with a good-looking sha is refused before any kmutil line
for o in "$tmp/nonexistent.bin" "$tmp"; do
    BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$o" "$sum" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
    [ $st -eq 3 ] && grep -qx 'REFUSED: object is missing or unreadable' "$tmp/out" && ! grep -q kmutil "$tmp/out" || fail "object $o: status $st: $(cat "$tmp/out")"
done
# uppercase hex of the right sum is the same sum
BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/obj.bin" "$(echo "$sum" | tr a-f A-F)" < "$tmp/enter" > "$tmp/out" 2>&1 || fail "uppercase sha refused"
# a successful install does not fail because bputil printed no coih line, and says so
printf 'OS Pairing Status : Paired\nBoot Environment : one true recoveryOS (1TR)\n' > "$tmp/bp_nocoih"
BPUTIL_FILE=$tmp/bp_nocoih sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 0 ] && grep -q 'no coih line' "$tmp/out" || fail "no coih line: status $st: $(cat "$tmp/out")"
# the volume group comes from the object's install slot; OB_VGID may only repeat it; a volume is found by its group
SLOT_OFF=41664512
mkslotobj() { # file vgid-bytes-hex: an object whose layout-3 slot holds OBSLOT01 and that vgid (mixed-endian, as the GPT keeps it)
    head -c $((SLOT_OFF + 4096)) /dev/zero > "$1"; printf "$BANNER" | dd of="$1" bs=1 seek=5000 conv=notrunc 2>/dev/null
    printf 'OBSLOT01' | dd of="$1" bs=1 seek=$SLOT_OFF conv=notrunc 2>/dev/null
    printf "$(echo "$2" | sed 's/../\\x&/g')" | dd of="$1" bs=1 seek=$((SLOT_OFF + 36)) conv=notrunc 2>/dev/null
}
mkslotobj "$tmp/slot.bin" 785a5a5a5a5a5a4a9a5a5a5a5a5a5a5a   # the group 5A5A5A78-5A5A-4A5A-9A5A-5A5A5A5A5A5A
ssum=$(sha256sum "$tmp/slot.bin" | cut -d' ' -f1)
: > "$BPUTIL_LOG"
( unset OB_VGID; BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/slot.bin" "$ssum" < "$tmp/enter" > "$tmp/out" 2>&1 ) || fail "slot object: $(cat "$tmp/out")"
grep -q 'bputil -d -v 5A5A5A78-5A5A-4A5A-9A5A-5A5A5A5A5A5A' "$BPUTIL_LOG" || fail "the vgid was not read from the slot: $(cat "$BPUTIL_LOG")"
( OB_VGID=11111111-2222-3333-4444-555555555555 BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/slot.bin" "$ssum" < "$tmp/enter" > "$tmp/out" 2>&1 ); st=$?
[ $st -eq 64 ] && grep -q "REFUSED: OB_VGID is not the volume group" "$tmp/out" || fail "OB_VGID against the slot: status $st"
( unset OB_VGID; BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < "$tmp/enter" > "$tmp/out" 2>&1 ); st=$?
[ $st -eq 64 ] && grep -q "no filled install slot" "$tmp/out" || fail "no slot, no OB_VGID: status $st"
# the volume of the group: stub diskutil lists the group id of each mounted system volume (a /Volumes directory is the test's own)
mkdir -p "$tmp/Volumes/A/System/Library" "$tmp/Volumes/B/System/Library"
printf '#!/bin/sh\nvol=$3\ncase "$vol" in */A) echo "<dict><key>APFSVolumeGroupID</key><string>5A5A5A78-5A5A-4A5A-9A5A-5A5A5A5A5A5A</string></dict>" ;; *) echo "<dict><key>APFSVolumeGroupID</key><string>OTHER</string></dict>" ;; esac\n' > "$tmp/bin/diskutil"; chmod +x "$tmp/bin/diskutil"
sed "s|/Volumes/\*|$tmp/Volumes/*|" "$kit/install-object.sh" > "$tmp/io-vol.sh"
( unset OB_VGID OB_VOLUME; BPUTIL_FILE=$tmp/bp_good sh "$tmp/io-vol.sh" "$tmp/slot.bin" "$ssum" < "$tmp/enter" > "$tmp/out" 2>&1 ) || fail "volume by group: $(cat "$tmp/out")"
grep -q "kmutil configure-boot .* -v $tmp/Volumes/A\$" "$tmp/out" || fail "the volume of the group was not chosen: $(cat "$tmp/out")"
rm -rf "$tmp/Volumes/A"
( unset OB_VGID OB_VOLUME; BPUTIL_FILE=$tmp/bp_good sh "$tmp/io-vol.sh" "$tmp/slot.bin" "$ssum" < "$tmp/enter" > "$tmp/out" 2>&1 ); st=$?
[ $st -eq 2 ] && grep -q "is not mounted" "$tmp/out" || fail "no volume of the group mounted: status $st"
# all good: the line is printed, Enter is awaited, kmutil is not run, the coih line follows
echo > "$tmp/enter"
BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 0 ] || fail "good run: status $st"
grep -qxF "$line" "$tmp/out" || fail "kmutil line missing or different"
grep -q 'coih: 9850DE89' "$tmp/out" || fail "no coih line"
[ ! -e "$tmp/kmutil.called" ] || fail "kmutil ran under OB_DRYRUN=1"
# no Enter, no kmutil
BPUTIL_FILE=$tmp/bp_good sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < /dev/null > "$tmp/out" 2>&1; st=$?
[ $st -ne 0 ] && ! grep -q 'coih' "$tmp/out" || fail "no Enter still went on (status $st)"
# without OB_DRYRUN kmutil runs
BPUTIL_FILE=$tmp/bp_good OB_DRYRUN= sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < "$tmp/enter" > "$tmp/out" 2>&1 || fail "real run failed"
[ -e "$tmp/kmutil.called" ] || fail "kmutil did not run without OB_DRYRUN"
rm -f "$tmp/kmutil.called"

# rollback: object and sha from the directory of the script
mkdir "$tmp/media"; cp "$kit/install-object.sh" "$kit/rollback-proxy.sh" "$tmp/media/"
head -c $PROXY_SIZE /dev/urandom > "$tmp/media/proxy-e9e9637.bin"
(cd "$tmp/media" && sha256sum proxy-e9e9637.bin > SHA256SUMS)
BPUTIL_FILE=$tmp/bp_good sh "$tmp/media/rollback-proxy.sh" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 0 ] || fail "rollback: status $st"
grep -qxF "kmutil configure-boot -c \"$tmp/media/proxy-e9e9637.bin\" --raw --entry-point 2048 --lowest-virtual-address 0 -v $tmp/vol" "$tmp/out" || fail "rollback line"
[ ! -e "$tmp/kmutil.called" ] || fail "rollback ran kmutil under OB_DRYRUN=1"
# rollback re-checks the size: a SHA256SUMS that names a 5 MB-minus-one object matches its sha but is refused
head -c $((PROXY_SIZE - 1)) /dev/urandom > "$tmp/media/proxy-e9e9637.bin"
(cd "$tmp/media" && sha256sum proxy-e9e9637.bin > SHA256SUMS)
BPUTIL_FILE=$tmp/bp_good sh "$tmp/media/rollback-proxy.sh" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 3 ] && grep -q '^REFUSED: size' "$tmp/out" && ! grep -q kmutil "$tmp/out" || fail "rollback accepted a wrong size: status $st"
rm "$tmp/media/proxy-e9e9637.bin"
BPUTIL_FILE=$tmp/bp_good sh "$tmp/media/rollback-proxy.sh" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 3 ] && ! grep -q kmutil "$tmp/out" || fail "rollback accepted a missing object: status $st"
head -c $PROXY_SIZE /dev/urandom > "$tmp/media/proxy-e9e9637.bin"

# The 1TR and macOS host are not GNU: BSD wc -c pads its number with spaces, an old BSD mktemp needs a template, and macOS has shasum but no
# sha256sum. $bsd is a PATH with every tool of this host except sha*sum, plus stubs that behave the BSD way (wc, mktemp, shasum on hashlib).
bsd=$tmp/bsd; mkdir -p "$bsd"
for d in /usr/bin /bin; do for f in "$d"/*; do
    n=${f##*/}
    case $n in sha*sum | wc | mktemp | shasum | b2sum | md5sum) continue ;; esac
    [ -e "$bsd/$n" ] || ln -s "$f" "$bsd/$n" 2> /dev/null
done; done
printf '#!/bin/sh\n# BSD wc -c: the count right-aligned in a field of 8, the name after it\nif [ "$1" != -c ]; then exec /usr/bin/wc "$@"; fi\nshift\nif [ $# -eq 0 ]; then n=$(/usr/bin/wc -c); printf "%%8d\\n" $n; else for f; do n=$(/usr/bin/wc -c < "$f") || exit 1; printf "%%8d %%s\\n" $n "$f"; done; fi\n' > "$bsd/wc"
printf '#!/bin/sh\n# an old BSD mktemp: a template is required\nfor a; do case $a in -*) ;; *) exec /usr/bin/mktemp "$@" ;; esac; done\necho "usage: mktemp [-d] [-q] [-t prefix] [-u] template" >&2; exit 1\n' > "$bsd/mktemp"
cat > "$bsd/shasum" <<'STUB'
#!/bin/sh
shift 2
exec python3 -I -c 'import hashlib,sys
for f in sys.argv[1:]: print(hashlib.sha256(open(f, "rb").read()).hexdigest() + "  " + f)' "$@"
STUB
chmod +x "$bsd/wc" "$bsd/mktemp" "$bsd/shasum"
[ "$(wc -c < "$tmp/obj.bin" | head -c 1)" != " " ] # the host's own wc is not padded: the stub is what pads
[ "$("$bsd/wc" -c < "$tmp/obj.bin" | head -c 1)" = " " ] || fail "the BSD wc stub does not pad"
[ -z "$(PATH=$bsd command -v sha256sum)" ] || fail "sha256sum is still on the BSD PATH"
bsdrun() { env PATH="$bsd:$tmp/bin" BPUTIL_FILE="$tmp/bp_good" OB_DRYRUN=1 OB_VOLUME="$tmp/vol" "$@"; }
# rollback with a padded wc and no sha256sum: the right object is accepted, a wrong size is still refused
head -c $PROXY_SIZE /dev/urandom > "$tmp/media/proxy-e9e9637.bin"
(cd "$tmp/media" && sha256sum proxy-e9e9637.bin > SHA256SUMS)
bsdrun sh "$tmp/media/rollback-proxy.sh" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 0 ] && grep -q '^kmutil configure-boot' "$tmp/out" || fail "rollback with a padded wc -c: status $st: $(cat "$tmp/out")"
head -c $((PROXY_SIZE + 1)) /dev/urandom > "$tmp/media/proxy-e9e9637.bin"
(cd "$tmp/media" && sha256sum proxy-e9e9637.bin > SHA256SUMS)
bsdrun sh "$tmp/media/rollback-proxy.sh" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 3 ] && grep -q '^REFUSED: size' "$tmp/out" || fail "rollback with a padded wc -c took a wrong size: status $st"
head -c $PROXY_SIZE /dev/urandom > "$tmp/media/proxy-e9e9637.bin"
(cd "$tmp/media" && sha256sum proxy-e9e9637.bin > SHA256SUMS)
# install-object with shasum only
bsdrun sh "$kit/install-object.sh" "$tmp/obj.bin" "$sum" < "$tmp/enter" > "$tmp/out" 2>&1 || fail "install-object with shasum only: $(cat "$tmp/out")"
printf 'import sys\nopen("%s/verified", "w").write(sys.argv[-1] if sys.argv[1] == "verify" else "")\n' "$tmp" > "$tmp/obpack.py"
{ head -c 2048 /dev/urandom; printf "$BANNER"; } > "$tmp/full.bin"
# a lab image (ob-lab-image: 1) and a file that cannot be checked: neither is installed nor put on a medium, although every checksum is right
{ cat "$tmp/full.bin"; printf 'ob-lab-image: 1\0'; } > "$tmp/lab.bin"; head -c 2048 /dev/zero > "$tmp/blind.bin"
for x in "lab:is a lab image" "blind:cannot be checked"; do
    o=$tmp/${x%%:*}.bin
    BPUTIL_FILE=$tmp/bp_good OB_DRYRUN= sh "$kit/install-object.sh" "$o" "$(sha256sum "$o" | cut -d' ' -f1)" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
    [ $st -eq 3 ] && grep -q "^REFUSED: .*${x#*:}" "$tmp/out" && ! grep -q kmutil "$tmp/out" && [ ! -e "$tmp/kmutil.called" ] || fail "install-object took $o: status $st: $(cat "$tmp/out")"
    rm -rf "$tmp/out_x"; head -c $PROXY_SIZE /dev/urandom > "$tmp/px.bin"
    OBPACK="$tmp/obpack.py" sh "$kit/mk-install-media.sh" "$o" "$tmp/px.bin" "$tmp/out_x" > "$tmp/out" 2>&1; st=$?
    [ $st -ne 0 ] && grep -q "${x#*:}" "$tmp/out" && [ ! -e "$tmp/out_x/obinstall" ] || fail "mk-install-media took $o: status $st: $(cat "$tmp/out")"
done
# the old proxy stage has no such banner: known by its size it is let through, a marker is refused in it too
{ head -c $((PROXY_SIZE - 16)) /dev/urandom; printf 'ob-lab-image: 1\0'; } > "$tmp/px.bin"
BPUTIL_FILE=$tmp/bp_good OB_DRYRUN= sh "$kit/install-object.sh" "$tmp/px.bin" "$(sha256sum "$tmp/px.bin" | cut -d' ' -f1)" < "$tmp/enter" > "$tmp/out" 2>&1; st=$?
[ $st -eq 3 ] && grep -q "is a lab image" "$tmp/out" && [ ! -e "$tmp/kmutil.called" ] || fail "a marker in a file of the proxy's size: status $st: $(cat "$tmp/out")"
# mk-install-media with a padded wc, an mktemp that needs a template and shasum only: the media verify with shasum -c
rm -rf "$tmp/out_bsd"
bsdrun env OBPACK="$tmp/obpack.py" sh "$kit/mk-install-media.sh" "$tmp/full.bin" "$tmp/media/proxy-e9e9637.bin" "$tmp/out_bsd" > "$tmp/out" 2>&1 || fail "mkmedia on a BSD-like host: $(cat "$tmp/out")"
[ -s "$tmp/out_bsd/obinstall/SHA256SUMS" ] || fail "mkmedia on a BSD-like host wrote no SHA256SUMS"
(cd "$tmp/out_bsd/obinstall" && sha256sum -c SHA256SUMS > /dev/null) || fail "mkmedia SHA256SUMS written with shasum does not verify"
grep -q 'rollback-proxy.sh$' "$tmp/out_bsd/obinstall/SHA256SUMS" || fail "mkmedia SHA256SUMS misses a file"

# extract-fuos.py: payload out, size enforced, type enforced
mkim4p() { python3 -I - "$@" <<'PY'
import sys
t, n, out = sys.argv[1], int(sys.argv[2]), sys.argv[3]
def tl(tag, b):
    l = len(b)
    return bytes([tag]) + (bytes([l]) if l < 128 else bytes([0x80 | 3]) + l.to_bytes(3, "big")) + b
body = tl(0x16, b"IM4P") + tl(0x16, t.encode()) + tl(0x16, b"x") + tl(0x04, bytes(i & 255 for i in range(n)))
open(out, "wb").write(tl(0x30, body))
PY
}
mkim4p fuos $PROXY_SIZE "$tmp/good.im4p"; mkim4p krnl $PROXY_SIZE "$tmp/krnl.im4p"; mkim4p fuos 4096 "$tmp/short.im4p"
python3 -I "$kit/extract-fuos.py" "$tmp/good.im4p" -o "$tmp/p.bin" > "$tmp/out" 2>&1 || fail "extract good: $(cat "$tmp/out")"
[ "$(stat -c %s "$tmp/p.bin")" -eq $PROXY_SIZE ] || fail "extracted size"
grep -q "$(sha256sum "$tmp/p.bin" | cut -d' ' -f1)" "$tmp/out" && grep -q "$(sha256sum "$tmp/good.im4p" | cut -d' ' -f1)" "$tmp/out" || fail "extract does not print both sha256"
for bad in krnl short; do
    python3 -I "$kit/extract-fuos.py" "$tmp/$bad.im4p" -o "$tmp/$bad.bin" > /dev/null 2>&1 && fail "extract accepted $bad"
    [ ! -e "$tmp/$bad.bin" ] || fail "extract wrote an output for $bad"
done

# mk-install-media.sh: layout, SHA256SUMS, obpack verify on the full object, size check on the proxy
printf 'import sys\nopen("%s/verified", "w").write(sys.argv[-1] if sys.argv[1] == "verify" else "")\n' "$tmp" > "$tmp/obpack.py"
{ head -c 2048 /dev/urandom; printf "$BANNER"; } > "$tmp/full.bin"
OBPACK=$tmp/obpack.py sh "$kit/mk-install-media.sh" "$tmp/full.bin" "$tmp/media/proxy-e9e9637.bin" "$tmp/out_dir" > "$tmp/out" 2>&1 || fail "mkmedia: $(cat "$tmp/out")"
d=$tmp/out_dir/obinstall
for f in openboot-full.bin proxy-e9e9637.bin install-object.sh rollback-proxy.sh SHA256SUMS; do [ -f "$d/$f" ] || fail "mkmedia: no $f"; done
(cd "$d" && sha256sum -c SHA256SUMS > /dev/null) || fail "mkmedia: SHA256SUMS does not verify"
[ "$(cat "$tmp/verified")" = "$tmp/full.bin" ] || fail "mkmedia did not run obpack verify on the full object"
OBPACK=$tmp/obpack.py sh "$kit/mk-install-media.sh" "$tmp/full.bin" "$tmp/full.bin" "$tmp/out_bad" > /dev/null 2>&1 && fail "mkmedia accepted a proxy of the wrong size"
# a failing obpack verify stops the build and leaves no media
printf 'import sys\nsys.exit(1)\n' > "$tmp/obpack_fail.py"
OBPACK=$tmp/obpack_fail.py sh "$kit/mk-install-media.sh" "$tmp/full.bin" "$tmp/media/proxy-e9e9637.bin" "$tmp/out_failverify" > /dev/null 2>&1 && fail "mkmedia went on after a failing obpack verify"
[ ! -e "$tmp/out_failverify/obinstall/SHA256SUMS" ] && [ ! -e "$tmp/out_failverify/obinstall/openboot-full.bin" ] || fail "mkmedia left media after a failing obpack verify"
# a non-empty target is refused and left as it was; an empty one is fine
mkdir -p "$tmp/out_stale/obinstall"; echo old > "$tmp/out_stale/obinstall/openboot-old.bin"
OBPACK=$tmp/obpack.py sh "$kit/mk-install-media.sh" "$tmp/full.bin" "$tmp/media/proxy-e9e9637.bin" "$tmp/out_stale" > /dev/null 2>&1 && fail "mkmedia reused a non-empty target"
[ "$(ls "$tmp/out_stale/obinstall")" = openboot-old.bin ] || fail "mkmedia touched a non-empty target"
mkdir -p "$tmp/out_empty/obinstall"
OBPACK=$tmp/obpack.py sh "$kit/mk-install-media.sh" "$tmp/full.bin" "$tmp/media/proxy-e9e9637.bin" "$tmp/out_empty" > /dev/null 2>&1 || fail "mkmedia refused an empty target"

# the same with the real tools/obpack.py: the real verify arguments, a good object passes, a bad one stops the build and leaves no media
real=$kit/../obpack.py
if [ -f "$real" ]; then
    python3 -I -c 'import sys; b = bytearray(b"\x5a" * 0x2000000); b[5000:5012] = b"nvme: build "; sys.stdout.buffer.write(b)' > "$tmp/ob.bin"
    head -c 8388608 /dev/zero > "$tmp/fd.fd"
    python3 -I "$real" pack --bin "$tmp/ob.bin" --fd "$tmp/fd.fd" --payload-tag p --fd-tag f -o "$tmp/real_full.bin" > /dev/null || fail "real: pack"
    mkreal() { # <full> <outdir> [env...]
        o=$2; f=$1; shift 2
        env "$@" sh "$kit/mk-install-media.sh" "$f" "$tmp/media/proxy-e9e9637.bin" "$o" > "$tmp/out" 2>&1
    }
    mkreal "$tmp/real_full.bin" "$tmp/r1" || fail "real verify, structure only: $(cat "$tmp/out")"
    [ -f "$tmp/r1/obinstall/SHA256SUMS" ] || fail "real: no media"
    mkreal "$tmp/real_full.bin" "$tmp/r2" OB_BIN="$tmp/ob.bin" OB_FD="$tmp/fd.fd" || fail "real verify with OB_BIN and OB_FD: $(cat "$tmp/out")"
    # a different payload, a different FD, a flipped header byte and a short object each stop the build with no media
    head -c 33554432 /dev/zero > "$tmp/other.bin"
    mkreal "$tmp/real_full.bin" "$tmp/r3" OB_BIN="$tmp/other.bin" && fail "real: another payload accepted"
    head -c 8388608 /dev/zero | tr '\0' '\1' > "$tmp/fd1.fd"
    mkreal "$tmp/real_full.bin" "$tmp/r4" OB_BIN="$tmp/ob.bin" OB_FD="$tmp/fd1.fd" && fail "real: another FD accepted"
    cp "$tmp/real_full.bin" "$tmp/real_bad.bin"; printf '\xa5' | dd of="$tmp/real_bad.bin" bs=1 seek=$((0x2000000 + 40)) conv=notrunc 2> /dev/null
    mkreal "$tmp/real_bad.bin" "$tmp/r5" && fail "real: a flipped header byte accepted"
    head -c $((0x2804000 - 1)) "$tmp/real_full.bin" > "$tmp/real_short.bin"
    mkreal "$tmp/real_short.bin" "$tmp/r6" && fail "real: a short object accepted"
    # an OB_FAIL_TEST image: the packed object is refused by the media build, with the bin given and cut from the object
    python3 -I -c 'import sys; d = bytearray(b"\x5a" * 0x2000000); d[0x1000:0x100d] = b"OBFAILTEST:4:"; d[5000:5012] = b"nvme: build "; sys.stdout.buffer.write(d)' > "$tmp/ft.bin"
    python3 -I "$real" pack --bin "$tmp/ft.bin" --fd "$tmp/fd.fd" --payload-tag p --fd-tag f -o "$tmp/ft_full.bin" > /dev/null || fail "real: pack of a test image"
    mkreal "$tmp/ft_full.bin" "$tmp/r7" && fail "real: an OB_FAIL_TEST object accepted (structure only)"
    mkreal "$tmp/ft_full.bin" "$tmp/r8" OB_BIN="$tmp/ft.bin" OB_FD="$tmp/fd.fd" && fail "real: an OB_FAIL_TEST object accepted (with OB_BIN)"
    grep -q 'OB_FAIL_TEST' "$tmp/out" || fail "real: the refusal does not name OB_FAIL_TEST: $(cat "$tmp/out")"
    for r in r3 r4 r5 r6 r7 r8; do [ ! -e "$tmp/$r/obinstall" ] || fail "real: media left in $r"; done
else
    echo "test_install_scripts: tools/obpack.py not present, real verify not exercised"
fi

echo "test_install_scripts: PASS"

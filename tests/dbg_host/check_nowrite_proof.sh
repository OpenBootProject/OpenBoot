#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# tools/nowrite_proof.sh pairs check_nvme_nowrite.sh on an ELF with the image it was cut into (objcopy cmp) and the compiled-out string in the image,
# and the Makefile leaves no bootable artifact when the check fails. Every case asserts the final line of the tool, or the exit status of the build.
# Usage: check_nowrite_proof.sh   (builds the default image first; the failure-path case removes it, the exit trap rebuilds it)
set -uo pipefail
here=$(cd "$(dirname "$0")" && pwd)
root=$here/../..
export MTFW_NONE=${MTFW_NONE:-1}   # a public tree has no trackpad firmware: build the image without it unless told otherwise
proof=$root/tools/nowrite_proof.sh
bld=$root/openboot/build
elf=$bld/openboot-raw.elf
img=$bld/openboot.bin
tmp=$(mktemp -d)
mk() { make -s --no-print-directory -C "$root/openboot" USE_CLANG=1 "$@"; }
trap 'rm -rf "$tmp"; mk build/openboot.bin >/dev/null 2>&1' EXIT
fail() { echo "check_nowrite_proof: FAIL $1"; exit 1; }
last() { bash "$proof" "$@" 2>/dev/null | tail -n 1; }

mk build/openboot.bin >/dev/null 2>&1 || fail "the default image does not build"
[ -f "$proof" ] || fail "no tools/nowrite_proof.sh"

# proof-ok
got=$(last "$elf" "$img")
[[ $got =~ ^nowrite-proof:\ PASS\ elf=[0-9a-f]{12}\ image=[0-9a-f]{12}$ ]] || fail "proof-ok gives '$got'"

# proof-mismatch: one flipped byte
cp "$img" "$tmp/flip.bin"
printf '\xa5' | dd of="$tmp/flip.bin" bs=1 seek=4096 conv=notrunc 2>/dev/null
cmp -s "$tmp/flip.bin" "$img" && fail "the flipped image equals the original"
[ "$(last "$elf" "$tmp/flip.bin")" = "nowrite-proof: FAIL cmp" ] || fail "proof-mismatch is not 'FAIL cmp'"

# proof-no-string: the elf is the real one, so only the string rule is left to see (cmp is checked first, so the elf is cut again)
cp "$elf" "$tmp/nostr.elf"
sed -i 's/write path compiled out/write path compiled oXX/' "$tmp/nostr.elf"
llvm-objcopy -O binary --strip-debug "$tmp/nostr.elf" "$tmp/nostr.bin"
[ "$(last "$tmp/nostr.elf" "$tmp/nostr.bin")" = "nowrite-proof: FAIL string" ] || fail "proof-no-string is not 'FAIL string'"

# proof-check-fails: an llvm-nm that names a write symbol
printf '#!/bin/sh\necho nvme_write\n' >"$tmp/nm-stub"; chmod +x "$tmp/nm-stub"
[ "$(LLVM_NM=$tmp/nm-stub last "$elf" "$img")" = "nowrite-proof: FAIL check" ] || fail "proof-check-fails is not 'FAIL check'"

# missing-tool: with NVME_GATE=1 a PATH without llvm-nm is a failure, not a skip
mkdir "$tmp/path"
for t in dirname llvm-objdump clang; do ln -s "$(command -v $t)" "$tmp/path/$t"; done
out=$(PATH=$tmp/path NVME_GATE=1 "$(command -v bash)" "$here/check_nvme_nowrite.sh" 2>&1); rc=$?
[ "$rc" != 0 ] && grep -q 'FAIL missing tool llvm-nm' <<<"$out" && ! grep -q SKIP <<<"$out" || fail "missing-tool is not a FAIL: rc=$rc $out"

# banner-one-call: nvme_build_banner() is called once, from main.c
calls=$(grep -rn 'nvme_build_banner()' "$root/openboot/src" --include=*.c | grep -v 'void nvme_build_banner')
[ "$(wc -l <<<"$calls")" = 1 ] && [[ $calls == */main.c:* ]] || fail "banner call sites: $calls"

# rehearsal-image: the NVME_MED=1 NVME_REHEARSAL=1 pair (still a NO_WRITE image) passes the proof and carries the rehearsal banner; the default image is rebuilt after it
mk DCP_ZC=1 NVME_MED=1 NVME_REHEARSAL=1 build/openboot.bin >/dev/null 2>&1 || fail "rehearsal-image: the rehearsal image does not build"
got=$(last "$elf" "$img")
[[ $got =~ ^nowrite-proof:\ PASS\ elf=[0-9a-f]{12}\ image=[0-9a-f]{12}$ ]] || fail "rehearsal-image gives '$got'"
[ "$(grep -aoF 'nvme-reh: armed' "$img" | wc -l)" = 1 ] || fail "rehearsal-image: the image is not a rehearsal image"
mk build/openboot.bin >/dev/null 2>&1 || fail "rehearsal-image: the default image does not rebuild"
grep -aq 'nvme-reh: armed' "$img" && fail "rehearsal-image: the default image still has the rehearsal code"

# makefile-failure-path: last, it removes the image. The raw ELF is absent so that make links it (a touched one would be up to date and never checked).
for f in openboot.elf openboot.macho openboot.bin openboot-asahi.bin; do touch "$bld/$f"; done
rm -f "$elf"
LLVM_NM=$tmp/nm-stub mk build/openboot-raw.elf >/dev/null 2>&1 && fail "makefile-failure-path: the link passed with a failing check"
for f in openboot.elf openboot-raw.elf openboot.macho openboot.bin openboot-asahi.bin; do
    [ -e "$bld/$f" ] && fail "makefile-failure-path: $f is left"
done
echo "check_nowrite_proof: PASS"

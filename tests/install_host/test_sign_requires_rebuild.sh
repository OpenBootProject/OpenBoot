#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sign-release.sh signs only when the local rebuild equals the CI build; check_inputs.py against the lock.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
R=$ROOT/tools/release
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cd "$T"
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; fail=1; }
expect() { if [ "$2" = 0 ] && [ "$3" = 0 ]; then ok "$1"; elif [ "$2" != 0 ] && [ "$3" != 0 ]; then ok "$1"; else bad "$1 (rc $3)"; fi; }
ssh-keygen -q -t ed25519 -N '' -f root
ssh-keygen -q -t ed25519 -N '' -f rel
ssh-keygen -q -s root -I t -n openboot-release -V -1d:+30d rel.pub
mkdir ci loc
printf a > ci/openboot.bin; printf b > ci/extra-1.tar.gz; printf p > ci/obans_pkg
cp ci/* loc/
mkm() { python3 -I "$R/mkmanifest.py" --dir "$1" --release 1 --commit abc --seq 1 --expires 2099-01-01T00:00:00Z --obans-pkg obans_pkg -o "$2"; }
mkm ci m.json
sums() { ( cd "$1" && sha256sum openboot.bin extra-1.tar.gz > "$2" ); }
sums ci "$T/ci.sums"; sums loc "$T/same.sums"
printf 'x' > "$T/x"; mkdir other; cp ci/* other/; printf c > other/extra-1.tar.gz; sums other "$T/diff.sums"
head -1 "$T/ci.sums" > short.sums
{ cat "$T/ci.sums"; echo "$(printf b | sha256sum | cut -d' ' -f1)  extra"; } > extra.sums
: > empty.sums

sh "$R/sign-release.sh" rel m.json ci.sums diff.sums loc >/dev/null 2>&1; expect differing_hash_refused nz $?
[ -e m.json.sig ] && bad no_sig_after_refusal || ok no_sig_after_refusal
sh "$R/sign-release.sh" rel m.json ci.sums short.sums loc >/dev/null 2>&1; expect missing_file_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums extra.sums loc >/dev/null 2>&1; expect extra_file_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums empty.sums loc >/dev/null 2>&1; expect empty_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums nonexistent loc >/dev/null 2>&1; expect absent_refused nz $?
# H2: a runner writes an honest SHA256SUMS but a manifest listing another tarball
mkdir evil; cp ci/* evil/; printf EVIL > evil/extra-1.tar.gz; mkm evil evil.json
sh "$R/sign-release.sh" rel evil.json ci.sums same.sums loc >/dev/null 2>&1; expect substituted_manifest_refused nz $?
[ -e evil.json.sig ] && bad no_sig_for_substituted || ok no_sig_for_substituted
# a manifest with an unlisted file in the local rebuild, and one with an entry the rebuild lacks
cp loc/obans_pkg obans_extra; mkdir loc2; cp loc/* loc2/; printf z > loc2/unlisted
sh "$R/sign-release.sh" rel m.json ci.sums same.sums loc2 >/dev/null 2>&1; expect unlisted_local_file_refused nz $?
mkdir loc3; cp loc/openboot.bin loc/extra-1.tar.gz loc3/
sh "$R/sign-release.sh" rel m.json ci.sums same.sums loc3 >/dev/null 2>&1; expect manifest_entry_without_file_refused nz $?
python3 -I "$R/check_manifest_files.py" m.json ci >/dev/null 2>&1; expect check_manifest_ok 0 $?
python3 -I "$R/check_manifest_files.py" evil.json ci >/dev/null 2>&1; expect check_manifest_publish_rehash_refused nz $?
# a lab-hold object is not manifest material
mkdir lab; cp ci/* lab/; printf 'ob-lab-hold: 1\0' >> lab/openboot.bin
mkm lab lab.json >/dev/null 2>&1; expect lab_hold_object_refused nz $?
# nor an object of the own-pin development switch (OB_SIDELOAD_OWN_PIN=1, owner decision 2026-12-06)
mkdir ownpin; cp ci/* ownpin/; printf 'ob-sideload-own-pin: 1\0' >> ownpin/openboot.bin
mkm ownpin ownpin.json >/dev/null 2>&1; expect own_pin_object_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums same.sums loc >/dev/null 2>&1; expect equal_rebuild_signs 0 $?
[ -s m.json.sig ] && ok sig_written || bad sig_written

# inputs lock
mkdir in; echo pkg > in/obans_pkg; echo pol > in/cks_policy
p=$(sha256sum in/obans_pkg | cut -d' ' -f1); c=$(sha256sum in/cks_policy | cut -d' ' -f1)
s1=$(printf s1 | sha256sum | cut -d' ' -f1); s2=$(printf s2 | sha256sum | cut -d' ' -f1)
echo "$s1" > in/obans_pkg.signer-sha256; echo "$s1" > in/cks_policy.signer-sha256
printf 'obans_pkg %s %s\ncks_policy %s %s\n' "$p" "$s1" "$c" "$s1" > good.lock
python3 -I "$R/check_inputs.py" good.lock in >/dev/null 2>&1; expect lock_matches 0 $?
python3 -I "$R/check_inputs.py" "$R/release-inputs.lock" in >/dev/null 2>&1; expect committed_lock_unset_refused nz $?
echo "$s2" > in/cks_policy.signer-sha256
python3 -I "$R/check_inputs.py" good.lock in >/dev/null 2>&1; expect lab_signed_refused nz $?
echo "$s1" > in/cks_policy.signer-sha256; echo tampered > in/obans_pkg
python3 -I "$R/check_inputs.py" good.lock in >/dev/null 2>&1; expect tampered_package_refused nz $?
echo pkg > in/obans_pkg; rm in/cks_policy.signer-sha256
python3 -I "$R/check_inputs.py" good.lock in >/dev/null 2>&1; expect missing_signer_refused nz $?
exit $fail

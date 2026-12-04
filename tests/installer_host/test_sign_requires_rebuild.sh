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
echo '{"a":1}' > m.json
h1=$(printf a | sha256sum | cut -d' ' -f1); h2=$(printf b | sha256sum | cut -d' ' -f1)
printf '%s  openboot.bin\n%s  obinstall-1.tar.gz\n' "$h1" "$h2" > ci.sums
printf '%s  obinstall-1.tar.gz\n%s  openboot.bin\n' "$h2" "$h1" > same.sums
printf '%s  openboot.bin\n%s  obinstall-1.tar.gz\n' "$h1" "$h1" > diff.sums
printf '%s  openboot.bin\n' "$h1" > short.sums
printf '%s  openboot.bin\n%s  obinstall-1.tar.gz\n%s  extra\n' "$h1" "$h2" "$h2" > extra.sums
: > empty.sums

sh "$R/sign-release.sh" rel m.json ci.sums diff.sums >/dev/null 2>&1; expect differing_hash_refused nz $?
[ -e m.json.sig ] && bad no_sig_after_refusal || ok no_sig_after_refusal
sh "$R/sign-release.sh" rel m.json ci.sums short.sums >/dev/null 2>&1; expect missing_file_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums extra.sums >/dev/null 2>&1; expect extra_file_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums empty.sums >/dev/null 2>&1; expect empty_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums nonexistent >/dev/null 2>&1; expect absent_refused nz $?
sh "$R/sign-release.sh" rel m.json ci.sums same.sums >/dev/null 2>&1; expect equal_rebuild_signs 0 $?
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

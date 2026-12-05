#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Release chain with throwaway keys: root -> certified release key -> signed manifest.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
R=$ROOT/tools/release
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
cd "$T"
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; fail=1; }
expect() { # name want(0|nz) rc
  if [ "$2" = 0 ] && [ "$3" = 0 ]; then ok "$1"; elif [ "$2" != 0 ] && [ "$3" != 0 ]; then ok "$1"; else bad "$1 (rc $3)"; fi
}
ssh-keygen -q -t ed25519 -N '' -f root
ssh-keygen -q -t ed25519 -N '' -f rel
ssh-keygen -q -t ed25519 -N '' -f unc
ssh-keygen -q -t ed25519 -N '' -f old
ssh-keygen -q -t ed25519 -N '' -f wrongp
ssh-keygen -q -s root -I openboot-rel-1 -n openboot-release -V -1d:+30d rel.pub
ssh-keygen -q -s root -I openboot-rel-0 -n openboot-release -V -30d:-10d old.pub
ssh-keygen -q -s root -I openboot-rel-x -n somethingelse -V -1d:+30d wrongp.pub
sed "s|@OB_ROOT_PUBKEY@|$(cut -d' ' -f1,2 root.pub)|" "$R/allowed_signers.in" > as
mkdir rel_dir; echo aaa > rel_dir/a.bin; mkdir rel_dir/sub; echo bbb > rel_dir/sub/b.bin
python3 -I "$R/mkmanifest.py" --dir rel_dir --release 0.0.1 --commit 0123abc --seq 3 --expires 2099-01-01T00:00:00Z -o m.json
expect manifest 0 $?
tail -c1 m.json | od -An -c | grep -q '\\n' && ok trailing_newline || bad trailing_newline
grep -q '"release_seq":3' m.json && grep -q '"name":"sub/b.bin"' m.json && ok canonical_fields || bad canonical_fields
python3 -I "$R/mkmanifest.py" --dir rel_dir --release 0.0.1 --commit c --seq 0 --expires 2099-01-01T00:00:00Z -o /dev/null 2>/dev/null; expect seq0_refused nz $?
python3 -I "$R/mkmanifest.py" --dir rel_dir --release 0.0.1 --commit c --seq 1 --expires tomorrow -o /dev/null 2>/dev/null; expect expires_format nz $?

cp m.json m_good.json
sh "$R/sign.sh" rel m.json >/dev/null 2>&1; expect sign_certified 0 $?
sh "$R/verify.sh" as m.json >/dev/null 2>&1; expect verify_good 0 $?

cp m.json mt.json; cp m.json.sig mt.json.sig; printf 'x' | dd of=mt.json bs=1 seek=5 conv=notrunc 2>/dev/null
sh "$R/verify.sh" as mt.json >/dev/null 2>&1; expect verify_one_byte_changed nz $?

cp m_good.json mu.json; sh "$R/sign.sh" unc mu.json >/dev/null 2>&1; expect sign_uncertified_refused nz $?
# plain signature from an uncertified key must not verify either
ssh-keygen -Y sign -n openboot-release -f unc mu.json </dev/null >/dev/null 2>&1
sh "$R/verify.sh" as mu.json >/dev/null 2>&1; expect verify_uncertified nz $?

cp m_good.json mo.json; sh "$R/sign.sh" old mo.json >/dev/null 2>&1
sh "$R/verify.sh" as mo.json >/dev/null 2>&1; expect verify_expired_cert nz $?

cp m_good.json mw.json; sh "$R/sign.sh" wrongp mw.json >/dev/null 2>&1; expect sign_wrong_principal_refused nz $?

cp m_good.json mn.json; rm -f mn.json.sig
ssh-keygen -Y sign -n other-ns -f rel-cert.pub mn.json </dev/null >/dev/null 2>&1
sh "$R/verify.sh" as mn.json >/dev/null 2>&1; expect verify_wrong_namespace nz $?

ssh-keygen -q -t ed25519 -N '' -f root2; ssh-keygen -q -t ed25519 -N '' -f rel2
ssh-keygen -q -s root2 -I x -n openboot-release -V -1d:+30d rel2.pub
cp m_good.json m2.json; sh "$R/sign.sh" rel2 m2.json >/dev/null 2>&1
sh "$R/verify.sh" as m2.json >/dev/null 2>&1; expect verify_other_root nz $?

[ $fail = 0 ] && echo "test_release_chain: PASS" || { echo "test_release_chain: FAIL"; exit 1; }

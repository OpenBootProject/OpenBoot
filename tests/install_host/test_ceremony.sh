#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Key ceremony scripts with throwaway keys: guards, root -> certified release key -> verified manifest, public export.
set -u
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
C=$ROOT/tools/release/ceremony
R=$ROOT/tools/release
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
fail=0
ok() { echo "ok $1"; }
bad() { echo "FAIL $1"; fail=1; }
expect() { if [ "$2" = 0 ] && [ "$3" = 0 ]; then ok "$1"; elif [ "$2" != 0 ] && [ "$3" != 0 ]; then ok "$1"; else bad "$1 (rc $3)"; fi; }
unset CEREMONY_TEST

# fake network tools: loopback only, or one external address
mkdir "$T/lo" "$T/net"
printf '#!/bin/sh\necho "1: lo    inet 127.0.0.1/8 scope host lo"\n' > "$T/lo/ip"
printf '#!/bin/sh\necho "1: lo    inet 127.0.0.1/8 scope host lo"\necho "2: eth0    inet 198.51.100.7/24 scope global eth0"\n' > "$T/net/ip"
chmod +x "$T/lo/ip" "$T/net/ip"

# refused inside a git work tree
( cd "$T" && git init -q tree ) >/dev/null 2>&1
PATH="$T/lo:$PATH" sh "$C/mkroot.sh" "$T/tree/out" >/dev/null 2>&1; expect refuses_inside_git_tree nz $?
[ -e "$T/tree/out" ] && bad nothing_written_in_tree || ok nothing_written_in_tree
# refused with a non-loopback interface up
PATH="$T/net:$PATH" sh "$C/mkroot.sh" "$T/o1" >/dev/null 2>&1; expect refuses_network_up nz $?
[ -e "$T/o1" ] && bad nothing_written_network_up || ok nothing_written_network_up
PATH="$T/net:$PATH" sh "$C/mksb.sh" "$T/o2" >/dev/null 2>&1; expect mksb_refuses_network_up nz $?

# functional run with throwaway keys
export CEREMONY_TEST=1
sh "$C/mkroot.sh" "$T/cer" >/dev/null 2>&1; expect mkroot 0 $?
[ -f "$T/cer/root-copy/root" ] && [ -f "$T/cer/release/release.pub" ] && ok copies_present || bad copies_present
sh "$C/mkroot.sh" "$T/cer" >/dev/null 2>&1; expect mkroot_never_overwrites nz $?
sh "$C/certify.sh" "$T/cer/root/root" "$T/cer/release/release.pub" 120 >/dev/null 2>&1; expect certify_over_90_days_refused nz $?
sh "$C/certify.sh" "$T/cer/root/root" "$T/cer/release/release.pub" 90 >/dev/null 2>&1; expect certify 0 $?
ssh-keygen -L -f "$T/cer/release/release-cert.pub" | grep -q 'openboot-release$' && ok principal || bad principal
sh "$C/mksb.sh" "$T/sb" >/dev/null 2>&1; expect mksb 0 $?
ls "$T"/sb/{pk,kek,db,drvca}.cer >/dev/null 2>&1 && ok sb_certs || bad sb_certs

# the certified key signs and the pinned root verifies a manifest
mkdir "$T/rel"; echo x > "$T/rel/a.bin"
python3 -I "$R/mkmanifest.py" --dir "$T/rel" --release 0.0.1 --commit 0123abc --seq 1 --expires 2099-01-01T00:00:00Z -o "$T/m.json" || bad manifest
sh "$R/sign.sh" "$T/cer/release/release" "$T/m.json" >/dev/null 2>&1; expect sign_with_ceremony_key 0 $?
sed "s|@OB_ROOT_PUBKEY@|$(cut -d' ' -f1,2 "$T/cer/root/root.pub")|" "$R/allowed_signers.in" > "$T/as"
sh "$R/verify.sh" "$T/as" "$T/m.json" >/dev/null 2>&1; expect verify_with_ceremony_root 0 $?

# the export holds public files only
sh "$C/export-public.sh" "$T/cer" "$T/pub" >/dev/null 2>&1; expect export_public 0 $?
if grep -arl 'PRIVATE KEY' "$T/pub" >/dev/null 2>&1; then bad export_has_no_private; else ok export_has_no_private; fi
[ -f "$T/pub/root.pub" ] && [ -f "$T/pub/release-cert.pub" ] && ok export_has_public || bad export_has_public
mkdir -p "$T/leak"; cp "$T/cer/root/root" "$T/leak/innocent.pub"
sh "$C/export-public.sh" "$T/leak" "$T/pub2" >/dev/null 2>&1; expect export_refuses_private_named_pub nz $?
[ -e "$T/pub2" ] && bad export_cleans_up || ok export_cleans_up
# no key material anywhere in the scripts
grep -rl -e '-----BEGIN' "$C" >/dev/null 2>&1 && bad scripts_clean || ok scripts_clean
exit $fail

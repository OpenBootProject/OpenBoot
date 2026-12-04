#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# mkroot.sh <outdir>
# Offline ceremony step 1 and 2: the root Ed25519 key (passphrase-protected) with a second copy, and the release key.
# Creates <outdir>/root/{root,root.pub}, <outdir>/root-copy/{root,root.pub} and <outdir>/release/{release,release.pub}.
# The release key is a plain Ed25519 key here; for a FIDO2 key run `ssh-keygen -t ed25519-sk -O resident -f release` by hand
# (docs-src/release/key-ceremony.md) and skip the release part with CEREMONY_NO_RELEASE=1.
# The private keys stay in <outdir> on the offline medium. Nothing is written elsewhere.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
. "$here/guard.sh"
[ $# -eq 1 ] || { echo "usage: mkroot.sh <outdir>" >&2; exit 64; }
out=$1
ceremony_guard "$out"
ceremony_new_dir "$out"
mkdir "$out/root" "$out/root-copy" "$out/release"
gen() { # gen <comment> <file>
    if [ "${CEREMONY_TEST:-}" = 1 ]; then
        ssh-keygen -q -t ed25519 -a 100 -C "$1" -N '' -f "$2"
    else
        ssh-keygen -q -t ed25519 -a 100 -C "$1" -f "$2"
    fi
}
gen openboot-release-root "$out/root/root"
cp -p "$out/root/root" "$out/root/root.pub" "$out/root-copy/"
if [ "${CEREMONY_NO_RELEASE:-}" != 1 ]; then gen openboot-release "$out/release/release"; fi
chmod 600 "$out/root/root" "$out/root-copy/root"
echo "root fingerprint (record it in the lab journal, release notes and README):"
ssh-keygen -l -f "$out/root/root.pub"
echo "copy $out/root-copy to the second medium now; both copies stay with the owner."

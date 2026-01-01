#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sign.sh <release-key> <manifest.json>  -> <manifest.json>.sig (sshsig, namespace openboot-release)
# The key must carry an SSH user certificate (<key>-cert.pub) for principal openboot-release; an
# uncertified key is refused. The private key stays wherever it is (file, FIDO2 token, agent).
set -eu
[ $# -eq 2 ] || { echo "usage: sign.sh <release-key> <manifest.json>" >&2; exit 64; }
key=$1
man=$2
cert="${key}-cert.pub"
[ -f "$cert" ] || { echo "REFUSED: no certificate $cert (key is not certified by the root)" >&2; exit 2; }
info=$(ssh-keygen -L -f "$cert") || exit 2
echo "$info" | grep -q 'Type: .*user certificate' || { echo "REFUSED: not a user certificate" >&2; exit 2; }
echo "$info" | grep -q '^ *openboot-release$' || { echo "REFUSED: certificate lacks principal openboot-release" >&2; exit 2; }
rm -f "$man.sig"
ssh-keygen -Y sign -n openboot-release -f "$cert" "$man" </dev/null
[ -s "$man.sig" ] || { echo "REFUSED: no signature written" >&2; exit 2; }

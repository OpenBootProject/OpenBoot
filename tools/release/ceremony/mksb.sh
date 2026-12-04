#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# mksb.sh <outdir>
# Offline: the Secure Boot PK, KEK and db and the driver / image CA (separate keys, RSA 3072), each key passphrase-protected.
# Writes <outdir>/{pk,kek,db,drvca}.key (private) and <outdir>/{pk,kek,db,drvca}.cer (DER, public).
set -eu
here=$(cd "$(dirname "$0")" && pwd)
. "$here/guard.sh"
[ $# -eq 1 ] || { echo "usage: mksb.sh <outdir>" >&2; exit 64; }
out=$1
ceremony_guard "$out"
ceremony_new_dir "$out"
command -v openssl >/dev/null 2>&1 || ceremony_die "openssl is needed"
if [ "${CEREMONY_TEST:-}" = 1 ]; then nodes="-nodes"; else nodes=""; fi
for k in pk:PK kek:KEK db:db drvca:"driver CA"; do
    n=${k%%:*}; cn=${k#*:}
    # shellcheck disable=SC2086
    openssl req -x509 -newkey rsa:3072 -sha256 -days 3650 $nodes -subj "/CN=OpenBoot $cn" -keyout "$out/$n.key" -outform DER -out "$out/$n.cer"
    chmod 600 "$out/$n.key"
    echo "$n sha256: $(openssl x509 -inform DER -in "$out/$n.cer" -noout -fingerprint -sha256)"
done

#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# certify.sh <root-key> <release.pub> [days]
# Offline: the root certifies the release public key for <days> (default 90), principal openboot-release.
# Writes <release>-cert.pub next to <release.pub>, which is the file sign.sh looks for.
set -eu
here=$(cd "$(dirname "$0")" && pwd)
. "$here/guard.sh"
[ $# -ge 2 ] && [ $# -le 3 ] || { echo "usage: certify.sh <root-key> <release.pub> [days]" >&2; exit 64; }
root=$1; pub=$2; days=${3:-90}
case $days in ''|*[!0-9]*) ceremony_die "days must be a number" ;; esac
[ "$days" -ge 1 ] && [ "$days" -le 90 ] || ceremony_die "validity must be 1 to 90 days"
[ -f "$root" ] || ceremony_die "no root key $root"
[ -f "$pub" ] || ceremony_die "no public key $pub"
case $pub in *.pub) ;; *) ceremony_die "$pub is not a .pub file" ;; esac
grep -q 'PRIVATE KEY' "$pub" && ceremony_die "$pub contains a private key"
ceremony_guard "$(dirname "$root")" "$(dirname "$pub")"
id="openboot-release-$(date -u +%Y%m%d)"
ssh-keygen -q -s "$root" -I "$id" -n openboot-release -V "+${days}d" "$pub"
cert="${pub%.pub}-cert.pub"
[ -s "$cert" ] || ceremony_die "no certificate written"
ssh-keygen -L -f "$cert" | grep -E 'Key ID|Valid|openboot-release'

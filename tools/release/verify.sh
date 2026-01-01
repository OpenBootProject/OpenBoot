#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# verify.sh <allowed_signers> <manifest.json> [verify-time YYYYMMDD]  (reads <manifest.json>.sig)
set -eu
[ $# -ge 2 ] || { echo "usage: verify.sh <allowed_signers> <manifest.json> [YYYYMMDD]" >&2; exit 64; }
t=
[ $# -ge 3 ] && t="-Overify-time=$3"
# shellcheck disable=SC2086
ssh-keygen -Y verify -f "$1" -I openboot-release -n openboot-release $t -s "$2.sig" < "$2"

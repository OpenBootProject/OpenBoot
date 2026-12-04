#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sign-release.sh <release-key> <manifest.json> <ci-SHA256SUMS> <local-SHA256SUMS>
# Signs the release manifest only when the owner's local rebuild from the tag (tools/release/ci-build.sh) produced exactly
# the same files with exactly the same sha256 as the CI build. Any difference, missing line or extra line is refused.
set -eu
[ $# -eq 4 ] || { echo "usage: sign-release.sh <release-key> <manifest.json> <ci-SHA256SUMS> <local-SHA256SUMS>" >&2; exit 64; }
key=$1; man=$2; ci=$3; loc=$4
[ -s "$ci" ] && [ -s "$loc" ] || { echo "REFUSED: a SHA256SUMS file is missing or empty" >&2; exit 2; }
a=$(LC_ALL=C sort "$ci"); b=$(LC_ALL=C sort "$loc")
if [ "$a" != "$b" ]; then
    echo "REFUSED: the local rebuild differs from the CI build:" >&2
    printf '%s\n' "$a" > "${TMPDIR:-/tmp}/ob-ci.$$"; printf '%s\n' "$b" > "${TMPDIR:-/tmp}/ob-loc.$$"
    diff "${TMPDIR:-/tmp}/ob-ci.$$" "${TMPDIR:-/tmp}/ob-loc.$$" >&2 || true
    rm -f "${TMPDIR:-/tmp}/ob-ci.$$" "${TMPDIR:-/tmp}/ob-loc.$$"
    exit 2
fi
exec sh "$(dirname "$0")/sign.sh" "$key" "$man"

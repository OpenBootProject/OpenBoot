#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# sign-release.sh <release-key> <manifest.json> <ci-SHA256SUMS> <local-SHA256SUMS> <local-out-dir>
# Signs the release manifest only when the owner's local rebuild from the tag (tools/release/ci-build.sh) produced exactly
# the same files with exactly the same sha256 as the CI build. Any difference, missing line or extra line is refused.
# It then checks the CI manifest against the local rebuild's files (<local-out-dir>: the same layout CI's `out` has, inputs included):
# every entry's sha256/md5/size must equal the local file and the sets must be equal, so the signature binds what is published.
set -eu
[ $# -eq 5 ] || { echo "usage: sign-release.sh <release-key> <manifest.json> <ci-SHA256SUMS> <local-SHA256SUMS> <local-out-dir>" >&2; exit 64; }
key=$1; man=$2; ci=$3; loc=$4; locdir=$5
[ -s "$ci" ] && [ -s "$loc" ] || { echo "REFUSED: a SHA256SUMS file is missing or empty" >&2; exit 2; }
a=$(LC_ALL=C sort "$ci"); b=$(LC_ALL=C sort "$loc")
if [ "$a" != "$b" ]; then
    echo "REFUSED: the local rebuild differs from the CI build:" >&2
    printf '%s\n' "$a" > "${TMPDIR:-/tmp}/ob-ci.$$"; printf '%s\n' "$b" > "${TMPDIR:-/tmp}/ob-loc.$$"
    diff "${TMPDIR:-/tmp}/ob-ci.$$" "${TMPDIR:-/tmp}/ob-loc.$$" >&2 || true
    rm -f "${TMPDIR:-/tmp}/ob-ci.$$" "${TMPDIR:-/tmp}/ob-loc.$$"
    exit 2
fi
python3 -I "$(dirname "$0")/check_manifest_files.py" "$man" "$locdir" || { echo "REFUSED: the manifest does not describe the local rebuild" >&2; exit 2; }
exec sh "$(dirname "$0")/sign.sh" "$key" "$man"

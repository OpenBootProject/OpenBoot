#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Fetch the six JVT H.264 conformance streams the avd tests use (see SOURCE.txt for their origin and sha256). They are
# third-party test material from the public FFmpeg FATE suite and are not part of this repository; check their terms before
# you redistribute them. The tests skip when a stream is absent.
#   sh fetch-jvt.sh [dir]        (default: the directory of this script)
# FATE_BASE overrides https://fate-suite.ffmpeg.org/h264-conformance.
set -eu
dir=${1:-$(dirname "$0")}
base=${FATE_BASE:-https://fate-suite.ffmpeg.org/h264-conformance}
command -v curl >/dev/null || { echo "needs curl" >&2; exit 1; }
sums=$(dirname "$0")/SOURCE.txt
rc=0
for n in CABA1_SVA_B.264 CABA2_SVA_B.264 CABA3_SVA_B.264 CABA1_Sony_D.jsv CABA2_Sony_E.jsv CABA3_Sony_C.jsv; do
    curl -fsSL "$base/$n" -o "$dir/$n.part" || { echo "could not fetch $base/$n" >&2; rm -f "$dir/$n.part"; rc=1; continue; }
    want=$(awk -v n="$n" '$2 == n {print $1}' "$sums" 2>/dev/null)
    got=$(sha256sum "$dir/$n.part" | awk '{print $1}')
    if [ -n "$want" ] && [ "$want" != "$got" ]; then echo "checksum mismatch: $n" >&2; rm -f "$dir/$n.part"; rc=1; continue; fi
    mv "$dir/$n.part" "$dir/$n" && echo "fetched $dir/$n"
done
exit $rc

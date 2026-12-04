#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# macOS only: unpack a release tarball into a scratch directory and run install.sh --version-check
# without sudo. usage: test_runtime_smoke.sh <obinstall-<v>.tar.gz>
set -u
if [ "$(uname -s)" != Darwin ]; then echo "SKIP not macOS"; exit 0; fi
tgz=${1:?usage: test_runtime_smoke.sh <tarball>}
T=$(mktemp -d); trap 'rm -rf "$T"' EXIT
tar xzf "$tgz" -C "$T" || { echo "FAIL unpack"; exit 1; }
out=$(cd "$T" && ./install.sh --version-check 2>&1) || { echo "FAIL version-check: $out"; exit 1; }
case $out in obinstall\ *python\ 3.*) ;; *) echo "FAIL unexpected output: $out"; exit 1 ;; esac
[ "$(id -u)" != 0 ] || echo "note: ran as root"
"$T/python/bin/python3" -I -B -c 'import ssl, sqlite3, plistlib, hashlib, subprocess, uuid, json' \
    || { echo "FAIL stdlib import"; exit 1; }
echo "ok runtime-smoke: $out"

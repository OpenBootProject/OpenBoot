#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# ci-build.sh <out-dir> <version>
# The one build recipe shared by the release workflow and the owner's local rebuild (sign.sh compares the two):
# public profile (OB_PROFILE=release, ceremony Secure Boot set from OB_SECUREBOOT_CERT_DIR).
# Writes <out-dir>/openboot.bin and <out-dir>/SHA256SUMS.
set -eu
[ $# -eq 2 ] || { echo "usage: ci-build.sh <out-dir> <version>" >&2; exit 64; }
out=$1; ver=$2
here=$(cd "$(dirname "$0")" && pwd)
repo=$(cd "$here/../.." && pwd)
: "${OB_SECUREBOOT_CERT_DIR:?the ceremony public certificates are required (docs/secure-boot-certs.md)}"
export TZ=UTC LC_ALL=C SOURCE_DATE_EPOCH="${SOURCE_DATE_EPOCH:-$(git -C "$repo" log -1 --format=%ct)}"
case ${OB_SIDELOAD_OWN_PIN:-0} in 0) ;; *) echo "ci-build: OB_SIDELOAD_OWN_PIN is set in the environment: a published object never takes the N1 pin from its own slot" >&2; exit 64 ;; esac
mkdir -p "$out"
make -C "$repo/openboot" -j"$(nproc 2>/dev/null || echo 2)" USE_CLANG=1 MTFW_NONE=1 OB_PROFILE=release OB_HOLD=0 build/openboot.bin
cp "$repo/openboot/build/openboot.bin" "$out/openboot.bin"
if grep -aqF "ob-sideload-own-pin: 1" "$out/openboot.bin"; then echo "ci-build: the object carries the own-pin marker (OB_SIDELOAD_OWN_PIN=1)" >&2; exit 1; fi
( cd "$out" && sha256sum openboot.bin > SHA256SUMS )

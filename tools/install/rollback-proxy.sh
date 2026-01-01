#!/bin/sh
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Put the old proxy stage (e9e9637, proxy-e9e9637.bin beside this script) back as the custom object. Same checks as
# install-object.sh, which has to be beside this script too; the sha256 comes from SHA256SUMS beside it and the size (5046272)
# is checked here as well.
set -u
here=$(cd "$(dirname "$0")" && pwd)
obj=$here/proxy-e9e9637.bin
sum=$(grep '[ *]proxy-e9e9637.bin$' "$here/SHA256SUMS" 2>/dev/null | cut -d' ' -f1)
[ -n "$sum" ] || { echo "REFUSED: sha256"; exit 3; }
# BSD/macOS wc -c pads its number with spaces: compare numerically, never as a string
size=$(wc -c < "$obj" 2>/dev/null) || size=
case ${size:-x} in *[!0-9\ ]*) size= ;; esac
[ -n "${size:-}" ] && [ "$((size + 0))" -eq 5046272 ] || { echo "REFUSED: size, $obj is not 5046272 bytes"; exit 3; }
exec sh "$here/install-object.sh" "$obj" "$sum"

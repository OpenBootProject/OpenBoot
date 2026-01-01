#!/usr/bin/env bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# Every ADT fixture committed under tests/dbg_host/fixtures passes the sanitiser's allowlist check, and the
# sanitiser's own tests pass. A new fixture is covered by the glob. A property that is not on the allowlist fails here.
set -eu
cd "$(dirname "$0")/../.."
python3 -I -m unittest discover -s tools/adtsan/tests -q
n=0
for f in tests/dbg_host/fixtures/t6050_adt_*.bin tests/dbg_host/fixtures/adt_*.bin; do
    [ -f "$f" ] || continue
    python3 -I tools/adtsan/adtsan.py check "$f"
    n=$((n + 1))
done
[ "$n" -ge 1 ] || { echo "check_adtsan: no ADT fixtures found"; exit 1; }
echo "check_adtsan: PASS ($n fixtures)"

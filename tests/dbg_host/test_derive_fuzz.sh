#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# The Python model of derive_window against the C one (obslot_parse + gpt_read + derive_window), 2000 seeded cases; the 100000-case run is
# `python3 -I tools/slot/fuzz_derive.py --cases 100000 --seed 1 --drv tests/dbg_host/build/derive_drv`.
set -euo pipefail
cd "$(dirname "$0")"
make -s build/derive_drv > /dev/null
last=$(python3 -I ../../tools/slot/fuzz_derive.py --cases 2000 --seed 3 --drv build/derive_drv | tail -1)
[ "$last" = "fuzz_derive: 2000 cases, 0 disagreements, properties ok" ] || { echo "test_derive_fuzz: FAIL: $last"; exit 1; }
last=$(python3 -I ../../tools/slot/fuzz_derive.py --cases 500 --seed 4 | tail -1)
[ "$last" = "fuzz_derive: 500 cases, 0 violations, properties ok" ] || { echo "test_derive_fuzz: FAIL (model only): $last"; exit 1; }
echo "test_derive_fuzz: PASS"

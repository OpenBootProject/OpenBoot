#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# normalise run-to-run values: host pool base, timings and poll / pass counts of the bench lines
sed -E 's/pool 0x[0-9a-f]+\+/pool <host>+/; s/[0-9.]+ us/<t> us/g; s/[0-9]+ (polls|pass\(es\))/<n> \1/g; /render bench|the first\)$/d' "$1"

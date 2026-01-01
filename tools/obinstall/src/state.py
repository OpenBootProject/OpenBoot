# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Resume state: which install stages already ran, so a re-run never partitions twice."""
import json
import os

STAGES = ("partitioned", "stub_built", "slot_filled", "step2_written")


def load(path: str) -> dict:
    try:
        with open(path) as f:
            s = json.load(f)
    except FileNotFoundError:
        return {}
    if not isinstance(s, dict):
        return {}
    return s


def mark(path: str, stage: str, **kw) -> dict:
    s = load(path)
    s[stage] = True
    s.update(kw)
    tmp = path + ".tmp"
    with open(tmp, "w") as f:
        json.dump(s, f, sort_keys=True)
    os.replace(tmp, path)
    return s

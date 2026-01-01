# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""one decode of every pass of the selected corpora, shared by the corpus-wide tests of this fix pass (test_defaults, test_shifted, test_classtables)"""
import scenecache
import decode

_CACHE = {}


def all_passes():
    """[(scene name, scene, record, Pass)] in corpus order; decoded once per process"""
    key = tuple(scenecache.selection())
    if key not in _CACHE:
        out = []
        for cid, s in scenecache.iter_scenes():
            for r in s.records:
                out.append((s.name, s, r, decode.decode_pass(s, r)))
        _CACHE[key] = out
    return _CACHE[key]

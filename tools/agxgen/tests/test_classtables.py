# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""classtables.py (Q5 / Q9 per-program-class tables): every table and rule is checked against ALL corpus-3 scenes with the class taken from the scene description.
The scenes a rule fails on are exactly KNOWN_EXCEPTIONS (word, scene) -> observed value; the rules are never bent to fit.  A scene that starts or stops failing
changes this test."""
import json
import os

import pytest

import classtables as C
import userblock
from corpus import needs_data
import scenecache

WORDS_FROM_HEADER = ('stage_mask',)


def _observed(sub, k):
    return int(sub.header.stage_mask if k in WORDS_FROM_HEADER else getattr(sub.user, k))


@needs_data
def test_tables_against_all_corpus3_scenes():
    tot = 0
    failures = {}
    checked = {}
    for cid, d in scenecache.scene_dirs(['3']):
        s = scenecache.get(d)
        if s is None:
            continue
        sub = userblock.decode_submit(s, s.records[0])
        desc = C.scene_json(s.name)
        tot += 1
        for k, v in C.expected(desc).items():
            obs = _observed(sub, k)
            checked[k] = checked.get(k, 0) + 1
            if obs != v:
                failures[(k, s.name)] = obs
    assert tot == 271
    assert failures == C.KNOWN_EXCEPTIONS, sorted(set(failures.items()) ^ set(C.KNOWN_EXCEPTIONS.items()))[:10]
    # every table word was checked in a useful number of scenes
    for k in ('pipeline_class_838', 'tile_bytes_per_pixel', 'flag_242', 'stage_mask'):
        assert checked[k] > 200, (k, checked.get(k))


def test_the_uma_tables_and_the_flag_byte_tables_are_gone():
    """Q10 / Q11 answers: UMA words come from the blob store (progprops.py), +0x247 and +0x640..0x64f from rules.py"""
    for n in ('TA_CLASSES', 'D3_CLASSES', 'FW_374', 'FW_37C', 'FLAG_247'):
        assert not hasattr(C, n), n


@needs_data
def test_scene_descriptions_agree_with_the_user_block_sizes():
    """target_width / target_height (agx3_user.xml, P by this check) equal the scene description's render area in every scene"""
    n = 0
    for cid, d in scenecache.scene_dirs(['3']):
        s = scenecache.get(d)
        if s is None:
            continue
        sub = userblock.decode_submit(s, s.records[0])
        t = C.scene_json(s.name)['targets']
        assert (sub.user.target_width, sub.user.target_height) == (t['width'], t['height']), s.name
        n += 1
    assert n == 271


def test_tile_bytes_rule_examples():
    assert C.bytes_per_pixel('rgba8_unorm') == 4 and C.bytes_per_pixel('rgba32_float') == 16 and C.bytes_per_pixel('rgba16_float') == 8
    assert C.expected(C.scene_json('r_mrt4'))['tile_bytes_per_pixel'] == 16
    assert C.expected(C.scene_json('r_mrt4_f16'))['tile_bytes_per_pixel'] == 32

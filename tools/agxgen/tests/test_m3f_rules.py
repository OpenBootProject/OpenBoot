# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""M3f: review B8 (single-capture rules are LOOKUPS, marked in the rule table and counted by the scoreboard), B9 (evidence texts), the usc_chain entry after the allocator."""
import pytest

import blobstore
import build as B
import rules
import scenedesc
import scoreboard as SB
from corpus import needs_data

REVIEW_ONE_SCENE = ['base_instance', 'vertex_buffer_slots', 'depth_dontcare', 'lossy_target', 'viewport_array', 'depth_output', 'layered_target', 'barycentric', 'blend_constant', 'inline_vertex_constant',
                    'msaa_store_only']
REVIEW_FEW_SCENES = ['msaa_ta_clear', 'mrt_attachments', 'integer_tail', 'msaa_depth']
REVIEW_TABLES = ['output_class', 'sampler_record', 'ta_clear_formats']


def test_lookups_are_marked_in_the_rule_table():
    for rid in REVIEW_ONE_SCENE + REVIEW_FEW_SCENES + REVIEW_TABLES:
        if rid in rules.RULES:
            assert rules.kind(rid) == 'lookup', rid
            assert rules.LOOKUPS[rid], rid                                    # a reason: how many scenes / what table
    assert set(rules.LOOKUPS) <= set(rules.RULES) | {'sampler_record'}
    assert rules.kind('cull') == 'rule' and rules.kind('viewport') == 'rule'
    line = [l for l in rules.table().splitlines() if l.startswith('base_instance')][0]
    assert 'LOOKUP' in line
    assert 'LOOKUP' not in [l for l in rules.table().splitlines() if l.startswith('cull ')][0]


@needs_data
def test_built_counts_the_fields_a_lookup_rule_set():
    st = blobstore.Store().load()
    d = scenedesc.load(SB.os.path.join(SB.SCENES, 'r3_baseinst.json'))
    b = B.build(d, st)
    assert b.lookup_counts().get('base_instance', 0) >= 1
    plain = B.build(scenedesc.load(SB.os.path.join(SB.SCENES, 'r2_t0.json')), st).lookup_counts()
    assert 'base_instance' not in plain and 'viewport_array' not in plain and 'lossy_target' not in plain       # a rule that sets a field to its default is not counted
    assert b.field_classes()['lookup'] >= 1


@needs_data
def test_scoreboard_reports_the_lookup_leaves():
    st = blobstore.Store().load()
    r = SB.evaluate('r3_baseinst', st, indep=False)
    assert r['fields']['lookup'] >= 1
    text = SB.summary([r])
    assert 'lookup' in text


def test_trailer_entry_text_says_what_the_code_does():
    """B9: the code (census: 0 exceptions) makes the share proportional to the plane size (rule trailer_share); the text said '100 % / number of targets'"""
    st, text, ev = rules.RULES['trailer_entry']
    assert '100 %' not in text and 'proportional' in text


def test_interpolation_evidence_is_a_one_change_pair_or_says_it_is_not():
    st, text, ev = rules.RULES['interpolation']
    assert 'r2_f_interp_centroid' not in ev           # the review: centroid is a 4x MSAA scene, not a one-change pair
    assert st == 'H'


def test_sample_positions_is_not_called_proven_for_a_captured_table():
    """B9: 'P' with evidence 'rs: MSAA sample positions' for what is a captured table (2 / 4 / 8 samples) that equals the D3D standard patterns"""
    st, text, ev = rules.RULES['sample_positions']
    assert st == 'H' and 'captured' in ev


def test_usc_chain_entry_describes_the_allocator_and_the_carried_variant_list():
    st, text, ev = rules.RULES['usc_chain']
    assert 'compose.allocate' in text and 'carried' in text and 'r_st_inc_eq' in text

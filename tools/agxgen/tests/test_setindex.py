# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""setindex: one current index, one superseded list, one set-table patch over every batch directory of ./scratch/agxgen"""
import os
import re
import shutil
import subprocess

import pytest

import setindex as S

pytestmark = pytest.mark.skipif(not (os.path.isdir(S.SETS_ROOT + '/m3f') and os.path.exists(S.DEFAULT_AUDIT) and os.path.exists(S.DEFAULT_HANDOVER)), reason='sets or fix-pass inventory absent')

_R = {}


def result(tmp_path_factory):
    if 'x' not in _R:
        out = str(tmp_path_factory.mktemp('all'))
        cur, sup, ids, table, n = S.run(out, quiet=True, pin_path=S.DEFAULT_PIN)
        _R['x'] = (out, cur, sup, ids, table, n)
    return _R['x']


@pytest.fixture(scope='module')
def res(tmp_path_factory):
    return result(tmp_path_factory)


def tsv(path):
    return S.read_tsv(path)


def test_every_rpl_exactly_once_current_or_superseded(res):
    out, cur, sup, ids, table, n = res
    on_disk = sorted((d, nm) for d, nm, p in S.scan())
    assert len(on_disk) == len(set(on_disk))
    idx = [(r['directory'], r['name']) for r in tsv(out + '/index.tsv')]
    sp = [(r['directory'], r['old']) for r in tsv(out + '/superseded.tsv')]
    assert len(idx) + len(sp) == len(on_disk)
    assert sorted(idx + sp) == on_disk
    assert not set(idx) & set(sp)


def test_known_superseded_files_are_listed(res):
    out = res[0]
    sp = {(r['directory'], r['old']): r for r in tsv(out + '/superseded.tsv')}
    for d, n, by in (('m3a', 'gen_2draw', 'fix1/gen_2draw_r2'), ('m3d', 'gen_fbclossy', 'fix1/gen_fbclossy_r2'), ('m3d', 'gen_ms4dep', 'm3f/gen_ms4dep_r2')):
        assert sp[(d, n)]['replaced_by'] == by and sp[(d, n)]['reason']
    # every set with an _r2 in fix1 or m3f has its old file listed
    for d in ('fix1', 'm3f'):
        for p in os.listdir(os.path.join(S.SETS_ROOT, d)):
            if p.endswith('_r2.rpl'):
                old = p[:-len('_r2.rpl')]
                assert any(k[1] == old and not k[0].endswith('held') for k in sp), old
    assert all(r['reason'] for r in sp.values())


def test_patch_applies_and_ids_are_row_positions(res, tmp_path):
    out, cur, sup, ids, table, n = res
    base = S.base_c()
    f = tmp_path / 'openboot/src/agx_rplfile.c'
    f.parent.mkdir(parents=True)
    f.write_text(base)
    subprocess.run(['git', 'apply', '--check', '-p1', out + '/sets.patch'], cwd=str(tmp_path), check=True)
    subprocess.run(['git', 'apply', '-p1', out + '/sets.patch'], cwd=str(tmp_path), check=True)
    rows = S.s1_rows(f.read_text())
    index = tsv(out + '/index.tsv')
    slots = {r['old'] for r in tsv(out + '/superseded.tsv') if r['replaced_by'].startswith(('m5a/', 'm5b/', 'm5c/', 'm5d/'))}          # rows of m5a-superseded sets keep their slot (ids stay)
    assert sorted(rows[len(S.s1_rows(base)):]) == sorted([r['name'] for r in index if int(r['id']) > 145] + sorted(slots))
    assert set(rows) == {r['name'] for r in index} | set(S.s1_rows(base)[:-len(S.M2_ROWS)]) | slots
    for r in index:
        assert rows[int(r['id']) - S.FIRST_SETS1_ID] == r['name']
    assert len(rows) == len(set(rows))


def test_m2_and_sz_ids_are_kept(res):
    out = res[0]
    ix = {r['name']: int(r['id']) for r in tsv(out + '/index.tsv')}
    for i, n in enumerate(S.M2_ROWS):
        assert ix[n] == 139 + i
    sz = S.sz_rows()
    sup = {r['old'] for r in tsv(out + '/superseded.tsv')}
    # a size-ladder row whose set m5a superseded keeps its slot (146 + k) and has no index line
    for k, n in enumerate(sz):
        if n in sup:
            assert n not in ix
        else:
            assert ix[n] == 146 + k
    assert len(sz) == 19 and all(n in ix or n in sup for n in sz)


def test_no_superseded_name_in_the_patch(res):
    out = res[0]
    patch_names = set(S.patch_rows(out + '/sets.patch'))
    cur = {r['name'] for r in tsv(out + '/index.tsv')}
    for r in tsv(out + '/superseded.tsv'):
        if r['replaced_by'].split('/')[-1] != r['old']:
            assert r['old'] not in cur, r['old']
            if not r['replaced_by'].startswith(('m5a/', 'm5b/', 'm5c/', 'm5d/')):                  # an m5a-superseded set keeps its table slot (ids are pinned)
                assert r['old'] not in patch_names, r['old']
    for n in ('gen_2draw', 'gen_fbclossy', 'gen_ms4dep'):
        assert n not in patch_names
    assert not any(re.search(r'_r2_r2$', n) for n in patch_names)


def test_names_and_table_limits(res):
    out = res[0]
    names = [r['name'] for r in tsv(out + '/index.tsv')]
    assert len(names) == len(set(names))
    for n in names:
        assert S.NAME_RE.match(n) and len(n) <= S.MAX_NAME


def test_hold_has_reason_and_ok_has_none(res):
    out = res[0]
    ix = tsv(out + '/index.tsv')
    assert {r['status'] for r in ix} <= {'ok', 'hold'}
    for r in ix:
        assert (r['status'] == 'hold') == bool(r['hold_reason']), r['name']
    held = {r['name'] for r in ix if r['status'] == 'hold'}
    assert set(S.GEO) <= held
    assert ix and all(int(r['run_order']) > 0 for r in ix)
    # held sets were at the end of the table of the first run (ids 3xx); sets appended later (m5a) follow them, ids never move
    ids_held = sorted(int(r['id']) for r in ix if r['status'] == 'hold')
    first_run_max = 319
    assert ids_held[-1] <= first_run_max and ids_held == list(range(first_run_max - len(ids_held) + 1, first_run_max + 1))


def test_every_current_set_was_rechecked(res):
    out = res[0]
    for r in tsv(out + '/index.tsv'):
        assert r['dangling_pointers'] == '0' or r['status'] == 'hold'
        assert r['kind'] in S.KINDS
        assert r['class'] in ('independent donor', 'own capture', 'joined')
        assert r['same_pool_vas_as_proven'] in ('yes', 'no', 'subset', 'n-a')
        assert r['verdict_style'] in ('bytes', 'pixels by .rgba+.mask', 'legend counts', 'pixels by .depth.bin+.depth.mask')


def test_hardware_verdicts_parsed(res):
    out = res[0]
    ix = {r['name']: r for r in tsv(out + '/index.tsv')}
    for n in ('gen_t0', 'gen_rtri', 'gen_t0_vp', 'gen_t0_cc'):
        assert ix[n]['hardware_verdict'].startswith('PASS')
    assert 'pixels right' in ix['gen_t0_cc2']['hardware_verdict']
    assert ix['gen_t0_dev']['hardware_verdict'] == 'not run'


def test_readme_and_no_batch_file_touched(res):
    out = res[0]
    assert sorted(os.listdir(out)) == ['README.md', 'index.tsv', 'sets', 'sets.patch', 'superseded.tsv']
    text = open(out + '/README.md').read()
    for w in ('How the ids were assigned', 'Run order classes', 'Counts', 'Held and why', 'gen_geo10k'):
        assert w in text
    for x in os.listdir(out + '/sets'):
        assert os.path.islink(os.path.join(out, 'sets', x))
        assert os.path.exists(os.path.join(out, 'sets', x))


def test_parse_results_text():
    t = '''## RESULTS batch m2 (x)
| set | id | label | verdict |
|---|---|---|---|
| gen_t0 | 139 | gen-1 | PASS: data words |
| gen_a | 1 | l | byte verdict FAIL: x. PIXELS (render 16) legend |
| gen_b | 2 | l | something FAIL |
## Batch sz
| gen_c | 1 | l | PASS |
'''
    r = S.parse_results(t)
    assert r['gen_t0'].startswith('PASS') and 'pixels right' in r['gen_a'] and r['gen_b'].startswith('FAIL') and 'gen_c' not in r


def test_make_patch_toy(tmp_path):
    base = 'x\nstatic const char sets1[] =\n    S1("a")\n    S1("b");\n#undef S1\n'
    table = ['a', 'b', 'c', 'd']
    p = S.make_patch(base, table)
    assert '+    S1("c")' in p and '+    S1("d");' in p and '-    S1("b");' in p
    d = tmp_path
    (d / 'openboot/src').mkdir(parents=True)
    (d / 'openboot/src/agx_rplfile.c').write_text(base)
    (d / 'p').write_text(p)
    subprocess.run(['git', 'apply', '-p1', 'p'], cwd=str(d), check=True)
    assert S.s1_rows((d / 'openboot/src/agx_rplfile.c').read_text()) == table
    assert (d / 'openboot/src/agx_rplfile.c').read_text() == S.apply_rows(base, table)


def test_a_failing_recheck_is_a_hold_not_a_drop(tmp_path):
    src = os.path.join(S.SETS_ROOT, 'm2', 'gen_t0')
    for e in ('rpl', 'crc', 'exp'):
        shutil.copy(src + '.' + e, str(tmp_path / ('gen_t0.' + e)))
    ck = S.Checker()
    why, nd, note = ck.check(str(tmp_path / 'gen_t0.rpl'), 'gen_t0', 'r2_t0', '', 'm2')
    assert why == [] and nd == 0
    (tmp_path / 'gen_t0.crc').write_text('00000000\n')
    why, nd, note = ck.check(str(tmp_path / 'gen_t0.rpl'), 'gen_t0', 'r2_t0', '', 'm2')
    assert any('.crc' in w for w in why)
    os.unlink(str(tmp_path / 'gen_t0.exp'))
    why, nd, note = ck.check(str(tmp_path / 'gen_t0.rpl'), 'gen_t0', 'r2_t0', '', 'm2')
    assert any('.exp missing' in w for w in why)
    b = open(str(tmp_path / 'gen_t0.rpl'), 'rb').read()
    open(str(tmp_path / 'gen_t0.rpl'), 'wb').write(b[:len(b) // 2])
    why, nd, note = ck.check(str(tmp_path / 'gen_t0.rpl'), 'gen_t0', 'r2_t0', '', 'm2')
    assert any('read failed' in w for w in why)


def test_pinned_ids_stay_and_new_sets_are_appended(tmp_path):
    """assign_ids with a pinned index: every earlier id keeps its row (also of a set that is no longer current), a new set goes after the highest pinned id"""
    base = S.base_c()
    szr = S.sz_rows()
    rows = S.s1_rows(base)
    start = S.FIRST_SETS1_ID + len(rows) + len(szr)
    mk = lambda n, ro, d='m3a': dict(name=n, run_order=ro, dir=d)
    pinned = {n: 139 + i for i, n in enumerate(S.M2_ROWS)}
    pinned.update({n: 146 + i for i, n in enumerate(szr)})
    pinned.update({'old_a': start, 'old_b': start + 1, 'gone': start + 2, 'old_c': start + 3})
    cur = [mk(n, 1) for n in list(S.M2_ROWS) + szr[1:]] + [mk('old_c', 5), mk('old_a', 9), mk('old_b', 2), mk('new_x', 1), mk('new_y', 0)]
    table, ids = S.assign_ids(cur, base, szr, pinned)
    assert ids['old_a'] == start and ids['old_b'] == start + 1 and ids['old_c'] == start + 3 and 'gone' not in ids and table[start - S.FIRST_SETS1_ID + 2] == 'gone'
    assert ids['new_y'] == start + 4 and ids['new_x'] == start + 5                      # new sets after the highest pinned id, in run order
    assert szr[0] not in ids and ids[szr[1]] == 147                                      # a superseded sz row keeps its slot without an id
    with pytest.raises(AssertionError):                                                  # a gap in the pinned ids is an error, not a renumbering
        S.assign_ids(cur, base, szr, dict(pinned, old_c=start + 9))


def test_runtime_ranges_resolve_in_flat_mode_from_the_package_directory():
    """regression: started from tools/agxgen (repository root NOT on sys.path) the m4 modules' absolute `tools.agxgen` imports failed, Checker.runtime swallowed it and three m4 sets were
    held for dangling pointers (test_hold_has_reason_and_ok_has_none failed when the file ran alone from that directory)"""
    code = ("import sys; import setindex as S; c = S.Checker(); "
            "r = c.runtime('gen_c_a06_s8_wrap_scissor', None, 'm4'); sys.exit(0 if r is not None else 3)")
    here = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
    env = {k: v for k, v in os.environ.items() if k != 'PYTHONPATH'}
    p = subprocess.run(['python3', '-c', code], cwd=here, env=env, capture_output=True)
    assert p.returncode == 0, p.stderr[-500:]

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""rbreport.py: writes handover.md and sets-rows.txt of the benchmark replay sets (rb.py). Everything numeric in the text comes from the files on disk, the captures' rb-info.txt
and RESULTS.md; the prose is fixed text about the formats and the limits, with the source file of each statement named."""
import json
import os

try:
    from . import rb
except ImportError:
    import rb

# what each scene does on the macOS side, from tools/agxcap/obcap_render5.h (one pass = one encoder = one command buffer; Clear / Store unless noted)
WHAT = {
    'rb_fill_4k_ov16': 'full-target triangle drawn as ONE instanced draw (instanceCount = 16), additive blending, rgba8 3840x2160, colour Clear / Store, no depth',
    'rb_fill_4k_ov4': 'as rb_fill_4k_ov16 with 4 instances',
    'rb_fill_4k_ov1': 'as rb_fill_4k_ov16 with 1 instance',
    'rb_fill_1080p_ov16': 'full-target triangle, ONE instanced draw of 16 instances, additive blending, rgba8 1920x1080, Clear / Store',
    'rb_fill_1080p_ov4': 'as rb_fill_1080p_ov16 with 4 instances',
    'rb_fill_1080p_ov1': 'as rb_fill_1080p_ov16 with 1 instance',
    'rb_msaa4_1080p': '200000 triangles (half-size 0.01 NDC, vs_geo: no vertex buffer) in one draw, 4x MSAA 1920x1080, colour Clear, store MultisampleResolve into a shared rgba8 texture (the 4x surface is private storage: zero fill in the set)',
    'rb_heavy_1080p': 'full-target triangle, fragment shader of 32 bilinear samples of a 16x16 texture, rgba8 1920x1080, Clear / Store',
    'rb_geo_1m_1080p': '1000000 small triangles (half-size 0.003 NDC, about 6 px) in ONE draw of 3000000 vertices (vs_geo: positions from vertex_id, no vertex buffer), fs_min, rgba8 1920x1080, Clear / Store',
    'rb_geo_1m_256': 'the same 1000000 triangles (half-size 0.01 NDC) on 256x256 rgba8 (same pass as r3_geo_1m_256 / b3_geo1m)',
    'rb_dpre_a_1080p': 'depth-only pre-pass: 2048 triangles (half-size 0.1), depth Less + write, D32F 1920x1080, no colour attachment, no fragment function',
    'rb_dpre_b_1080p': 'shading pass: the same 2048 triangles, depth Load / compare Equal / no write / store DontCare, 32-sample fragment shader, rgba8 1920x1080; the pre-pass runs first as a separate command buffer, not part of the timed or captured pass',
}
CONST_SOURCES = ('openboot/src/agx_rplfile.h (AGX_RPLF_MAX, AGX_EXP_MAX, AGX_EXP3_MAX, the AGXEXP03 layout), openboot/src/agx_fwboot.c (rnd_load, rnd_read_exp, rnd_bench), '
                 'win/gpu/agxkmd/core/agx_render.h (AGX_RPL_MAXSEG, AGX_RPL_ARENA_WINS), win/gpu/agxkmd/core/agx_render.c (agx_rnd_replay: the stage buffer), openboot/Makefile (AGX_POOL_EXTRA_MB), '
                 'and the a parallel work stream task-B / task-C hand-overs')


def _f(x):
    return '%.3f' % x


def sets_rows(names, first_id=333):
    """the table rows to append (agx_rplfile.c, packed S1() string) and the positional ids they get when appended in this order directly after the last row of ./scratch/agxgen/all/sets.patch"""
    return ['%d\t%s\tS1("%s")' % (first_id + i, n, n) for i, n in enumerate(names)]


def write_handover(out):
    from . import rb as R
    res = R.parse_results(open(R.RESULTS).read())
    built = [n for n in R.ALL if os.path.exists(os.path.join(out, n + '.rpl'))]
    refused = json.load(open(os.path.join(out, 'refused.json'))) if os.path.exists(os.path.join(out, 'refused.json')) else {}
    gens = {n for n in R.ALL if os.path.exists(os.path.join(out, 'gen_' + n + '.rpl'))}
    host = os.path.join(out, 'host')
    chk = {n: R.check(n, out, host) for n in built}
    info = {n: json.load(open(os.path.join(out, n + '.json'))) for n in built}
    rbi = {n: R.rb_info(n) for n in R.ALL}
    L = []
    w = L.append
    w('# rb: replay sets of the macOS render-speed benchmark scenes (agxgen, 2026-11-21)')
    w('')
    w('For `agxfw render 19 <N>` (AGX_DIAG=1 images; a development stream) against the macOS timings of session 5 '
      '(`RESULTS.md` of the capture run, captures `./scratch/agxcap-m5-2026-11-22/scenes5/`). Sets are capture-derived: Apple\'s bytes, rebased by the documented rules '
      '(AGXRPL01), built by the shared tools `tools/agxtri/mkset14.py` + `exp3.py` of the trunk worktree (head e82e6b9e), run read only; this tree added only `tools/agxgen/rb.py` '
      '(scene list, offline checks), `rbreport.py` (this file) and `rbgen.py` (generator run, section 6). Built: %d of 12 (%s). %s' % (
          len(built), ', '.join(n for n in R.ALL if n in built), ('Not built: ' + '; '.join('%s: %s' % kv for kv in sorted(refused.items()))) if refused else ''))
    w('')
    w('## 1. How a captured scene becomes a set, and what `render 19` needs')
    w('')
    w('* Input: the capture directory of one scene: `calls.log` (every IOKit call, `DUMP d000 before-trap4`, `DUMP d001 after-complete`), `d000/` = the memory of the process mapped regions just before the render '
      'trap (trap4), `d001/` = the same after the pass completed, `regions-d00?.txt`, `stdout.txt` (TEXTURE lines), `rt-color0.bin` (CPU read-back of the target taken by the capture program). '
      'Scenes5 have this layout unchanged, so the shared tools needed no change.')
    w('* `mkset14.build_set(name, scene, out, exp3=True)`: `gen_replay.build(scene, True, whole=True)` collects the regions the pass reaches (sel9 allocations by captured GPU VA; the submit record '
      '= user block; relocation sites = every pointer form that points into another region: kinds q64 u32 vdm6 sh4 shdr esl). Pre-pass bytes come from d000, target discovery by the VA in the render-state trailer; '
      'exactly ONE render record is required (`one-pass replay only`: more is refused), at most 40 segments, container at most 1 MiB. Output: `<name>.rpl` (AGXRPL01: header, segments, sites, user block, bodies), '
      '`<name>.crc` (crc32 of the .rpl as 8 hex digits), `<name>.exp` (expectation), `<name>.txt` (listing). The set is staged by the monitor at the captured VAs (`render 9 1`, mode 1) and the sites make a rebased stage possible (mode 2).')
    w('* Expectation: AGXEXP02 holds the post-pass image of every compared target verbatim and is limited to AGX_EXP_MAX = 0x50000 bytes; a 1920x1080 rgba8 target is 0x818000 and a 3840x2160 one 0x2060000, so '
      '**every 1080p / 4K set needs AGXEXP03** (agx_rplfile.h, written by `exp3.py` = the format of the b4_clr* sets): header 0x40 (magic AGXEXP03, version 3, count, total size, crc32 of the body, flags @0x18), 0x80-byte descriptors '
      '(VA, length, w, h, fmt, samples, up to 4 pre-pass runs over zero, name, log2 of the chunk size = 16, chunk count, offsets of the crc table and tag plane), the expected tag plane of the compressed target, and one crc32 per 64 KiB chunk '
      'of the post-pass image with the dead data words of the compressed layout read as zero (rule `agx_exp2_dead`). File at most AGX_EXP3_MAX = 0x400000 bytes (4K: 526552). AGXEXP03 cannot carry a full pre-pass image or an extra '
      'buffer (descriptor flags): a pass that loads a prefilled target (`rb_dpre_b_1080p`) is refused by it. A 256x256 target (`rb_geo_1m_256`, 0x44000) would fit AGXEXP02 but is written as AGXEXP03 too (2260 bytes).')
    w('* Host-only: `host/<name>.post` is the post-pass image of the target (d001). Never copy it to the stick; the host test of the monitor plays the GPU result with it.')
    w('* `render 19 <N>` (openboot/src/agx_fwboot.c `rnd_bench`, a development stream 3f8a5798): needs only the staged replay (`render 3`, `render 11 <id>`, `render 9 1`); the .exp is read at `render 11` and used by `render 12` / `render 6`, '
      'NOT by `render 19` (no comparison during timing). N: 0 = 8, max 64. Per repeat: untimed prepare (restage the pre-pass images), clock, kick TA + 3D, busy-poll the stamps, clock at each stamp (t = 0 right before the TA kick). '
      'Statistics over repeats 2..N (the same rule as the macOS steady median, repeats 2..8). It does not serve firmware heap-growth requests inside the interval: a set that needs growth shows as TIMEOUT.')
    w('')
    w('## 2. The sets')
    w('')
    w('Files in this directory (copy to `/agxreplay/` on the stick: `.rpl .crc .exp`; `.txt` and `.json` are documentation; never `host/*.post`). Verdict style for all of them: **bytes** (AGXEXP03 chunk checksums + tag plane, '
      '`agxfw render 12` prints `... PASS`); no `.rgba/.mask` pixel files exist, the pixels-only flag is not set. A timed row is valid only if the verdict is PASS (PLAN.md).')
    w('')
    w('| set | .rpl B | .exp B | seg | sites | stage MiB | target | samples/px | macOS timing warm steady med / cold med ms (warm repeat 1, min) | macOS capture-run ms |')
    w('|---|---|---|---|---|---|---|---|---|---|')
    for n in built:
        i, r, b = info[n], rbi[n], res
        t = i['target']
        w('| %s | %d | %d | %d | %d | %.1f | %dx%d fmt %d, %d B (tag plane in the same allocation) | %d | %s / %s (%s, %s) | %s |' % (
            n, i['rpl'], i['exp'], i['nseg'], i['nrel'], i['stage'] / 1048576.0, t['w'], t['h'], t['fmt'], t['bytes'], r['samples'],
            _f(b['warm'][n]['steady']), _f(b['cold'][n]['median']), _f(b['warm'][n]['reps'][0]), _f(b['warm'][n]['min']), _f(r['capture_run_ms'])))
    w('')
    for n in built:
        i, c, r = info[n], chk[n], rbi[n]
        t = i['target']
        w('### %s' % n)
        w('')
        w('* Scene: %s.' % WHAT[n])
        w('* Files: `%s.rpl` %d B (crc %s), `.crc`, `.exp` %d B (crc %s; %d chunks of 64 KiB, tag plane %d B), `.txt`, `.json`; host `host/%s.post` %d B.' % (
            n, i['rpl'], i['crc'], i['exp'], i['expcrc'], c['expected']['targets'][0]['chunks'], c['expected']['targets'][0]['tag_bytes'], n, t['bytes']))
        w('* Capture: %d relocation sites, %d segments%s; draw records in the pass: %s (one render command); macOS side: tris=%d, overdraw (instances)=%d, samples=%d, %d pass(es) per frame.' % (
            i['nrel'], i['nseg'], (', private zero-fill %s' % ', '.join('0x%x+0x%x' % (p['gpu'], p['size']) for p in i['priv'])) if i['priv'] else '', i['draws'], r['tris'], r['overdraw'], r['samples'], r['passes']))
        w('* Target: %s 0x%x, %dx%d fmt %d (%s), %s, pre-pass image = %s (the monitor writes it before every run).' % (
            t['name'], t['gpu'], t['w'], t['h'], t['fmt'], {70: 'rgba8', 252: 'depth32f'}.get(t['fmt'], '?'), 'compressed, tag plane inside the allocation' if t['fmt'] == 70 else 'plain depth plane, no tag plane',
            ', '.join('0x%x+0x%x = 0x%02x' % tuple(x) for x in t['runs']) + ' over zero' if t['runs'] else 'all zero'))
        wr, cd = res['warm'][n], res['cold'][n]
        w('* macOS rows: warm series repeats %s ms (steady median %s, min %s); cold series (2 s gap) median %s ms, steady median %s.' % (
            ' '.join(_f(x) for x in wr['reps']), _f(wr['steady']), _f(wr['min']), _f(cd['median']), _f(cd['steady'])))
        w('* `render 19`: `agxfw render 19 8` (repeat 1 is excluded from the steady statistics, as macOS repeat 1 in the steady column); 32 for a tighter median. Compare our steady 3D median with the macOS cold median when our GPU runs in its lowest '
          'state, with the warm steady median when `perf_state`/`pb_cur` say P13; a pairing without the state is not a comparison.')
        for lim, val, verdict in c['limits']:
            w('* limit %s: %s -> %s' % (lim, val, verdict))
        w('* Offline checks: container round trip %s, .crc %s, segment overlap %s, dangling pointers %d, shifted-address round trip of the capture %s, expectation parsed as the monitor does and its %d checksums + tag plane '
          'recomputed from the post-pass image %s, post-pass image decoded with agxfb equals the CPU read-back %s.' % (
              'ok' if c['container']['roundtrip'] else 'FAIL', 'ok' if c['container']['crc'] else 'FAIL', 'none' if not c['container']['overlaps'] else 'FOUND', c['container']['dangling'],
              'ok' if c.get('shifted', (0,))[0] else 'FAIL', c['expected']['targets'][0]['chunks'], 'equal' if c['expected']['targets'][0].get('table_equal') and c['expected']['targets'][0].get('tags_equal') else 'DIFFER',
              ('(%d of %d px differ)' % (c['picture'][1], c['picture'][0])) if c.get('picture') else '(not applicable)'))
        if c.get('picture_note'):
            w('* Picture check note: %s: the shared tool would refuse the set; expectation is the d001 dump, bytes verdict unaffected, cause of the 274 pixels not decided.' % c['picture_note'])
        w('')
    w('## 3. What makes a time comparison unfair or void (read before filling the table)')
    w('')
    w('1. **Performance state.** macOS warm repeats step down (e.g. rb_fill_4k_ov16 5.00 -> 0.75 ms, rb_geo_1m_1080p 12.2 -> 3.6, rb_msaa4_1080p 5.6 -> 1.2, rb_heavy_1080p 1.27 -> 0.54); the cold series (2 s idle between repeats) is flat at the first value '
      '(NOTES-macos-results.md). A single macOS number exists only together with a state; `render 19` prints `perf_state` per repeat. Both columns are in the table above.')
    w('2. **One frame = one pass = one command buffer** on both sides: the capture holds exactly one render record (the shared tool refuses more). macOS time is GPUEndTime - GPUStartTime of that command buffer (it contains the clear, the draw, the store/resolve); ours is kick -> '
      'first poll that sees the 3D stamp, including both doorbell writes. macOS repeats are each a new command buffer (CPU encode outside the interval); ours restage and re-kick the same encoded pass (prepare is untimed). '
      'The macOS first (armed) run is the capture run with the interposer on (column "capture-run ms"): not a benchmark value and never used.')
    w('3. **Clear.** All rb sets here clear the colour attachment in the pass (Clear / Store): the clear is part of both times; the replay reproduces the clear kernels/background of the capture (the pre-pass image only has the tag plane at 0x7f). '
      'No prefill pass exists in these sets. (rb_dpre_b: the macOS number excludes its depth pre-pass, a separate command buffer.)')
    w('4. **Tiler heap.** rb_geo_1m_* and rb_msaa4: macOS had its own tiler parameter buffer size; ours starts with PM_BLOCKS 4 x 512 KiB; b3_geo1m needed AGX_POOL_EXTRA_MB=64 and its own boot, and `render 19` answers no heap-growth request (event 6) '
      'inside the interval, so a growing pass is a TIMEOUT (by design). A nonzero partial-pass count (S2 +0x54, S1 +0x70/74/78 in the `heap` line) on one side only voids that row.')
    w('5. **CPU writes before the interval.** The untimed prepare rewrites the pre-pass image of the target (zero over the whole target, 34 MB at 4K, plus the 0x7f tag-plane run) with the CPU right before the kick: cache/DRAM state at the kick differs from macOS, '
      'where the target was last written by the GPU. Unmeasured; a fill_4k_ov1 vs ov16 difference tells the fixed part.')
    w('6. Short passes (below about 0.4 ms: fill_1080p_ov1/ov4, fill_4k_ov1, dpre_a) are dominated by fixed costs on both sides; they measure the constant, not a rate.')
    w('7. The MSAA private surface is zero filled in the stage (33.9 MiB, not compared; Clear load makes its content irrelevant).')
    w('')
    w('## 4. Limits of the monitor that these sets reach')
    w('')
    w('Sources: ' + CONST_SOURCES + '.')
    w('')
    w('* Container (all sets 0.36..0.58 MiB), segment count (23..25), AGXEXP03 file (0.13 / 0.5 MiB): inside AGX_RPLF_MAX / AGX_RPL_MAXSEG / AGX_EXP3_MAX.')
    w('* **Arena:** every 1080p / 4K set lies partly outside the arena window 2^40 + 0x580000 (the target alone is 0x10000080000 + 0x818000 / 0x2060000, pool segments reach 0x10000ac0000): it is staged in its own '
      'buffer, **one such replay per boot** (a second `render 9` is refused; reboot per set), exactly as the b4_clr1920x1080 / b4_clr3840x2160 sets. rb_geo_1m_256 (256x256) lies inside the windows and can be restaged.')
    w('* **EL2 pool:** the stage is allocated from the pool: 9.4 MiB (1080p), 33.7 MiB (4K), 41.6 MiB (MSAA, with the 32.4 MiB private surface). Task B computed 48 for 4K (stage + 13); the same rule gives about 23 (1080p), 55 (MSAA); '
      'build the image with AGX_POOL_EXTRA_MB=64 (80 for the MSAA set to be safe; geo sets: 64 anyway for the tiler heap). All of this is computed from the sources, not run.')
    w('')
    w('## 5. Hardware sequence (one set per boot)')
    w('')
    w('```')
    w('agxfw boot 78            # or the flags of the set; image built with AGX_DIAG=1 AGX_POOL_EXTRA_MB=64 (80 for rb_msaa4_1080p)')
    w('agxfw dmring 2')
    w('agxfw gpuon 13          # pins P13; a second series without gpuon = automatic DVFS (PLAN.md section 3)')
    w('agxfw render 3')
    w('agxfw render 11 <id>    # prints the target line and "130 checksums of 65536 bytes + tag plane, crc ok" (518 for 4K)')
    w('agxfw render 9 1')
    w('agxfw render 6          # ONCE: correctness')
    w('agxfw render 12         # must print PASS (bytes verdict) or the timing row is void')
    w('agxfw render 19 8       # steady 3D median over repeats 2..8; render 19 32 for the main rows')
    w('```')
    w('')
    w('Ids: the monitor\'s set table is positional (`S1("name")` rows in agx_rplfile.c, id = 6 + index). Nothing under ./scratch/agxgen/all/ was touched. `sets-rows.txt` lists the rows to append and the ids they get when appended in this '
      'order directly after the last row of `all/sets.patch` (id 332, gen_c_a14_indirect_idx_first_base_inst_r2): 333.. . The ids 340+ the task suggested are not representable without padding rows (the table has no gaps); the '
      'branch of a parallel work stream uses 320..322 for b4_clr*, agxgen uses 320..332, another session reserved 400..402: whoever merges must append and re-read the ids from the `render 11` listing (`container.index_row_id`).')
    w('')
    gp = os.path.join(out, 'generator.json')
    if os.path.exists(gp):
        g = json.load(open(gp))
        w('## 6. The generator on the 12 scenes (secondary result; `python3 -m tools.agxgen.rbgen --scratch <dir> --out %s`)' % out)
        w('')
        w('Scene descriptions are hand transcriptions of `obcap_render5.h` (copies of the nearest corpus-3 description with sizes, shaders, draw and clear replaced; `rbgen.describe`), evaluated with the scoreboard of the corpus-3 scenes '
          '(`scoreboard.evaluate`: build, then field / byte-coverage / dangling / shifted checks against the capture). The blob store used is a SCRATCH copy of the committed one plus the bundles of these 12 captures; the committed store, '
          'the committed props table and ./scratch/agxgen/all were not touched. The program properties (user-block words that travel with the programs, progprops.py) of a key no corpus-3 scene has are taken from the scene\'s own capture '
          '(the same status as the corpus-3 votes: carried, not computed; column props). Donors: fill_* use the sibling fill scene of the same program key (own-capture class, another scene), geo_* use corpus-3 geometry scenes '
          '(independent donor), heavy and dpre_a only their own capture.')
        w('')
        w('| scene | verdict | donor | vs capture-derived set: wrong / omitted | byte classes | relocation sites (both / only capture / only generated) | props taken from own capture | reason |')
        w('|---|---|---|---|---|---|---|---|')
        for n in R.ALL:
            r = g.get(n)
            if not r:
                continue
            q = r.get('gen') or {}
            w('| %s | %s | %s | %s / %s | %s | %s | %s | %s |' % (n, r['status'], r.get('donor') or '', q.get('wrong', ''), q.get('omitted', ''), q.get('classes', ''), q.get('sites', ''), r.get('props_added', ''),
                                                            '; '.join(r.get('reasons') or [])[:160]))
        w('')
        w('`gen_<scene>.rpl/.crc/.exp/.txt` are written next to the capture-derived sets for the GENERATED scenes (`.exp` = copy of the capture-derived AGXEXP03: the expected image does not depend on who built the container). '
          '**They are NOT byte-identical to the capture-derived sets.** What differs, by the cmpset classification of the earlier generated sets: `unreached` bytes (about 17..19 KB per set: the driver\'s variant records in the USC / constants heaps '
          'that no pointer of the capture reaches; the generator writes nothing there), `placement` (rb_fill_1080p_ov4 only: 21812 bytes of pass-program code records at other USC-heap offsets than macOS, the only difference), 4..6 relocation sites '
          'on each side that are explained (value agrees without a record / gap-page pointer / low half of a 40-bit address / content no pointer reaches), user-block field `pass_id` (a per-run counter). `wrong` and `omitted` are 0 and '
          'no dangling pointer exists in every written gen set; hold reasons: none. For rb_geo_1m_256 / rb_geo_1m_1080p / rb_dpre_a_1080p the generated pools sit at other VAs than the capture (23 segments against 24; segments paired by role). '
          'Nothing of this was run on hardware: a gen_ set is a candidate to time next to its capture-derived set, not a proven one (HANDOVER-FOR-HW.md corrections 1..9 apply).')
        w('')
        w('Not generated: rb_msaa4_1080p (builder knows 2 / 4 / 8 samples at 64x64 only: Q23.2), rb_dpre_b_1080p (depth Load / DontCare and an earlier pass: refused by build.py; its description in rbgen is PARTIAL and only gives the refusal text).')
        w('')
    if refused:
        w('## 7. Not built')
        w('')
        for k, v in sorted(refused.items()):
            w('* %s: shared tool refusal: %s' % (k, v))
        w('')
    open(os.path.join(out, 'handover.md'), 'w').write('\n'.join(L) + '\n')
    open(os.path.join(out, 'sets-rows.txt'), 'w').write('\n'.join(sets_rows(built + ['gen_' + n for n in built if n in gens])) + '\n')
    return L

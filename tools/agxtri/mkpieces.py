#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Triangle replay pieces and expected-result files for `agxfw render 11` (host side, static).

  mkpieces.py --gen-replay <gen_replay.py> --scenes <scenes2 dir> --out <dir> [scene ...]

For each scene (default r2_t0 r2_t_2tri r2_t_2pso_fs) it
  1. runs gen_replay.py --heap to get the full container (every site found, rebase-checked there),
  2. splits it into pieces that each stay below 1 MiB (the stick-load limit) and are loaded and merged by the EL2 side:
       <set>_scn   the scene: user block, VDM stream, state pages, descriptors, ESL programs, render target segment, every relocation site
       tri_usc     the USC shader heap 0x10000000000 (kind 3, driver kernels; identical in all triangle scenes)
       tri_pipe    the pipeline heap 0x10000090000 (kind 3, the vertex / fragment / background shaders); one file per distinct content
     a piece is a normal AGXRPL01 container (rec_len 0 for the heap pieces); sites that point from the scene into a heap piece stay in the scene piece,
     their target is found by VA when the pieces are merged (agx_rpl_append),
  3. writes <set>.exp: the post-pass render target of the capture (storage + tag plane + tail), AGXEXP01, see agx_rplfile.h,
  4. checks that the pieces put together hold exactly the full container's segments, data and sites.
Piece names: tri_t0 (scene r2_t0), tri_2tri, tri_2pso; shared heaps tri_usc, tri_pipe (or tri_pipe_<hash> when a scene's pipeline heap differs).
"""
import argparse, glob, hashlib, os, struct, subprocess, sys, zlib

K_HEAP, K_RT = 3, 2
USC_VA = 0x10000000000
SETS = {'r2_t0': 'tri_t0', 'r2_t_2tri': 'tri_2tri', 'r2_t_2pso_fs': 'tri_2pso'}


def parse(b):
    assert b[:8] == b'AGXRPL01'
    (ver, flags, nseg, nrel, rec_off, rec_len, seg_off, rel_off, total, _) = struct.unpack_from('<10I', b, 8)
    assert total == len(b)
    segs = []
    for i in range(nseg):
        gpu, size, doff, dlen, dstart, kind, call = struct.unpack_from('<QIIIIII', b, seg_off + 32 * i)
        segs.append(dict(gpu=gpu, size=size, body=b[doff:doff + dlen] if dlen else b'', start=dstart, kind=kind, call=call))
    rels = []
    for i in range(nrel):
        si, off, kind, _, target = struct.unpack_from('<IIIIQ', b, rel_off + 24 * i)
        rels.append((-1 if si == 0xffffffff else si, off, kind, target))
    return b[rec_off:rec_off + rec_len], segs, rels


def pack(rec, segs, rels):  # same layout as gen_replay.py pack()
    nseg, nrel = len(segs), len(rels)
    seg_off = 0x40
    rel_off = seg_off + 32 * nseg
    rec_off = rel_off + 24 * nrel
    pos = (rec_off + len(rec) + 0xfff) & ~0xfff
    entries, blob = [], b''
    for s in segs:
        if s['body']:
            entries.append((pos + len(blob), len(s['body'])))
            blob += s['body']
            blob += b'\0' * (-len(blob) % 16)
        else:
            entries.append((0, 0))
    out = bytearray(0x40)
    out[0:8] = b'AGXRPL01'
    total = pos + len(blob)
    struct.pack_into('<10I', out, 8, 1, 0, nseg, nrel, rec_off if rec else rec_off, len(rec), seg_off, rel_off, total, 0)
    for s, (do, dl) in zip(segs, entries):
        out += struct.pack('<QIIIIII', s['gpu'], s['size'], do, dl, s['start'], s['kind'], s['call'])
    for (si, off, kind, target) in rels:
        out += struct.pack('<IIIIQ', 0xffffffff if si < 0 else si, off, kind, 0, target)
    out += rec
    out += b'\0' * (pos - len(out))
    out += blob
    assert len(out) == total
    return bytes(out)


def find_rt_dump(scene_dir):
    """the post-pass render target dump: the d001 file of 0x8000 bytes whose d000 twin carries the macOS pre-pass tag plane (0x7f x 128 at +0x4000)"""
    hits = []
    for f in glob.glob(os.path.join(scene_dir, 'd001', '*-8000.bin')):
        g = os.path.join(scene_dir, 'd000', os.path.basename(f))
        if not os.path.exists(g):
            continue
        pre = open(g, 'rb').read()
        if len(pre) == 0x8000 and pre[0x4000:0x4080] == b'\x7f' * 128 and not any(pre[:0x4000]):
            hits.append((f, pre))
    assert len(hits) == 1, 'expected one render target dump in %s, found %d' % (scene_dir, len(hits))
    return hits[0]


def make_exp(scene_dir, w, h):
    f, pre = find_rt_dump(scene_dir)
    post = open(f, 'rb').read()
    sto = w * h * 4
    assert len(post) == 0x8000 and sto + sto // 128 <= 0x8000
    assert not any(post[sto + sto // 128:]) and not any(pre[sto + sto // 128:])
    ntag3 = sum(1 for t in post[sto:sto + sto // 128] if t == 3)
    hdr = bytearray(0x40)
    hdr[0:8] = b'AGXEXP01'
    struct.pack_into('<IIIIIIIIIIII', hdr, 8, 1, 0, w, h, 0x8000, sto, sto, sto // 128, 0x40, 0x40 + 0x8000, zlib.crc32(post) & 0xffffffff, ntag3)
    return bytes(hdr) + post, os.path.basename(f)


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument('--gen-replay', required=True)
    ap.add_argument('--scenes', required=True)
    ap.add_argument('--out', required=True)
    ap.add_argument('scene', nargs='*')
    a = ap.parse_args()
    scenes = a.scene or list(SETS)
    os.makedirs(a.out, exist_ok=True)
    heap_names = {}  # content hash -> piece name
    summary = []
    for sc in scenes:
        sdir = os.path.join(a.scenes, sc)
        name = SETS[sc]
        full = os.path.join(a.out, '%s.full.rpl' % name)
        sites = os.path.join(a.out, '%s.sites.txt' % name)
        r = subprocess.run([sys.executable, a.gen_replay, sdir, full, '--heap', '--list', sites], capture_output=True, text=True)
        sys.stdout.write(r.stdout)
        if r.returncode:
            sys.exit('gen_replay failed: ' + r.stderr)
        rec, segs, rels = parse(open(full, 'rb').read())
        scn_idx = [i for i, s in enumerate(segs) if s['kind'] != K_HEAP]
        heap_idx = [i for i, s in enumerate(segs) if s['kind'] == K_HEAP]
        usc = [i for i in heap_idx if segs[i]['gpu'] == USC_VA]
        pipe = [i for i in heap_idx if segs[i]['gpu'] != USC_VA]
        assert len(usc) == 1 and len(pipe) == 1, 'unexpected heap segments in %s' % sc
        remap = {old: new for new, old in enumerate(scn_idx)}
        scn_rels = []
        for (si, off, kind, target) in rels:
            assert si == -1 or si in remap, 'a relocation site inside a heap segment (%s)' % sc
            scn_rels.append((si if si < 0 else remap[si], off, kind, target))
        files = {name: pack(rec, [segs[i] for i in scn_idx], scn_rels)}
        names = {}
        for kind, idx, base in (('usc', usc[0], 'tri_usc'), ('pipe', pipe[0], 'tri_pipe')):
            data = pack(b'', [segs[idx]], [])
            p0 = os.path.join(a.out, base + '.rpl')
            same = (not os.path.exists(p0)) or open(p0, 'rb').read() == data or base in files
            n = base if same else '%s_%s' % (name, kind)
            files[n] = data
            names[kind] = n
        pname = names['pipe']
        for n, data in files.items():
            open(os.path.join(a.out, n + '.rpl'), 'wb').write(data)
        pb = files[pname]
        w, hh = struct.unpack_from('<II', rec, 0x498)
        exp, dump = make_exp(sdir, w, hh)
        open(os.path.join(a.out, name + '.exp'), 'wb').write(exp)
        os.remove(full) if False else None
        # check: pieces together = full container
        back = {}
        for n in (name, names['usc'], pname):
            r2, s2, rl2 = parse(open(os.path.join(a.out, n + '.rpl'), 'rb').read())
            for s in s2:
                back[s['gpu']] = (s['size'], s['kind'], s['start'], s['body'])
        assert set(back) == {s['gpu'] for s in segs}
        for s in segs:
            assert back[s['gpu']] == (s['size'], s['kind'], s['start'], s['body']), hex(s['gpu'])
        _, s_scn, rl_scn = parse(open(os.path.join(a.out, name + '.rpl'), 'rb').read())
        assert len(rl_scn) == len(rels)
        summary.append((sc, name, names['usc'] + '+' + pname, len(files[name]), len(files[names['usc']]), len(pb), len(exp), dump, len(rels)))
    for row in summary:
        print('%s: %s + %s: scene %d B, usc %d B, pipeline heap %d B, exp %d B (dump %s), %d sites' % row)


if __name__ == '__main__':
    main()

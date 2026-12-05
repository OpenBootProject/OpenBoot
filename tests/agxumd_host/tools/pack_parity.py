#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Parity of the C pack headers (win/gpu/agxumd/gen) with the Python packing of the same field values (agxgen's gen/*.py, imported read-only).

Called by test_pack.c:  pack_parity.py <agxgen dir> <c-output file> <python-output file>
  c-output file: lines "case hex" written by the C test (the bytes agx3_<x>_pack produced)
  python-output file: written here, lines "case hex" (the bytes Python packed), read back by the C test (unpack direction)
Every case builds the object from field values written out below (the C test sets the same values) or from the rules.py tables themselves.
Exit status: 0 all equal, 1 mismatch / missing case, 77 the agxgen worktree or its modules are not readable (the test then SKIPs).
"""
import os
import re
import sys

sys.dont_write_bytecode = True


def setpath(obj, path, v):
    parts = path.split('.')
    for p in parts[:-1]:
        m = re.match(r'^(\w+)\[(\d+)\]$', p)
        obj = getattr(obj, m.group(1))[int(m.group(2))] if m else getattr(obj, p)
    p = parts[-1]
    m = re.match(r'^(\w+)\[(\d+)\]$', p)
    if m:
        getattr(obj, m.group(1))[int(m.group(2))] = v
    else:
        setattr(obj, p, v)


def main(argv):
    root, cfile, pyfile = argv
    tools = os.path.join(root, 'tools', 'agxgen')
    if not os.path.isdir(tools):
        print('no agxgen worktree at %s' % root)
        return 77
    sys.path.insert(0, tools)
    try:
        import rules
        from gen import agx3_pack as P, agx3_user_pack as U, agx3_desc_pack as D
    except Exception as e:           # a worktree in the middle of an edit
        print('agxgen modules not importable: %r' % (e,))
        return 77

    def apply(obj, table):
        for k, v in table.items():
            setpath(obj, k, v)
        return obj

    cases = {}
    cases['sampler'] = P.Sampler(min_lod=0.5, max_lod=15.0, log2_aniso=2, mag_filter='Linear', min_filter='Linear', mip_filter='Nearest',
                                 wrap_s='Repeat', wrap_t='Mirror', wrap_r='Border', pixel_coords=True, compare_unk=0xe, border_colour=1)
    cases['sampler_default'] = apply(P.Sampler(), rules.DEFAULT_SAMPLER)
    cases['scissor_entry'] = P.ScissorEntry(max_x=63, min_x=1, max_y=62, min_y=2, min_z=0.0, max_z=1.0)
    cases['depth_bias_entry'] = P.DepthBiasEntry(constant=1.5, slope=-2.25, clamp=0.125)
    cases['viewport'] = P.Viewport(translate_x=32.0, scale_x=32.0, translate_y=32.0, scale_y=-32.0, translate_z=0.0, scale_z=1.0)
    cases['index_list_header'] = P.IndexListHeader(index_buffer_hi8=0x01, primitive='Triangles', restart_enable=True, index_size='U16', has_index_buffer=True,
                                                   has_count=True, has_instances=True, has_start=True)
    cases['index_list_header_default'] = P.IndexListHeader()
    cases['index_buffer'] = P.IndexBuffer(lo=0x10000004000)
    cases['vdm_vertex_shader'] = P.VdmVertexShader(shader=0x10000000040, outputs_count1=5, outputs_count2=6)
    cases['tex_state_read'] = D.TexStateRead(type='Tex2D', width_m1=63, height_m1=31, swz_r='B', swz_g='G', swz_b='R', swz_a='A', srgb=True,
                                             base=0x10000010000, tag=0x10000011000)
    ub = U.UserBlock(stream_va=0x10000100000)
    apply(ub, rules.USER_DRAW_PASS)
    for i, (x, y) in enumerate(rules.SAMPLE_POSITIONS[4]):
        ub.sample_pos[i].x = x
        ub.sample_pos[i].y = y
    cases['user_block'] = ub
    a1 = D.AttachSet1(tex_list_va=0x10000020000)
    apply(a1, rules.ATTACH_SAMPLERS)
    apply(a1, rules.ATTACH_SET[0])
    apply(a1, rules.ATTACH_COMMON)
    a1.clear_colour[0] = 0.25
    a1.clear_colour[3] = 1.0
    cases['attach_set1'] = a1
    d0 = D.D0Draw(vertex_buffer_va=0x10000030000)
    for i, (x, y) in enumerate(rules.SAMPLE_POSITIONS[4]):
        d0.sample_pos_f[2 * i] = x / 16.0
        d0.sample_pos_f[2 * i + 1] = y / 16.0
    cases['d0_draw'] = d0
    cases['target_mask_word_default'] = D.TargetMaskWord()
    cases['depth_out_block_default'] = D.DepthOutBlock()
    cases['store_set1_default'] = D.StoreSet1()

    cc = {}
    for ln in open(cfile):
        k, h = ln.split()
        cc[k] = h
    bad = 0
    with open(pyfile, 'w') as out:
        for name, obj in cases.items():
            want = obj.pack().hex()
            out.write('%s %s\n' % (name, want))
            got = cc.get(name)
            if got is None:
                print('MISSING case %s in the C output' % name)
                bad += 1
            elif got != want:
                first = next(i for i in range(0, min(len(got), len(want)), 2) if got[i:i + 2] != want[i:i + 2]) // 2 if got[:min(len(got), len(want))] != want[:min(len(got), len(want))] else min(len(got), len(want)) // 2
                print('MISMATCH %s: C %d bytes, Python %d bytes, first difference at byte 0x%x' % (name, len(got) // 2, len(want) // 2, first))
                bad += 1
            else:
                # the C bytes must also unpack to the very object Python packed
                back = type(obj).unpack(bytes.fromhex(got), strict=False)
                if back.pack().hex() != want:
                    print('UNPACK-REPACK %s differs' % name)
                    bad += 1
    extra = sorted(set(cc) - set(cases))
    if extra:
        print('C case without a Python case: %s' % ' '.join(extra))
        bad += 1
    print('pack_parity: %d cases, %d bad' % (len(cases), bad))
    return 1 if bad else 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

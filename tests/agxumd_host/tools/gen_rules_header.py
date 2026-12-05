#!/usr/bin/env python3
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Generate win/gpu/agxumd/gen/agx3_rules_gen.h: the constant tables of tools/agxgen/rules.py (and formats.py) that the C pass generator needs.

The agxgen worktree is imported READ-ONLY (no bytecode is written there).  Every key of a field table is checked against the generated
struct it belongs to (field exists, enum name exists, value is of the field's kind), so a rename on the Python side fails here.  Every
table carries the file and line of its Python source and, per field, the status (P proven / H inference / U unknown) of the XML row.

NOT emitted: the constant "attach tail" blocks (rules.attach_tail, integer_attach_tail, msaa_attach_tail, nocolour_attach_tail): they are
byte blocks copied from captures (Q9 "H copy": no typed object covers them).  The header only declares that the program pack must supply them.

Usage:  gen_rules_header.py [--agxgen DIR] [out.h]             (out.h default: stdout)
        gen_rules_header.py [--agxgen DIR] --check <existing.h>  exit 1 when the header differs from a fresh run
"""
import ast
import os
import re
import sys

DEFAULT_AGXGEN = os.environ.get('AGXGEN_DIR', '~/the generator tree')
sys.dont_write_bytecode = True


def snake(name):
    return re.sub(r'(?<=[a-z0-9])(?=[A-Z])|(?<=[A-Z])(?=[A-Z][a-z])', '_', name).lower()


def linemap(path):
    """{module level assigned name: line} of a Python file"""
    out = {}
    for n in ast.parse(open(path).read()).body:
        if isinstance(n, ast.Assign):
            for t in n.targets:
                if isinstance(t, ast.Name):
                    out[t.id] = n.lineno
        elif isinstance(n, ast.FunctionDef):
            out['def ' + n.name] = n.lineno
    return out


class Gen:
    def __init__(self, root):
        tools = os.path.join(root, 'tools', 'agxgen')
        sys.path.insert(0, tools)
        import rules, formats
        from gen import agx3_pack as P, agx3_user_pack as U, agx3_desc_pack as D
        self.rules, self.formats, self.P, self.U, self.D = rules, formats, P, U, D
        self.rl = linemap(os.path.join(tools, 'rules.py'))
        self.fl = linemap(os.path.join(tools, 'formats.py'))
        self.out = []

    def w(self, s=''):
        self.out.append(s)

    # ---- field tables
    def resolve(self, struct, path):
        """the metadata of the field named by `path` (a.b[2].c) in a generated struct class; raises KeyError"""
        cur = struct
        meta = None
        for part in path.split('.'):
            name = re.sub(r'\[\d+\]$', '', part)
            meta = [f for f in cur.fields() if f['name'] == name]
            if not meta:
                raise KeyError('%s has no field %s (path %s)' % (cur.__name__, name, path))
            meta = meta[0]
            if meta['kind'] == 'struct':
                cur = {**self.U.STRUCTS, **self.D.STRUCTS, **self.P.STRUCTS}[meta['struct']]
        return meta

    def cname(self, table, path):
        return 'AGX3_RULE_%s_%s' % (table, re.sub(r'[^A-Za-z0-9]+', '_', path).strip('_').upper())

    def value(self, meta, v, path):
        k = meta['kind']
        if isinstance(v, bool):
            assert k in ('bool', 'uint', 'hex'), (path, k)
            return '1' if v else '0'
        if isinstance(v, str):
            assert k == 'enum', (path, k)
            en = meta['enum']
            allenums = {**self.P.ENUMS, **self.D.ENUMS, **self.U.ENUMS}
            assert v in allenums[en], '%s: %s is not a value of enum %s' % (path, v, en)
            return 'AGX3_%s_%s' % (snake(en).upper(), snake(v).upper())
        if isinstance(v, float):
            assert k in ('float', 'ufixed', 'sfixed'), (path, k)
            return repr(v)
        assert isinstance(v, int)
        assert k in ('uint', 'hex', 'int', 'bool'), (path, k)
        assert 0 <= v < (1 << 32), (path, v)
        return '0x%xu' % v

    def table(self, name, pyname, struct, stname, d, note=''):
        self.w('/* %s: %s.%s (rules.py:%d) -> fields of struct %s%s */' % (name, 'rules', pyname, self.rl[pyname], stname, note))
        for path, v in d.items():
            m = self.resolve(struct, path)
            self.w('#define %-62s %-26s /* %s status %s */' % (self.cname(name, path), self.value(m, v, path), path, m['status']))
        self.w()

    # ---- defaults of the Python objects
    def defaults(self):
        """agx3_rule_default_<struct>(): a zeroed struct with the non-zero `default=` of its XML fields (what the Python class gives an object built without the field)."""
        self.w('/* ---- defaults ---- */')
        self.w('/* A Python object built without a field takes the XML `default=` of the field (raw 0 when there is none); a zeroed C struct would differ for these fields.')
        self.w(' * agx3_rule_default_<struct>() returns the zeroed struct with the non-zero defaults set (nested structs included); the C generator starts every object from it. */')
        allenums = {**self.P.ENUMS, **self.D.ENUMS, **self.U.ENUMS}
        allst = {**self.P.STRUCTS, **self.U.STRUCTS, **self.D.STRUCTS}
        have = {}
        for mod in (self.P, self.U, self.D):
            for sname, cls in mod.STRUCTS.items():
                lines = []
                for f in cls.fields():
                    cnt = f['count'] or 1
                    arr = f['count'] is not None
                    acc = 's->%s' % f['name']
                    if f['kind'] == 'struct':
                        if f['struct'] in have:
                            if arr:
                                lines.append('   for (i = 0; i < %d; i++)\n      agx3_rule_default_%s(&s->%s[i]);' % (cnt, snake(f['struct']), f['name']))
                            else:
                                lines.append('   agx3_rule_default_%s(&s->%s);' % (snake(f['struct']), f['name']))
                        continue
                    d = f['default']
                    if d is None or d is False or d == 0:
                        continue
                    if f['kind'] in ('enum',):
                        assert d in allenums[f['enum']], (sname, f['name'], d)
                        v = 'AGX3_%s_%s' % (snake(f['enum']).upper(), snake(d).upper())
                    elif f['kind'] == 'bool':
                        v = '1'
                    elif f['kind'] in ('float', 'ufixed', 'sfixed'):
                        v = repr(float(d))
                    else:
                        assert isinstance(d, int) and f['kind'] in ('uint', 'hex', 'int'), (sname, f['name'], f['kind'], d)
                        v = '0x%xu' % d if d >= 0 else '%d' % d
                    if arr:
                        lines.append('   for (i = 0; i < %d; i++)\n      %s[i] = %s;  /* status %s */' % (cnt, acc, v, f['status']))
                    else:
                        lines.append('   %s = %s;  /* status %s */' % (acc, v, f['status']))
                if lines:
                    have[sname] = True
                    sn = snake(sname)
                    self.w('static inline void')
                    self.w('agx3_rule_default_%s(struct agx3_%s *s)' % (sn, sn))
                    self.w('{')
                    if any('for (i' in l for l in lines):
                        self.w('   unsigned i;')
                    self.w('   memset(s, 0, sizeof *s);')
                    for l in lines:
                        self.w(l)
                    self.w('}')
        self.w()

    def run(self):
        R, F = self.rules, self.formats
        self.w('/* Generated by tests/agxumd_host/tools/gen_rules_header.py from tools/agxgen/rules.py and formats.py of the agxgen worktree. DO NOT EDIT.')
        self.w(' * Constant tables of the pass generator.  Every #define names a field of a struct of the genpack headers (agx3_user_pack.h / agx3_desc_pack.h) and')
        self.w(' * carries the status of that field in the XML description.  Values are the Python tables unchanged; rules.py says how each was established. */')
        self.w('#ifndef AGX3_RULES_GEN_H')
        self.w('#define AGX3_RULES_GEN_H')
        self.w()
        self.w('#include <stdint.h>')
        self.w('/* The generated unpack functions assign a 64-bit temporary to narrower fields (MSVC C4244 at /W4); the pack headers are generated and not edited, so the')
        self.w(' * warning is silenced for them here: include this header (not the pack headers) in the DLL. */')
        self.w('#ifdef _MSC_VER')
        self.w('#pragma warning(push)')
        self.w('#pragma warning(disable : 4244)')
        self.w('#endif')
        self.w('#include "agx3_pack.h"')
        self.w('#include "agx3_user_pack.h"')
        self.w('#include "agx3_desc_pack.h"')
        self.w('#ifdef _MSC_VER')
        self.w('#pragma warning(pop)')
        self.w('#endif')
        self.w()
        self.w('/* ---- user block (struct agx3_user_block) ---- */')
        self.table('USER_DRAW_PASS', 'USER_DRAW_PASS', self.U.UserBlock, 'agx3_user_block', R.USER_DRAW_PASS)
        self.w('/* ---- submit header (struct agx3_submit_header) ---- */')
        self.table('SUBMIT_HEADER', 'SUBMIT_HEADER', self.U.SubmitHeader, 'agx3_submit_header', R.SUBMIT_HEADER)
        self.w('/* ---- attachment sets, class "one colour target, draw pass" (struct agx3_attach_set1; the no-colour class is agx3_attach_set0) ---- */')
        self.table('ATTACH_SAMPLERS', 'ATTACH_SAMPLERS', self.D.AttachSet1, 'agx3_attach_set1', R.ATTACH_SAMPLERS)
        for i, d in enumerate(R.ATTACH_SET):
            self.table('ATTACH_SET%d' % i, 'ATTACH_SET', self.D.AttachSet1, 'agx3_attach_set1', d, ' (list entry %d)' % i)
        self.table('NOCOLOUR_ATTACH_SET', 'NOCOLOUR_ATTACH_SET', self.D.AttachSet0, 'agx3_attach_set0', R.NOCOLOUR_ATTACH_SET)
        self.table('ATTACH_COMMON', 'ATTACH_COMMON', self.D.AttachSet1, 'agx3_attach_set1', R.ATTACH_COMMON)
        self.w('/* ---- default sampler (struct agx3_sampler) ---- */')
        self.table('DEFAULT_SAMPLER', 'DEFAULT_SAMPLER', self.P.Sampler, 'agx3_sampler', R.DEFAULT_SAMPLER)
        self.w('/* ---- MSAA user-block words by sample count (struct agx3_user_block) ---- */')
        for n, d in sorted(R.MSAA_USER.items()):
            self.table('MSAA%d_USER' % n, 'MSAA_USER', self.U.UserBlock, 'agx3_user_block', d, ' (%d samples)' % n)

        self.w('/* ---- the attachment-pool tail blocks: WITHHELD ---- */')
        self.w('/* rules.py:%d attach_tail, :%d integer_attach_tail, :%d msaa_attach_tail, :%d nocolour_attach_tail return byte blocks at fixed offsets of the attachment' % (
            self.rl['def attach_tail'], self.rl['def integer_attach_tail'], self.rl['def msaa_attach_tail'], self.rl['def nocolour_attach_tail']))
        self.w(' * pool (+0x820 / +0x874 / +0x8bc / +0xb89 ...).  They are copied from captures and no typed object explains them, so they are NOT in this header:')
        self.w(' * the program pack must supply them.  The C generator refuses a pass for which the pack has no tail. */')
        self.w('#define AGX3_RULE_ATTACH_TAIL_FROM_PROGRAM_PACK 1')
        self.w()

        self.w('/* ---- formats ---- */')
        self.w('/* formats.py:%d FORMATS (texture-state code, read / write swizzle, tag fill), :%d TILE_FORMAT_WORD, :%d NCOMP.  tile_word 0 = no row (no tile format word known). */' % (
            self.fl['FORMATS'], self.fl['TILE_FORMAT_WORD'], self.fl['NCOMP']))
        self.w('struct agx3_rule_format {')
        self.w('   const char *name;      /* agxgen scene format name */')
        self.w('   uint32_t bpp;          /* bytes per pixel */')
        self.w('   uint32_t tex_code;     /* texture word 0 code */')
        self.w('   uint32_t read_swz;     /* 12 bits, 3 per channel */')
        self.w('   uint32_t write_swz;    /* 8 bits, 2 per channel */')
        self.w('   uint32_t srgb;')
        self.w('   uint32_t tag_fill;     /* raw tag a compressed target is pre-filled with */')
        self.w('   uint32_t tile_word;    /* D1 attachment-set tile format word (bit 8 = sRGB); 0 = none */')
        self.w('   uint32_t ncomp;        /* components; 0 = none */')
        self.w('};')
        self.w('#define AGX3_RULE_NFORMATS %d' % len(F.FORMATS))
        self.w('static const struct agx3_rule_format agx3_rule_formats[AGX3_RULE_NFORMATS] = {')
        for name, f in F.FORMATS.items():
            self.w('   { "%s", %d, 0x%03x, 0x%03x, 0x%02x, %d, 0x%02x, 0x%02x, %d },' % (
                name, f.bpp, f.code, f.rswz, f.wswz, 1 if f.srgb else 0, f.tag_fill, F.TILE_FORMAT_WORD.get(name, 0), F.NCOMP.get(name, 0)))
        self.w('};')
        self.w()
        self.w('/* formats.py:%d TILE: pixels of the GPU-tiled layout by bytes per pixel */' % self.fl['TILE'])
        self.w('struct agx3_rule_tile { uint32_t bpp, w, h; };')
        self.w('static const struct agx3_rule_tile agx3_rule_tiles[%d] = {' % len(F.TILE))
        for bpp, (tw, th) in sorted(F.TILE.items()):
            self.w('   { %d, %d, %d },' % (bpp, tw, th))
        self.w('};')
        self.w()
        self.w('/* ---- sample positions: rules.py:%d SAMPLE_POSITIONS, 1/16 pixel; index = sample count (1, 2, 4, 8), unused entries are 0 ---- */' % self.rl['SAMPLE_POSITIONS'])
        self.w('static const uint8_t agx3_rule_sample_pos[9][8][2] = {')
        for n in range(9):
            pts = R.SAMPLE_POSITIONS.get(n)
            if pts is None:
                self.w('   { { 0 } }, /* %d */' % n)
            else:
                self.w('   { %s }, /* %d */' % (', '.join('{ %d, %d }' % p for p in pts), n))
        self.w('};')
        self.w()
        self.defaults()
        self.w('#endif /* AGX3_RULES_GEN_H */')
        return '\n'.join(self.out) + '\n'


def main(argv):
    root = DEFAULT_AGXGEN
    args = list(argv)
    if '--agxgen' in args:
        i = args.index('--agxgen')
        root = args[i + 1]
        del args[i:i + 2]
    check = '--check' in args
    if check:
        args.remove('--check')
    text = Gen(root).run()
    if check:
        cur = open(args[0]).read()
        return 0 if cur == text else 1
    if args:
        open(args[0], 'w').write(text)
    else:
        sys.stdout.write(text)
    return 0


if __name__ == '__main__':
    sys.exit(main(sys.argv[1:]))

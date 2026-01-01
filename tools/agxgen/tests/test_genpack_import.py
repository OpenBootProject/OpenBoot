# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""<import file="..."/>: structs and enums of another XML file as field types (genpack.py, GENPACK.md)."""
import importlib
import os
import shutil
import subprocess
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
import genpack  # noqa: E402

BASE = '''<base>
  <enum name="Mode"><value name="Off" value="0"/><value name="On" value="1"/><value name="Auto" value="3"/></enum>
  <struct name="Inner" size="16">
    <field name="a" start="0" size="8" type="uint" status="P"/>
    <field name="mode" start="8" size="2" type="Mode" status="P"/>
    <field name="pad" start="10" size="22" type="hex" status="U"/>
    <field name="ptr" start="32" size="64" type="va64" status="P"/>
    <field name="f" start="96" size="32" type="float" status="P"/>
  </struct>
</base>'''

TOP = '''<top>
  <import file="agx3_base.xml"/>
  <enum name="Kind"><value name="K0" value="0"/><value name="K1" value="1"/></enum>
  <struct name="Outer" size="36">
    <field name="kind" start="0" size="2" type="Kind" status="P"/>
    <field name="mode" start="2" size="2" type="Mode" status="P"/>
    <field name="rest" start="4" size="28" type="hex" status="U"/>
    <field name="one" start="32" type="Inner" status="P"/>
    <field name="two" start="160" type="Inner" count="1" status="P"/>
  </struct>
</top>'''


def gen(tmp_path, files, outdir='impgen'):
    """write the XML files, generate every one into tmp_path/outdir, return the model of the last"""
    out = tmp_path / outdir
    out.mkdir(exist_ok=True)
    m = None
    for name, text in files:
        (tmp_path / name).write_text(text)
        m, py, c = genpack.build(str(tmp_path / name))
        mn = genpack.module_name(name)
        (out / (mn + '.py')).write_text(py)
        (out / (mn + '.h')).write_text(c)
    shutil.copy(os.path.join(AGXGEN, 'gen', 'agx3_packrt.h'), str(out / 'agx3_packrt.h'))
    return m, out


@pytest.fixture()
def mods(tmp_path):
    m, out = gen(tmp_path, [('agx3_base.xml', BASE), ('agx3_top.xml', TOP)])
    saved = list(sys.path)
    sys.path.insert(0, str(tmp_path))          # package style: impgen.agx3_top_pack imports its sibling relatively
    sys.path.insert(0, str(out))               # top-level style fallback
    names = []
    try:
        top = importlib.import_module('impgen.agx3_top_pack')
        base = importlib.import_module('impgen.agx3_base_pack')
        names = ['impgen', 'impgen.agx3_top_pack', 'impgen.agx3_base_pack']
        yield top, base, tmp_path
    finally:
        sys.path[:] = saved
        for n in names + ['agx3_base_pack', 'agx3_top_pack']:
            sys.modules.pop(n, None)


def test_imported_classes_are_the_other_modules_classes(mods):
    top, base, _ = mods
    assert top.Inner is base.Inner and top.Mode is base.Mode
    assert 'Inner' not in top.STRUCTS and 'Mode' not in top.ENUMS       # STRUCTS / ENUMS stay local
    assert top.ALL_STRUCTS['Inner'] is base.Inner and set(top.ALL_STRUCTS) == {'Inner', 'Outer'}
    assert top.Sym is base.Sym


def test_nested_imported_struct_round_trip(mods):
    top, base, _ = mods
    o = top.Outer(kind='K1', mode='Auto', one=base.Inner(a=7, mode='On', ptr=top.Sym('D1', 0x40), f=1.5),
                  two=[base.Inner(a=9, mode=2, ptr=0x1234, f=-0.0)])
    raw = o.pack({'D1': 0x1_0000_0000})
    assert len(raw) == 36
    r = top.Outer.unpack(raw)
    assert r.one.a == 7 and r.one.mode == 'On' and r.one.ptr == 0x1_0000_0040 and r.two[0].mode == 2 and r.mode == 'Auto'
    assert top.Outer.unpack(raw, symbolizer=lambda va: top.Sym('D1', va - 0x1_0000_0000) if va >= 0x1_0000_0000 else None).one.ptr == top.Sym('D1', 0x40)
    assert o.relocs[0].field == 'one.ptr' and o.relocs[0].offset == 8
    assert base.Inner(a=7, mode='On', ptr=top.Sym('D1', 0x40), f=1.5) == top.Outer.unpack(raw, symbolizer=lambda va: top.Sym('D1', va - 0x1_0000_0000)).one
    d = o.to_dict()
    assert top.Outer.from_dict(d).pack({'D1': 0x1_0000_0000}) == raw


def test_unknown_enum_value_survives_through_import(mods):
    top, base, _ = mods
    o = top.Outer(mode=2)                     # 2 is not a name of Mode
    assert top.Outer.unpack(o.pack()).mode == 2


def test_c_header_includes_the_other_header_and_agrees(mods):
    top, base, tmp = mods
    out = tmp / 'impgen'
    htext = (out / 'agx3_top_pack.h').read_text()
    assert '#include "agx3_base_pack.h"' in htext and 'struct agx3_inner {' not in htext
    cc = shutil.which('cc') or shutil.which('gcc')
    if cc is None:
        pytest.skip('no C compiler')
    (out / 'drv.c').write_text('''#include <stdio.h>
#include "agx3_top_pack.h"
int main(void) {
   struct agx3_outer o; uint32_t w[9]; memset(&o, 0, sizeof o);
   o.kind = AGX3_KIND_K1; o.mode = AGX3_MODE_AUTO; o.one.a = 7; o.one.mode = AGX3_MODE_ON; o.one.ptr = 0x100000040ull; o.one.f = 1.5f;
   o.two[0].a = 9; o.two[0].mode = (enum agx3_mode)2; o.two[0].ptr = 0x1234; o.two[0].f = -0.0f;
   agx3_outer_pack(w, &o);
   for (int i = 0; i < 9; i++) printf("%08x", (unsigned)w[i]);
   printf("\\n");
   return 0;
}
''')
    r = subprocess.run([cc, '-std=c99', '-Wall', '-Wextra', '-Werror', '-pedantic', '-o', str(out / 'drv'), str(out / 'drv.c')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    got = subprocess.run([str(out / 'drv')], capture_output=True, text=True).stdout.strip()
    o = top.Outer(kind='K1', mode='Auto', one=base.Inner(a=7, mode='On', ptr=0x100000040, f=1.5), two=[base.Inner(a=9, mode=2, ptr=0x1234, f=-0.0)])
    want = ''.join('%08x' % int.from_bytes(o.pack()[i:i + 4], 'little') for i in range(0, 36, 4))
    assert got == want


def test_import_errors(tmp_path):
    def err(files, match):
        for name, text in files[:-1]:
            (tmp_path / name).write_text(text)
        name, text = files[-1]
        (tmp_path / name).write_text(text)
        with pytest.raises(genpack.GenError, match=match):
            genpack.load(str(tmp_path / name))
    err([('agx3_top.xml', '<t><import file="nothere.xml"/></t>')], 'nothere.xml')
    err([('agx3_base.xml', BASE), ('agx3_top.xml', '<t><struct name="Outer" size="16"><field name="x" start="0" type="Inner" status="P"/></struct></t>')], 'unknown type')
    err([('agx3_base.xml', BASE), ('agx3_top.xml', '<t><import file="agx3_base.xml"/><struct name="Inner" size="4"><field name="x" start="0" size="32" type="uint" status="P"/></struct></t>')],
        'also defined by an imported file')
    err([('agx3_a.xml', '<t><import file="agx3_b.xml"/></t>'), ('agx3_b.xml', '<t><import file="agx3_a.xml"/></t>')], 'import cycle')
    err([('agx3_base.xml', BASE), ('agx3_top.xml', '<t><import file="agx3_base.xml"/><import file="agx3_base.xml"/></t>')], 'imported twice')
    err([('agx3_base.xml', BASE), ('agx3_top.xml', '<t><import file="agx3_base.xml"/><struct name="O" size="8"><field name="x" start="0" size="64" type="Inner" status="P"/></struct></t>')],
        'size 64 != size of struct Inner')


def test_transitive_import(tmp_path):
    """C imports chain through headers; Python ALL_STRUCTS chains through modules"""
    mid = '<m><import file="agx3_base.xml"/><struct name="Mid" size="16"><field name="i" start="0" type="Inner" status="P"/></struct></m>'
    top = '<t><import file="agx3_mid.xml"/><struct name="Top" size="16"><field name="m" start="0" type="Mid" status="P"/></struct></t>'
    m, out = gen(tmp_path, [('agx3_base.xml', BASE), ('agx3_mid.xml', mid), ('agx3_top.xml', top)], outdir='impgen2')
    saved = list(sys.path)
    sys.path.insert(0, str(tmp_path))
    try:
        t = importlib.import_module('impgen2.agx3_top_pack')
        o = t.Top(m=t.Mid(i=t.ALL_STRUCTS['Inner'](a=5, mode='Auto')))
        assert t.Top.unpack(o.pack()).m.i.mode == 'Auto'
        assert t.Top.unpack(o.pack()).m.i.a == 5
    finally:
        sys.path[:] = saved
        for n in list(sys.modules):
            if n.startswith('impgen2'):
                del sys.modules[n]

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Tests for tools/agxgen/genpack.py."""
import importlib.util
import json
import os
import random
import shutil
import struct
import subprocess
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
import genpack  # noqa: E402

TEST_XML = os.path.join(HERE, 'data', 'test_cmd.xml')
CMD_XML = os.path.join(AGXGEN, 'agx3_cmd.xml')


def load_module(py_text, tmp_path, name):
    p = tmp_path / (name + '.py')
    p.write_text(py_text)
    spec = importlib.util.spec_from_file_location(name, str(p))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


@pytest.fixture(scope='module')
def built(tmp_path_factory):
    tmp = tmp_path_factory.mktemp('gen')
    m, py, c = genpack.build(TEST_XML)
    return m, load_module(py, tmp, 'tpack'), c


@pytest.fixture(scope='module')
def T(built):
    return built[1]


def xml_file(tmp_path, body, name='t.xml'):
    p = tmp_path / name
    p.write_text('<t>%s</t>' % body)
    return str(p)


# ------------------------------------------------------------ known vectors

def test_scalars_vector(T):
    o = T.Scalars(s_b=-2, flag=True, hx=0xabc, mode='Fancy', wide=0x1122334455667788)
    assert o.u_a == 3 and o.fl == 1.0   # defaults
    b = o.pack()
    assert b.hex() == 'c3cfab05' '0000803f' '88776655' '44332211'
    r = T.Scalars.unpack(b)
    assert r == o
    assert (r.s_b, r.flag, r.hx, r.mode, r.wide) == (-2, True, 0xabc, 'Fancy', 0x1122334455667788)


def test_cross_word_fields(T):
    o = T.Cross(a=0xfffff, x=0x123456, y=-1, z=2 ** 64 - 1, uf=1.5, sf=-0.5, sw=-1.0)
    b = o.pack()
    v = int.from_bytes(b, 'little')
    assert (v >> 20) & 0xffffff == 0x123456
    assert (v >> 44) & 0xfffff == 0xfffff
    assert (v >> 128) & 0xfffff == 96            # 1.5 * 64
    assert (v >> 148) & 0xfff == (-8) & 0xfff    # -0.5 * 16
    assert (v >> 160) & 0xffffffff == 0x80000000 + 0   # -1.0 at frac 31 == -(2^31)
    assert T.Cross.unpack(b) == o


def test_wide_field_unaligned(T):
    o = T.Wide(lo=0xabcd, w=0x0123456789abcdef, tail=-123456789)
    v = int.from_bytes(o.pack(), 'little')
    assert (v >> 16) & (2 ** 64 - 1) == 0x0123456789abcdef
    assert T.Wide.unpack(o.pack()) == o


def test_word_bit_notation_equals_bit_offset(built):
    m = built[0]
    f = {d['name']: d for d in m.structs['Scalars']['fields']}
    assert f['fl']['start'] == 32 and f['wide']['start'] == 64


def test_nested_and_arrays(T):
    o = T.Outer(hdr=0xdeadbeef)
    assert o.one == T.Inner() and o.one.v == 7
    assert o.bytes == [9, 9, 9, 9] and len(o.arr) == 3 and len(o.fa) == 2
    o.arr[1] = T.Inner(v=0x1234, m='On')
    o.bytes[2] = 0xaa
    o.fa[1] = -0.0
    b = o.pack()
    assert b[0:4] == bytes.fromhex('efbeadde')
    assert b[8 + 4:8 + 8] == T.Inner(v=0x1234, m='On').pack()
    assert b[20:24] == bytes([9, 9, 0xaa, 9])
    assert b[28:32] == struct.pack('<f', -0.0)
    r = T.Outer.unpack(b)
    assert r == o and r.arr[1].m == 'On'
    assert str(r.fa[1]) == '-0.0'


def test_modifiers(T):
    o = T.Mods(lg=64, mn=10, sh=0x120)
    v = int.from_bytes(o.pack(), 'little')
    assert (v & 0xf, (v >> 4) & 0xff, (v >> 12) & 0xfff) == (6, 9, 0x12)
    r = T.Mods.unpack(o.pack())
    assert (r.lg, r.mn, r.sh) == (64, 10, 0x120)
    assert T.Mods().lg == 1 and T.Mods().mn == 1     # defaults = decode(0)
    with pytest.raises(ValueError):
        T.Mods(lg=3).pack()
    with pytest.raises(ValueError):
        T.Mods(sh=0x121).pack()
    with pytest.raises(ValueError):
        T.Mods(mn=0).pack()


def test_range_errors(T):
    with pytest.raises(ValueError, match='u_a'):
        T.Scalars(u_a=32).pack()
    with pytest.raises(ValueError):
        T.Scalars(s_b=32).pack()
    with pytest.raises(ValueError):
        T.Scalars(s_b=-33).pack()
    with pytest.raises(ValueError):
        T.Scalars(mode='Nope').pack()
    with pytest.raises(ValueError):
        T.Scalars(fl=1e300).pack()
    with pytest.raises(TypeError):
        T.Scalars(bogus=1)
    with pytest.raises(ValueError):
        T.Scalars.unpack(b'\0' * 15)


def test_hex_repr_and_status(T):
    r = repr(T.Scalars(hx=0xabc, mode='Fancy'))
    assert 'hx=0xabc' in r and 'mode=Fancy' in r and r.startswith('Scalars(')
    st = {f['name']: f for f in T.Scalars.fields()}
    assert st['hx']['status'] == 'H' and st['unk_27']['status'] == 'U' and st['u_a']['status'] == 'P'
    assert (st['hx']['start'], st['hx']['size'], st['hx']['type']) == (12, 12, 'hex')
    assert st['mode']['type'] == 'Mode'


# ------------------------------------------------------------------- enums

def test_unknown_enum_value_is_kept(T):
    o = T.Scalars(mode='On')
    b = bytearray(o.pack())
    v = int.from_bytes(b[:4], 'little') & ~(7 << 24) | (6 << 24)    # 6: unnamed
    b[:4] = v.to_bytes(4, 'little')
    r = T.Scalars.unpack(bytes(b))
    assert r.mode == 6
    assert r.pack() == bytes(b)
    d = r.to_dict()
    assert d['mode'] == 6
    assert T.Scalars.from_dict(json.loads(json.dumps(d))).pack() == bytes(b)
    assert '6?' in repr(r)


def test_enum_names_in_dict(T):
    d = T.Scalars(mode='Fancy').to_dict()
    assert d['mode'] == 'Fancy' and d['flag'] is False


# ------------------------------------------------------------------- floats

@pytest.mark.parametrize('bits', [0x80000000, 0x7fc00000, 0x7fc12345, 0x7f800001,
                                  0x7fa00000, 0xffffffff, 0x7f800000, 0xff800000, 0x00000001])
def test_float_bit_exact(T, bits):
    b = bytearray(T.Scalars().pack())
    b[4:8] = bits.to_bytes(4, 'little')
    r = T.Scalars.unpack(bytes(b))
    assert r.pack() == bytes(b)
    assert T.Scalars.unpack(r.pack()) == r
    d = json.loads(json.dumps(r.to_dict()))
    assert T.Scalars.from_dict(d).pack() == bytes(b)


def test_negative_zero_is_float(T):
    b = bytearray(T.Scalars().pack())
    b[4:8] = (0x80000000).to_bytes(4, 'little')
    r = T.Scalars.unpack(bytes(b))
    assert isinstance(r.fl, float) and str(r.fl) == '-0.0'
    assert T.Scalars(fl=0.0) != r


def test_signalling_nan_uses_rawfloat(T):
    b = bytearray(T.Scalars().pack())
    b[4:8] = (0x7f800001).to_bytes(4, 'little')
    r = T.Scalars.unpack(bytes(b))
    assert r.pack() == bytes(b)
    assert isinstance(r.fl, (float, T.RawFloat))
    assert T.Scalars(fl=T.RawFloat(0x7f800001)) == r


# ----------------------------------------------------------------- addresses

AMAP = {'L0': 0x1_0000_0000, 'D1': 0x2_8000_0000, 'HEAP': 1 << 40, 'SM': 0x0800_0000}


def test_address_int_values_and_forms(T):
    o = T.Addrs(a64=0x123456789a, lo32=0xdeadbeef, hi8=0x28_0000_0000, sh4=0x7654_3210,
                vdm6=(1 << 40) + 0x1000, gen=0x1000 + 4 * 77, split=0x12_3456_7890)
    b = o.pack()
    v = int.from_bytes(b, 'little')
    assert v & (2 ** 64 - 1) == 0x123456789a
    assert (v >> 64) & 0xffffffff == 0xdeadbeef
    assert (v >> 96) & 0xff == 0x28
    assert (v >> 128) & 0xfffffff == 0x7654321
    assert (v >> 160) & 0x3ffffff == 0x1000 >> 6
    assert (v >> 192) & 0x3fffffff == 77
    assert (v >> 224) & 0xff == 0x12 and (v >> 256) & 0xffffffff == 0x34567890
    r = T.Addrs.unpack(b)
    assert r == o
    assert r.split == 0x12_3456_7890


def test_symbols_resolve_and_report_relocs(T):
    o = T.Addrs(a64=T.Sym('D1', 0x40), lo32=T.Sym('L0', 8), hi8=T.Sym('D1', 0),
                sh4=T.Sym('SM', 0x20), vdm6=T.Sym('HEAP', 0x80), gen=T.Sym('SM', 0x1000 + 8),
                split=T.Sym('D1', 0x10))
    b, rel = o.pack_ex(AMAP)
    assert o.relocs == rel and b == o.pack(AMAP)
    by = {r.field: r for r in rel}
    assert set(by) == {'a64', 'lo32', 'hi8', 'sh4', 'vdm6', 'gen', 'split'}
    assert by['a64'].offset == 0 and by['a64'].form == 'va64' and by['a64'].sym == T.Sym('D1', 0x40)
    assert by['a64'].va == 0x2_8000_0040
    assert (by['lo32'].offset, by['lo32'].form) == (8, 'va_lo32')
    assert (by['hi8'].offset, by['hi8'].form) == (12, 'va_hi8')
    assert (by['sh4'].offset, by['sh4'].form) == (16, 'va_sh4')
    assert (by['vdm6'].offset, by['vdm6'].form) == (20, 'va_vdm6')
    assert (by['gen'].offset, by['gen'].form) == (24, 'address')
    assert by['split'].form == 'split' and by['split'].offset == 32
    assert by['split'].parts == ((256, 32), (224, 8))
    r = T.Addrs.unpack(b)
    assert r.a64 == 0x2_8000_0040
    assert r.vdm6 == (1 << 40) + 0x80
    assert r.split == 0x2_8000_0010


def test_symbolizer_and_roundtrip_via_symbols(T):
    o = T.Addrs(a64=T.Sym('D1', 0x40), vdm6=T.Sym('HEAP', 0x80), sh4=T.Sym('SM', 0x20))
    b = o.pack(AMAP)

    def sy(va):
        for role, base in AMAP.items():
            if base <= va < base + 0x1000000:
                return T.Sym(role, va - base)
        return None
    r = T.Addrs.unpack(b, symbolizer=sy)
    assert r.a64 == T.Sym('D1', 0x40) and r.vdm6 == T.Sym('HEAP', 0x80)
    assert r.sh4 == T.Sym('SM', 0x20)
    assert r.pack(AMAP) == b
    d = json.loads(json.dumps(r.to_dict()))
    assert d['a64'] == {'sym': 'D1', 'offset': 0x40}
    assert T.Addrs.from_dict(d) == r


def test_symbol_errors(T):
    with pytest.raises(ValueError):
        T.Addrs(a64=T.Sym('D1', 0)).pack()
    with pytest.raises(KeyError):
        T.Addrs(a64=T.Sym('NOPE', 0)).pack({})
    with pytest.raises(ValueError):
        T.Addrs(sh4=0x1001 + 1).pack()           # unaligned
    with pytest.raises(ValueError):
        T.Addrs(vdm6=0x1000).pack()              # below the 2^40 bias
    with pytest.raises(ValueError):
        T.Addrs(sh4=1 << 40).pack()              # too wide for 28 bits (<<4)
    with pytest.raises(ValueError):
        T.Addrs(gen=0x10).pack()                 # below bias 0x1000


def test_default_address_zero_raw(T):
    assert T.Addrs().pack() == bytes(36)
    assert T.Addrs().vdm6 == 1 << 40 and T.Addrs().gen == 0x1000


# ------------------------------------------------------------------- gaps

def test_gaps(T):
    assert T.Gappy(a=1, b=2).pack() == bytes([1, 0, 2, 0, 0, 0, 0, 0])
    with pytest.raises(T.GapError):
        T.Gappy.unpack(bytes([1, 0xff, 2, 0, 0, 0, 0, 0]))
    with pytest.raises(T.GapError):
        T.Gappy.unpack(bytes([1, 0, 2, 0, 0, 0, 0, 0x80]))
    r = T.Gappy.unpack(bytes([1, 0xff, 2, 0, 0, 0, 0, 0]), strict=False)
    assert (r.a, r.b) == (1, 2) and r.gap_bits == 0xff00
    assert T.Gappy.unpack(bytes([1, 0, 2, 0, 0, 0, 0, 0])).gap_bits == 0


# --------------------------------------------------------------- registry

def test_registry(T):
    assert set(T.STRUCTS) == {'Scalars', 'Cross', 'Wide', 'Addrs', 'Inner', 'Outer', 'Gappy', 'Mods'}
    assert T.STRUCTS['Inner'] is T.Inner
    unk = {(u['struct'], u['field']): u['status'] for u in T.unknown_fields()}
    assert unk[('Scalars', 'hx')] == 'H' and unk[('Scalars', 'unk_27')] == 'U'
    assert ('Scalars', 'u_a') not in unk
    assert T.ENUMS['Mode'] == {'Off': 0, 'On': 1, 'Fancy': 5}


# --------------------------------------------------------- randomised tests

def rand_bytes(rng, cls):
    b = bytearray(rng.getrandbits(8) for _ in range(cls.SIZE))
    # bias towards interesting float patterns
    if rng.random() < 0.3:
        for off in range(0, cls.SIZE - 3, 4):
            if rng.random() < 0.3:
                b[off:off + 4] = struct.pack('<I', rng.choice(
                    [0x80000000, 0x7fc00000, 0x7f800001, 0x7fc00001, 0xffc12345, 0x7f800000, 0]))
    v = int.from_bytes(b, 'little') & ~cls.GAP_MASK
    return v.to_bytes(cls.SIZE, 'little')


def all_structs(mod):
    return sorted(mod.STRUCTS)


@pytest.mark.parametrize('sname', ['Scalars', 'Cross', 'Wide', 'Addrs', 'Inner', 'Outer', 'Gappy', 'Mods'])
def test_random_roundtrip(T, sname):
    cls = T.STRUCTS[sname]
    rng = random.Random(1234 + len(sname))
    for _ in range(400):
        b = rand_bytes(rng, cls)
        o = cls.unpack(b)
        assert o.pack() == b
        o2 = cls.unpack(o.pack())
        assert o2 == o
        assert cls.from_dict(json.loads(json.dumps(o.to_dict()))) == o
        assert cls.from_dict(o.to_dict()).pack() == b
        assert repr(o)


def test_random_roundtrip_starter_xml(tmp_path):
    m, py, c = genpack.build(CMD_XML)
    mod = load_module(py, tmp_path, 'startpack')
    rng = random.Random(99)
    for cls in mod.STRUCTS.values():
        for _ in range(300):
            b = rand_bytes(rng, cls)
            o = cls.unpack(b)
            assert o.pack() == b and cls.from_dict(json.loads(json.dumps(o.to_dict()))) == o


# -------------------------------------------------------- validation errors

def gen_err(tmp_path, body, match, name='t.xml'):
    p = xml_file(tmp_path, body, name)
    with pytest.raises(genpack.GenError) as ei:
        genpack.load(p)
    msg = str(ei.value)
    assert name in msg
    for part in match:
        assert part in msg, msg
    return msg


def test_err_overlap(tmp_path):
    gen_err(tmp_path, '<struct name="S" size="4">'
            '<field name="a" start="0" size="16" type="uint" status="P"/>'
            '<field name="b" start="8" size="24" type="uint" status="P"/></struct>',
            ['struct S', 'field b', 'overlaps a'])


def test_err_beyond_size(tmp_path):
    gen_err(tmp_path, '<struct name="S" size="4">'
            '<field name="a" start="0" size="16" type="uint" status="P"/>'
            '<field name="b" start="16" size="17" type="uint" status="P"/></struct>',
            ['struct S', 'field b', 'beyond struct size'])


def test_err_raw_residue(tmp_path):
    msg = gen_err(tmp_path, '<struct name="S" size="8">'
                  '<field name="a" start="0" size="16" type="uint" status="P"/>'
                  '<field name="b" start="20" size="12" type="uint" status="P"/>'
                  '<field name="c" start="40" size="24" type="uint" status="P"/></struct>',
                  ['struct S', 'not covered', '16..19', '32..39'])
    assert 'unk_' in msg


def test_gaps_allowed_when_declared(tmp_path):
    p = xml_file(tmp_path, '<struct name="S" size="8" allow_gaps="true">'
                 '<field name="a" start="0" size="16" type="uint" status="P"/></struct>')
    assert genpack.load(p).structs['S']['gap_mask'] == (2 ** 64 - 1) & ~0xffff


@pytest.mark.parametrize('field,msg', [
    ('<field name="a" start="0" size="32" type="nosuch" status="P"/>', 'unknown type'),
    ('<field name="a" start="0" size="65" type="uint" status="P"/>', 'exceeds 64'),
    ('<field name="a" start="0" size="31" type="float" status="P"/>', 'float must be 32'),
    ('<field name="a" start="0" size="32" type="ufixed" status="P"/>', 'frac'),
    ('<field name="a" start="0" size="32" type="uint" status="X"/>', 'status'),
    ('<field name="a" start="0" size="32" type="uint" bogus="1" status="P"/>', 'unknown attribute'),
    ('<field name="a" start="0:40" size="32" type="uint" status="P"/>', 'W:B'),
    ('<field name="a" start="0" size="32" type="va_sh4" shift="3" status="P"/>', 'named form'),
    ('<field name="a" start="0" size="32" type="uint" default="zz" status="P"/>', 'default'),
    ('<field name="a" start="0" size="32" type="uint" modifier="foo" status="P"/>', 'modifier'),
    ('<field name="pack" start="0" size="32" type="uint" status="P"/>', 'reserved'),
    ('<field name="a" start="0" size="1" type="Big" status="P"/>', 'does not fit'),
])
def test_err_field_checks(tmp_path, field, msg):
    gen_err(tmp_path, '<enum name="Big"><value name="X" value="5"/></enum>'
            '<struct name="S" size="4">%s</struct>' % field, [msg, 'struct S'])


def test_err_duplicates_and_nesting(tmp_path):
    gen_err(tmp_path, '<struct name="S" size="4"><field name="a" start="0" size="16" type="uint" status="P"/>'
            '<field name="a" start="16" size="16" type="uint" status="P"/></struct>', ['duplicate field'])
    gen_err(tmp_path, '<struct name="S" size="4"><field name="a" start="0" type="S" status="P"/></struct>',
            ['recursive'])
    gen_err(tmp_path, '<struct name="I" size="4"><field name="a" start="0" size="32" type="uint" status="P"/></struct>'
            '<struct name="S" size="8"><field name="a" start="16" type="I" status="P"/>'
            '<field name="b" start="48" size="16" type="uint" status="P"/></struct>', ['32-bit boundary'])
    gen_err(tmp_path, '<enum name="E"><value name="A" value="1"/><value name="B" value="1"/></enum>',
            ['named twice'])
    gen_err(tmp_path, '<struct name="S" size="6"/>', ['multiple of 4'])


def test_err_split_address(tmp_path):
    gen_err(tmp_path, '<struct name="S" size="8"><field name="h" start="0" size="8" type="uint" status="P"/>'
            '<field name="l" start="32" size="32" type="uint" status="P"/>'
            '<address name="x" hi="h" lo="nope" status="P"/></struct>', ['lo=', 'nope'])


def test_err_bad_default_value(tmp_path):
    p = xml_file(tmp_path, '<struct name="S" size="4"><field name="a" start="0" size="4" '
                 'type="uint" default="99" status="P"/><field name="u" start="4" size="28" type="hex" status="U"/></struct>')
    with pytest.raises(genpack.GenError, match='struct S.*defaults'):
        genpack.build(p)


def test_check_cli(capsys, tmp_path):
    assert genpack.main(['--check']) == 0
    assert 'OK' in capsys.readouterr().out
    bad = xml_file(tmp_path, '<struct name="S" size="4"/>')
    assert genpack.main([bad, '--check']) == 1
    assert 'error' in capsys.readouterr().err


def test_committed_generated_files_up_to_date():
    m, py, c = genpack.build(CMD_XML)
    gdir = os.path.join(AGXGEN, 'gen')
    with open(os.path.join(gdir, 'agx3_pack.py')) as f:
        assert f.read() == py, 'gen/agx3_pack.py stale: rerun python3 tools/agxgen/genpack.py'
    with open(os.path.join(gdir, 'agx3_pack.h')) as f:
        assert f.read() == c, 'gen/agx3_pack.h stale: rerun python3 tools/agxgen/genpack.py'


# --------------------------------------------------- starter XML, real data

def starter(tmp_path_factory=[]):
    spec = importlib.util.spec_from_file_location('agx3_pack_committed',
                                                  os.path.join(AGXGEN, 'gen', 'agx3_pack.py'))
    mod = importlib.util.module_from_spec(spec)
    spec.loader.exec_module(mod)
    return mod


NEAREST = bytes.fromhex('00000f0080070000')
LINEAR = bytes.fromhex('00008f1280070000')


def test_sampler_documented_bytes():
    A = starter()
    for raw, mag, mip in ((NEAREST, 'Nearest', 'None'), (LINEAR, 'Linear', 'Linear')):
        s = A.Sampler.unpack(raw)
        assert s.pack() == raw
        assert s.max_lod == 15.0 and s.min_lod == 0.0
        assert s.mag_filter == mag and s.min_filter == mag and s.mip_filter == mip
        assert s.wrap_s == 'ClampToEdge' and s.wrap_t == 'ClampToEdge' and s.wrap_r == 'ClampToEdge'
        assert s.log2_aniso == 0 and s.border_colour == 0
        assert s.compare_unk == 0xf and s.pixel_coords is False      # bit 38 is named pixel_coords (H)
    n = A.Sampler.unpack(NEAREST)
    assert (n.max_lod * 64) == 0x3c0


def test_starter_structs_vectors():
    A = starter()
    sc = A.ScissorEntry(max_x=0x1ff, min_x=0x10, max_y=0x2ff, min_y=0x20, min_z=0.0, max_z=1.0)
    assert sc.pack().hex() == 'ff011000' 'ff022000' '00000000' '0000803f'
    assert A.DepthBiasEntry(constant=1.0, slope=2.0, clamp=-0.0).pack().hex() == '0000803f' '00000040' '00000080'
    sf = A.StencilFace(write_mask=0xff, read_mask=0x0f, depth_pass_op='Replace',
                       depth_fail_op='IncrWrap', stencil_fail_op='DecrWrap', compare='Always')
    v = int.from_bytes(sf.pack(), 'little')
    assert v == 0xff | 0x0f << 8 | 2 << 16 | 6 << 19 | 7 << 22 | 7 << 25
    assert A.StencilFace.unpack(sf.pack()) == sf
    assert A.StencilFace.unpack(bytes.fromhex('0000f0a0')).unk_28 == 0xa


def test_unknown_report_starter():
    A = starter()
    names = {(u['struct'], u['field']) for u in A.unknown_fields()}
    assert ('StencilFace', 'unk_28') in names and ('Sampler', 'compare_unk') in names


# -------------------------------------------------------------- C cross-check

CC = shutil.which('cc') or shutil.which('gcc')


def leaves(model, sname, obj=None, enums=None):
    """Flattened scalars of a struct: (c_path, kind, int value or None).
    kind: u (hex), i (decimal signed), f32 (bits), f64 (bits)."""
    out = []

    def rec(sn, prefix, o):
        for d in model.structs[sn]['fields']:
            for i in range(d['count'] or 1):
                cp = prefix + d['name'] + ('[%d]' % i if d['count'] is not None else '')
                val = None
                if o is not None:
                    val = getattr(o, d['name'])
                    if d['count'] is not None:
                        val = val[i]
                k = d['kind']
                if k == 'struct':
                    rec(d['struct'], cp + '.', val)
                    continue
                if k in ('uint', 'hex', 'bool', 'address'):
                    kind, iv = 'u', None if val is None else int(val)
                elif k == 'int':
                    kind, iv = 'i', val
                elif k == 'enum':
                    kind = 'u'
                    iv = None if val is None else (enums[d['enum']][val] if isinstance(val, str) else val)
                elif k == 'float':
                    kind = 'f32'
                    if val is not None:
                        iv = val.bits if hasattr(val, 'bits') else struct.unpack('<I', struct.pack('<f', val))[0]
                    else:
                        iv = None
                else:
                    kind = 'f64'
                    iv = None if val is None else struct.unpack('<Q', struct.pack('<d', val))[0]
                out.append((cp, kind, d, iv))
    rec(sname, 's.', obj)
    return out


def c_driver(model):
    L = ['#include <stdio.h>', '#include <stdlib.h>', '#include <string.h>',
         '#include <inttypes.h>', '#include "agx3_pack.h"', '']
    for sn in model.structs:
        sc = genpack.snake(sn)
        lv = leaves(model, sn)
        L.append('static void unpack_%s(const uint32_t *w) {' % sn)
        L.append('   struct agx3_%s s;' % sc)
        L.append('   agx3_%s_unpack(&s, w);' % sc)
        L.append('   printf("U");')
        for cp, kind, d, _ in lv:
            if kind == 'u':
                L.append('   printf(" %%" PRIx64, (uint64_t)%s);' % cp)
            elif kind == 'i':
                L.append('   printf(" %%" PRId64, (int64_t)%s);' % cp)
            elif kind == 'f32':
                L.append('   { uint32_t t; memcpy(&t, &%s, 4); printf(" %%x", t); }' % cp)
            else:
                L.append('   { uint64_t t; memcpy(&t, &%s, 8); printf(" %%" PRIx64, t); }' % cp)
        L.append('   printf("\\n");')
        L.append('}')
        L.append('static void pack_%s(void) {' % sn)
        L.append('   struct agx3_%s s; uint32_t w[AGX3_%s_LENGTH / 4]; uint64_t t; int64_t ti;' % (sc, sc.upper()))
        L.append('   memset(&s, 0, sizeof s); (void)t; (void)ti;')
        for cp, kind, d, _ in lv:
            if kind == 'u':
                L.append('   if (scanf("%" SCNx64, &t) != 1) exit(2);')
                L.append('   %s = %s;' % (cp, ('(%s)t' % genpack._ctype(d)) if d['kind'] == 'enum' else
                                           ('t != 0' if d['kind'] == 'bool' else 't')))
            elif kind == 'i':
                L.append('   if (scanf("%" SCNd64, &ti) != 1) exit(2);')
                L.append('   %s = ti;' % cp)
            elif kind == 'f32':
                L.append('   { uint32_t t32; if (scanf("%%x", &t32) != 1) exit(2); memcpy(&%s, &t32, 4); }' % cp)
            else:
                L.append('   { if (scanf("%%" SCNx64, &t) != 1) exit(2); memcpy(&%s, &t, 8); }' % cp)
        L.append('   agx3_%s_pack(w, &s);' % sc)
        L.append('   printf("P");')
        L.append('   for (unsigned i = 0; i < AGX3_%s_LENGTH / 4; i++) printf(" %%08x", w[i]);' % sc.upper())
        L.append('   printf("\\n");')
        L.append('}')
    L.append('int main(void) {')
    L.append('   char cmd, name[64]; char hex[1024];')
    L.append('   while (scanf(" %c %63s", &cmd, name) == 2) {')
    L.append('      if (cmd == \'U\') {')
    L.append('         uint32_t w[64]; unsigned n = 0;')
    L.append('         if (scanf("%1023s", hex) != 1) exit(2);')
    L.append('         for (unsigned i = 0; hex[i]; i += 8, n++) { char t[9]; memcpy(t, hex + i, 8); t[8] = 0; w[n] = (uint32_t)strtoul(t, NULL, 16); }')
    for sn in model.structs:
        L.append('         if (!strcmp(name, "%s")) unpack_%s(w);' % (sn, sn))
    L.append('      } else {')
    for sn in model.structs:
        L.append('         if (!strcmp(name, "%s")) pack_%s();' % (sn, sn))
    L.append('      }')
    L.append('   }')
    L.append('   return 0;')
    L.append('}')
    return '\n'.join(L)


def words_hex(b):
    """bytes -> hex of LE 32-bit words, each printed as a host integer."""
    return ''.join('%08x' % int.from_bytes(b[i:i + 4], 'little') for i in range(0, len(b), 4))


@pytest.mark.skipif(CC is None, reason='no C compiler')
@pytest.mark.parametrize('xmlpath', [TEST_XML, CMD_XML], ids=['test_cmd', 'agx3_cmd'])
def test_c_cross_check(tmp_path, xmlpath):
    model, py, c = genpack.build(xmlpath)
    mod = load_module(py, tmp_path, 'cpack')
    (tmp_path / 'agx3_pack.h').write_text(c)
    shutil.copy(os.path.join(AGXGEN, 'gen', 'agx3_packrt.h'), str(tmp_path / 'agx3_packrt.h'))
    (tmp_path / 'drv.c').write_text(c_driver(model))
    exe = str(tmp_path / 'drv')
    r = subprocess.run([CC, '-std=c99', '-Wall', '-Wextra', '-Werror', '-pedantic', '-O1',
                        '-o', exe, str(tmp_path / 'drv.c')], capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    rng = random.Random(4242)
    lines, expect = [], []
    for sn, cls in mod.STRUCTS.items():
        for _ in range(300):
            b = rand_bytes(rng, cls)
            o = cls.unpack(b)
            lv = leaves(model, sn, o, mod.ENUMS)
            toks = ['%d' % iv if kind == 'i' else '%x' % iv for _, kind, _, iv in lv]
            lines.append('U %s %s' % (sn, words_hex(b)))
            expect.append('U ' + ' '.join(toks))
            lines.append('P %s %s' % (sn, ' '.join(toks)))
            expect.append('P ' + ' '.join(words_hex(b)[i:i + 8] for i in range(0, len(b) * 2, 8)))
    p = subprocess.run([exe], input='\n'.join(lines) + '\n', capture_output=True, text=True, timeout=120)
    assert p.returncode == 0, p.stderr
    got = p.stdout.splitlines()
    assert len(got) == len(expect)
    for i, (g, e) in enumerate(zip(got, expect)):
        assert g == e, 'case %d (%s): C %r != Python %r' % (i, lines[i], g, e)


def test_other_xml_other_output_names(tmp_path):
    """a second XML generates to its own files with its own include guard, so several generated headers can be included together"""
    x = tmp_path / 'agx3_other.xml'
    shutil.copy(TEST_XML, str(x))
    py, h = tmp_path / 'gen' / 'agx3_other_pack.py', tmp_path / 'gen' / 'agx3_other_pack.h'
    assert genpack.main([str(x), '--py', str(py), '--h', str(h)]) == 0
    text = h.read_text()
    assert '#ifndef AGX3_OTHER_PACK_H' in text and '#include "agx3_packrt.h"' in text and 'agx3__put' not in text.split('#include "agx3_packrt.h"')[0]
    default = open(os.path.join(AGXGEN, 'gen', 'agx3_pack.h')).read()
    assert '#ifndef AGX3_PACK_H' in default and '#include "agx3_packrt.h"' in default
    rt = open(os.path.join(AGXGEN, 'gen', 'agx3_packrt.h')).read()
    assert '#ifndef AGX3_PACKRT_H' in rt and 'agx3__put' in rt and 'agx3__put(uint32_t' not in default
    load_module(py.read_text(), tmp_path, 'other_pack')


# ---------------------------------------------------- status discipline (m1 fix pass)

def test_status_is_mandatory_on_fields_and_addresses(tmp_path):
    gen_err(tmp_path, '<struct name="S" size="4"><field name="a" start="0" size="32" type="uint"/></struct>', ['missing attribute status', 'field a'])
    gen_err(tmp_path, '<struct name="S" size="8"><field name="h" start="0" size="8" type="uint" status="P"/><field name="l" start="32" size="32" type="uint" status="P"/>'
            '<address name="x" hi="h" lo="l"/></struct>', ['missing attribute status', 'x'])


def test_evidence_is_carried_into_the_field_metadata(tmp_path):
    p = xml_file(tmp_path, '<struct name="S" size="8"><field name="a" start="0" size="32" type="uint" status="P" evidence="hardware fact / pair x vs y"/>'
                 '<field name="b" start="32" size="32" type="uint" status="U"/></struct>')
    m, py, c = genpack.build(p)
    mod = load_module(py, tmp_path, 'evmod')
    st = {f['name']: f for f in mod.S.fields()}
    assert st['a']['evidence'] == 'hardware fact / pair x vs y' and st['b']['evidence'] == ''
    gen_err(tmp_path, '<struct name="S" size="4"><field name="a" start="0" size="32" type="uint" status="P" evidence=" "/></struct>', ['evidence is empty'])


def test_enum_values_can_carry_a_status(tmp_path):
    p = xml_file(tmp_path, '<enum name="E"><value name="A" value="0"/><value name="B" value="1" status="H"/></enum>'
                 '<struct name="S" size="4"><field name="a" start="0" size="2" type="E" status="P"/><field name="u" start="2" size="30" type="hex" status="U"/></struct>')
    m, py, c = genpack.build(p)
    mod = load_module(py, tmp_path, 'enmod')
    assert mod.ENUM_STATUS == {'E': {'B': 'H'}}
    gen_err(tmp_path, '<enum name="E"><value name="A" value="0" status="Q"/></enum>', ['bad status'])


def test_nullable_address_is_never_symbolised_at_zero(tmp_path):
    p = xml_file(tmp_path, '<struct name="S" size="4"><field name="a" start="0" size="32" type="address" bias="0x10000000000" trunc="true" nullable="true" status="P"/></struct>')
    m, py, c = genpack.build(p)
    mod = load_module(py, tmp_path, 'nlmod')
    seen = []

    def sy(va):
        seen.append(va)
        return mod.Sym('R', va - 0x10000000000)
    z = mod.S.unpack(bytes(4), sy)
    assert z.a == 1 << 40 and seen == []                        # raw 0 = none: the symbolizer is not asked
    o = mod.S.unpack((0x2000).to_bytes(4, 'little'), sy)
    assert o.a == mod.Sym('R', 0x2000) and o.pack({'R': 0x10000000000}) == (0x2000).to_bytes(4, 'little')
    assert mod.S(a=1 << 40).pack() == bytes(4)                   # the plain base packs as 0
    gen_err(tmp_path, '<struct name="S" size="4"><field name="a" start="0" size="32" type="uint" nullable="true" status="P"/></struct>', ['nullable only applies'])


@pytest.mark.parametrize('xml', genpack.ALL_XML)
def test_every_p_field_of_the_field_files_names_its_evidence(xml):
    m = genpack.load(os.path.join(AGXGEN, xml))
    bad = [(s['name'], d['name']) for s in m.structs.values() for d in s['fields'] if d['status'] == 'P' and not d['evidence']]
    assert not bad, bad[:10]

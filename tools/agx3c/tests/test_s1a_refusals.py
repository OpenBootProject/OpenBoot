# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""What the fragment stage refuses, and with which message (nothing is guessed, nothing is worked around).

E21.1: the black box loses the destination token of uniform-register writes -> vertex shaders, texture sampling, depth / stencil / sample-mask output and discard cannot be produced.
Other refusals name the missing capture or table row."""
import pytest

from test_s1a_common import GLSL, SCRATCH, agx3c_bin, frag_bin, needs_bb, needs_glslang  # noqa: F401
from tools.agx3c.frag import compile as C

pytestmark = [needs_bb, needs_glslang]

HEAD = '#version 450\nlayout(location = 0) in vec4 col;\nlayout(location = 0) out vec4 c;\n'
CASES = {
    'texture': ('#version 450\nlayout(set = 0, binding = 0) uniform sampler2D t;\nlayout(location = 0) in vec2 uv;\nlayout(location = 0) out vec4 c;\nvoid main() { c = texture(t, uv * 2.0); }\n', 'E23.1', 'texture coordinates'),     # s2: texture(t, uv) is the template of S2-4; own coordinates stay refused
    'depth_out': (HEAD + 'void main() { c = col; gl_FragDepth = col.x; }\n', 'E21.1', 'gl_FragDepth'),
    'discard': (HEAD + 'void main() { if (col.x < 0.5) discard; c = col; }\n', 'E23.6', 'discard'),     # s2: only the captured bit test has a coverage block
    'vertex': ('#version 450\nvoid main() { gl_Position = vec4(0.0); }\n', 'E21.1', 'vertex shaders'),
    # flat / noperspective compile since the VARYINGS work (host tests: test_rtc flat_and_noperspective_*, test_pipe cf_table_of_flat_*)
    'centroid': ('#version 450\nlayout(location = 0) centroid in vec4 col;\nlayout(location = 0) out vec4 c;\nvoid main() { c = col; }\n', 'centroid', 'captures exist'),
    'unwritten': (HEAD + 'void main() { c.x = col.x; }\n', 'undefined', 'never wrote'),
    'second_target': ('#version 450\nlayout(location = 0) in vec4 col;\nlayout(location = 0) out vec4 c;\nlayout(location = 1) out vec4 d;\nvoid main() { c = col; d = col; }\n', 'render target 0 only', 'r_mrt4'),
    'buffer': ('#version 450\nlayout(set = 0, binding = 0) uniform U { vec4 k; } u;\nlayout(location = 0) in vec4 col;\nlayout(location = 0) out vec4 c;\nvoid main() { c = col * u.k; }\n', 'buffer', 'Q24.2'),
    'frag_coord_z': ('#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(gl_FragCoord.z, 0.0, 0.0, 1.0); }\n', 'gl_FragCoord.z', 'only .xy'),
    'front_as_data': ('#version 450\nlayout(location = 0) out vec4 c;\nvoid main() { c = vec4(gl_FrontFacing ? 0.3 : 0.6, 0.0, 0.0, 1.0); }\n', 'front', 'constant'),
    'float_compare': (HEAD + 'void main() { if (col.x >= 0.5) c = col; else c = col.bgra; }\n', 'float compare', 'E23.4'),   # s2: < and > compile now (op10605 cc 3 / 7); >= stays refused
    'bad_glsl': ('#version 450\nvoid main() { this is not glsl }\n', 'glslang', ''),
    'no_version': ('layout(location = 0) out vec4 c;\nvoid main() { c = vec4(1.0); }\n', '#version', ''),
}


def compile_src(name, text, fmt='rgba8_unorm'):
    SCRATCH.mkdir(parents=True, exist_ok=True)
    p = SCRATCH / ('refuse_%s.frag' % name)
    p.write_text(text)
    return C.compile_fragment(str(p), fmt, str(SCRATCH / 'refused' / name), name=name)


@pytest.mark.parametrize('name', sorted(CASES))
def test_refusal_message(frag_bin, name):
    text, *needles = CASES[name]
    with pytest.raises(C.Refused) as e:
        compile_src(name, text)
    msg = str(e.value)
    for n in needles:
        assert n in msg, (name, msg)
    assert not (SCRATCH / 'refused' / name).exists() or not list((SCRATCH / 'refused' / name).glob('*.rec.bin')), 'a refused compile writes no record'


@pytest.mark.parametrize('fmt', ['rgba16f', 'rgba32f', 'rg11b10f', 'nonsense'])   # gaps item 4: bgra8 / snorm / srgb / r8 / rg8 now have rows
def test_formats_without_a_table_row_are_refused(frag_bin, fmt):
    with pytest.raises(C.Refused, match='render target format'):
        C.compile_fragment(str(GLSL / 'fs_vary.frag'), fmt, str(SCRATCH / 'refused' / 'fmt'), name='fmt')


def test_the_vertex_subcommand_refuses_a_uniform_buffer_with_q27_1(frag_bin, capsys, tmp_path):
    p = tmp_path / 'v.vert'
    p.write_text('#version 450\nlayout(binding = 1) uniform U { vec4 s; } u;\nlayout(location = 0) in vec4 pos;\nvoid main() { gl_Position = pos * u.s; }\n')
    assert C.main(['vertex', str(p), '--rt-format', 'rgba8_unorm', '-o', str(tmp_path / 'v')]) == 1
    assert 'Q27.1' in capsys.readouterr().err


def test_cli_returns_1_and_writes_nothing_on_refusal(frag_bin, tmp_path, capsys):
    p = tmp_path / 'tex.frag'
    p.write_text(CASES['texture'][0])
    out = tmp_path / 'o'
    assert C.main(['fragment', str(p), '--rt-format', 'rgba8_unorm', '-o', str(out)]) == 1
    assert 'error: unsupported' in capsys.readouterr().err and not out.exists()

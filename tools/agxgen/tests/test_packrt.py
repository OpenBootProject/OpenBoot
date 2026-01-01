# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""One runtime for every generated module (packrt.py): shared helper classes, both import styles."""
import os
import subprocess
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(AGXGEN))
import packrt  # noqa: E402
from gen import agx3_pack as P, agx3_user_pack as U, agx3_desc_pack as D  # noqa: E402

HELPERS = ('Sym', 'RawFloat', 'Reloc', 'GapError', 'UnresolvedSymbol')


def test_helpers_are_the_runtime_classes():
    for mod in (P, U, D):
        for n in HELPERS:
            assert getattr(mod, n) is getattr(packrt, n), (mod.__name__, n)
        for cls in mod.STRUCTS.values():
            assert issubclass(cls, packrt.Struct)


def test_sym_of_one_module_equals_sym_of_another():
    assert P.Sym('D0', 16) == U.Sym('D0', 16) == D.Sym('D0', 16)
    assert hash(P.Sym('D0', 16)) == hash(D.Sym('D0', 16))
    s = U.Sym('D4', 0x20)
    o = P.PppPair(record=s)           # a symbol made by the user module packs in a struct of the cmd module
    assert o.pack({'D4': 0x1000_0000}) == P.PppPair(record=0x1000_0020).pack()
    assert o.relocs[0].sym == s


def _run(code, cwd, path):
    env = dict(os.environ, PYTHONPATH=path, PYTHONDONTWRITEBYTECODE='1')
    r = subprocess.run([sys.executable, '-c', code], cwd=cwd, env=env, capture_output=True, text=True)
    assert r.returncode == 0, r.stderr
    return r.stdout.strip()


MIX = '''
import sys
{first}
{second}
import packrt
print(a.Sym is b.Sym is packrt.Sym, a.Sym('R', 1) == b.Sym('R', 1))
'''


def test_package_import_from_repo_root():
    out = _run('import tools.agxgen.gen.agx3_desc_pack as a, tools.agxgen.gen.agx3_pack as b\n'
               'import tools.agxgen.packrt as r\nprint(a.Sym is b.Sym is r.Sym, a.Sym("R", 1) == b.Sym("R", 1))', REPO, REPO + os.pathsep + AGXGEN)
    assert out == 'True True'


def test_both_import_styles_in_one_process_share_one_sym():
    for first, second in (('import tools.agxgen.gen.agx3_pack as a', 'from gen import agx3_desc_pack as b'),
                          ('from gen import agx3_pack as a', 'import tools.agxgen.gen.agx3_desc_pack as b')):
        out = _run(MIX.format(first=first, second=second), REPO, REPO + os.pathsep + AGXGEN)
        assert out == 'True True', (first, second, out)

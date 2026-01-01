# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S7 item 6: meson.build (standalone, built out of tree against ./scratch/agx3c-build/mesa) and meson.mesa.build (for the move into a Mesa tree; not testable here) list every source file;
the standalone project configures and builds, and its binaries give the same listings as the Makefile build."""
import os
import re
import shutil
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
VENV = Path('./scratch/agx3c-venv/bin')
BUILD = Path('./scratch/agx3c-scratch-s7/pytest/meson-build')
MESA_BUILD = Path('./scratch/agx3c-build/mesa')
OUT = Path(os.environ.get('OUT', './scratch/agx3c-build/agx3c'))


def listed(path):
    return set(re.findall(r"'((?:be|kernels|nir)/[A-Za-z0-9_]+\.c)'", path.read_text()))


def test_meson_files_cover_every_source():
    srcs = {str(p.relative_to(ROOT)) for d in ('be', 'kernels', 'nir') for p in (ROOT / d).glob('*.c')}
    for f in ('meson.build', 'meson.mesa.build'):
        assert listed(ROOT / f) == srcs, (f, sorted(srcs ^ listed(ROOT / f)))


@pytest.mark.skipif(not (VENV / 'meson').exists() or not (MESA_BUILD / 'agx3c_flags.mk').exists() or not (OUT / 'agx3c').exists(), reason='venv / Mesa build / Makefile build absent')
def test_standalone_build_out_of_tree_and_same_output():
    env = dict(os.environ, PATH=str(VENV) + os.pathsep + os.environ['PATH'], PYTHONDONTWRITEBYTECODE='1')
    if BUILD.exists():
        shutil.rmtree(BUILD)
    r = subprocess.run(['meson', 'setup', str(BUILD), str(ROOT), '-Dmesa_build=%s' % MESA_BUILD, '-Dmesa_src=./scratch/mesa'], capture_output=True, text=True, env=env)
    assert r.returncode == 0, r.stdout[-800:] + r.stderr[-800:]
    r = subprocess.run(['ninja', '-C', str(BUILD)], capture_output=True, text=True, env=env)
    assert r.returncode == 0, r.stdout[-1500:] + r.stderr[-800:]
    assert (BUILD / 'agx3c').exists() and (BUILD / 'agx3c_dump').exists()
    for k, flags in (('k03', []), ('k11', []), ('k24', []), ('k09', ['--peephole=all'])):
        a, b = BUILD / 'o1', BUILD / 'o2'
        subprocess.run([str(BUILD / 'agx3c'), 'compile', k, '--out', str(a), '--seeds', '2', *flags], check=True, capture_output=True, env=env)
        subprocess.run([str(OUT / 'agx3c'), 'compile', k, '--out', str(b), '--seeds', '2', *flags], check=True, capture_output=True, env=env)
        assert (a / (k + '.agx3s')).read_bytes() == (b / (k + '.agx3s')).read_bytes()
        assert (a / (k + '.json')).read_bytes() == (b / (k + '.json')).read_bytes()

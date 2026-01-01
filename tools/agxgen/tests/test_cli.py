# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""package hygiene: every module imports as tools.agxgen.<name> from the repo root, and `python3 -m tools.agxgen <cmd>` forwards to the module CLIs."""
import glob
import os
import subprocess
import sys

import pytest

import scenecache

HERE = os.path.dirname(os.path.abspath(__file__))
AGXGEN = os.path.dirname(HERE)
REPO = os.path.dirname(os.path.dirname(AGXGEN))
MODULES = sorted(os.path.basename(p)[:-3] for p in glob.glob(os.path.join(AGXGEN, '*.py')) if not os.path.basename(p).startswith('__'))
R2_T0 = os.path.join(scenecache.ROOTS['3'], 'r2_t0')
needs_scene = pytest.mark.skipif(not os.path.isdir(R2_T0), reason='corpus 3 absent')


def run(args, cwd=REPO, env_extra=None):
    env = {k: v for k, v in os.environ.items() if k not in ('PYTHONPATH', 'AGXGEN_CORPORA', 'AGXGEN_ALL_CORPORA')}
    env.update(env_extra or {})
    env['PYTHONDONTWRITEBYTECODE'] = '1'
    return subprocess.run([sys.executable] + args, cwd=cwd, env=env, capture_output=True, text=True)


@pytest.mark.parametrize('name', MODULES)
def test_module_imports_as_package_from_repo_root(name):
    r = run(['-c', 'import tools.agxgen.%s' % name])
    assert r.returncode == 0, r.stderr


def test_help_and_unknown_command():
    r = run(['-m', 'tools.agxgen', '--help'])
    assert r.returncode == 0 and 'decode-stream' in r.stdout and 'container info' in r.stdout and 'diff' in r.stdout
    assert run(['-m', 'tools.agxgen']).returncode == 2
    r = run(['-m', 'tools.agxgen', 'nosuchcmd'])
    assert r.returncode == 2 and 'unknown command' in r.stderr


def test_genpack_forwards():
    r = run(['-m', 'tools.agxgen', 'genpack', '--check', os.path.join(AGXGEN, 'agx3_user.xml')])
    assert r.returncode == 0 and 'OK' in r.stdout


@needs_scene
@pytest.mark.parametrize('cmd,script', [('decode-stream', 'stream.py'), ('decode-submit', 'userblock.py'), ('decode-desc', 'desc.py')])
def test_decode_commands_equal_the_module_scripts(cmd, script):
    a = run(['-m', 'tools.agxgen', cmd, R2_T0])
    b = run([os.path.join(AGXGEN, script), R2_T0], cwd=AGXGEN)
    assert a.returncode == 0 and b.returncode in (0, None) and a.stdout == b.stdout and a.stdout.strip()


SETS = sorted(glob.glob('./scratch/agxcap-m5-2026-11-21/replay14/*.rpl'))[:1]


@pytest.mark.skipif(not SETS, reason='replay sets absent')
def test_container_info():
    r = run(['-m', 'tools.agxgen', 'container', 'info', SETS[0]])
    assert r.returncode == 0 and 'segments' in r.stdout and 'sites by kind' in r.stdout
    assert run(['-m', 'tools.agxgen', 'container']).returncode == 2


@needs_scene
def test_coverage_command_equals_the_module_script():
    a = run(['-m', 'tools.agxgen', 'coverage', R2_T0])
    b = run([os.path.join(AGXGEN, 'coverage.py'), R2_T0], cwd=AGXGEN)
    assert a.returncode == 0 and a.stdout == b.stdout and 'total' in a.stdout


@pytest.mark.parametrize('cmd', ['unknowns', 'inventory'])
def test_argparse_commands_forward(cmd):
    r = run(['-m', 'tools.agxgen', cmd, '--help'])
    assert r.returncode == 0 and 'usage:' in r.stdout

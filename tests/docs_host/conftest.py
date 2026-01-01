# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
import shutil
import sys
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, str(ROOT / "tools" / "docs"))
SAMPLE = Path(__file__).resolve().parent / "sample-src"


@pytest.fixture
def sample_src(tmp_path):
    dst = tmp_path / "src"
    shutil.copytree(SAMPLE, dst)
    return dst


@pytest.fixture
def site(tmp_path, sample_src):
    import build
    out = tmp_path / "site"
    build.build(sample_src, out, "dev")
    return out


@pytest.fixture
def facts(tmp_path):
    d = tmp_path / "facts"
    d.mkdir()
    (d / "code.c").write_text("#define REG 0x4d\n#define WIN 0x1000\n")
    return d

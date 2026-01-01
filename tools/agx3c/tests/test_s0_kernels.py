# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""S0: NIR test kernels k01..k12 and the differential check (design D2/D6).

Builds tools/agx3c through its Makefile (needs the Mesa build from build-mesa.sh) and runs
`agx3c_dump`. Skips with the reason if the Mesa build is absent.
"""
import json
import os
import re
import subprocess
from pathlib import Path

import pytest

ROOT = Path(__file__).resolve().parent.parent
MESA_BUILD = Path(os.environ.get("MESA_BUILD", "./scratch/agx3c-build/mesa"))
OUT = Path(os.environ.get("OUT", "./scratch/agx3c-build/agx3c"))
KERNELS = ["k%02d" % i for i in range(1, 13)]
NSEEDS = 200


def _need_mesa():
    if not MESA_BUILD.is_dir():
        pytest.skip("Mesa build %s absent: run tools/agx3c/build-mesa.sh" % MESA_BUILD)
    if not (MESA_BUILD / "agx3c_flags.mk").is_file():
        pytest.skip("%s/agx3c_flags.mk missing: run tools/agx3c/build-mesa.sh" % MESA_BUILD)


@pytest.fixture(scope="session")
def dump():
    _need_mesa()
    env = dict(os.environ, MESA_BUILD=str(MESA_BUILD), OUT=str(OUT), PYTHONDONTWRITEBYTECODE="1")
    r = subprocess.run(["make", "-C", str(ROOT)], env=env, capture_output=True, text=True)
    assert r.returncode == 0, "make failed:\n" + r.stdout + r.stderr
    return OUT / "agx3c_dump"


def _run(dump, *args, env=None):
    return subprocess.run([str(dump), *args], capture_output=True, text=True,
                          env=dict(os.environ, **(env or {})))


def test_list_has_twelve_kernels(dump):
    r = _run(dump, "list")
    assert r.returncode == 0
    names = [l.split()[0] for l in r.stdout.splitlines()]
    assert names[:12] == KERNELS and names[12:] == ["k%02d" % i for i in range(13, 31)]      # S5 appended k13..k22, S6 k23..k30


@pytest.mark.parametrize("k", KERNELS)
def test_differential(dump, k):
    """C reference == NIR evaluation (raw and lowered) == NIR constant folding (k01..k07)."""
    r = _run(dump, "check", k, "--seeds", str(NSEEDS))
    assert r.returncode == 0, r.stdout + r.stderr
    assert "%d seeds x 64 lanes" % NSEEDS in r.stdout
    assert "FAIL" not in r.stdout
    n_pass = len(re.findall(r"^\s+PASS", r.stdout, re.M))
    assert n_pass == (4 if int(k[1:]) <= 7 else 2), r.stdout


@pytest.mark.parametrize("k", KERNELS)
def test_nir_validates_and_prints(dump, k):
    """Every pass of the stage-1 pipeline is followed by nir_validate (abort on failure)."""
    r = _run(dump, "nir", k, env={"AGX3C_VERBOSE": "1"})
    assert r.returncode == 0, r.stderr
    assert "after the stage-1 pipeline" in r.stdout
    assert "nir_lower_vars_to_ssa" in r.stderr and "opt_loop" in r.stderr
    low = r.stdout.split("after the stage-1 pipeline")[1]
    # D3: scalar ALU only, and no variables left
    assert "load_deref" not in low and "store_deref" not in low
    assert not re.search(r"\b32x[2-4]\s+%\d+ = (iadd|imul|ixor|ior|iand|ishl|ushr|ishr)\b", low)


def test_reference_mutation_is_caught(dump):
    """The check must fail when the reference is wrong (guards against a vacuous comparison)."""
    r = _run(dump, "check", "k07", "--seeds", "5", env={"AGX3C_MUTATE_REF": "1"})
    assert r.returncode == 1
    assert r.stdout.count("FAIL") == 4


def test_json_dump(dump, tmp_path):
    r = _run(dump, "json", "all", "--out", str(tmp_path), "--seeds", "16")
    assert r.returncode == 0, r.stderr
    for k in KERNELS:
        d = json.loads((tmp_path / (k + ".json")).read_text())
        assert d["name"] == k and d["grid"] == [1, 1, 1] and d["local"] == [64, 1, 1]
        assert len(d["seeds"]) == 16
        s = d["seeds"][0]
        assert len(s["inp"]) == d["nin"] and len(s["expw"]) == d["nout"]
        assert (("xin" in s) == (d["nbuf"] > 2))
        assert all(0 <= w < 2 ** 32 for w in s["inp"] + s["expw"])
        assert (tmp_path / (k + ".nir")).stat().st_size > 0
        assert (tmp_path / (k + ".raw.nir")).stat().st_size > 0
    # k08 keeps the sentinel where the store is masked off
    d = json.loads((tmp_path / "k08.json").read_text())
    assert any(w == 0xDEADBEEF for s in d["seeds"] for w in s["expw"])
    # k01: out == in
    d = json.loads((tmp_path / "k01.json").read_text())
    assert d["seeds"][3]["expw"] == d["seeds"][3]["inp"][:64]


def test_glsl_spirv_nir_example(dump):
    """Optional path: GLSL compute -> SPIR-V -> spirv_to_nir, same differential check."""
    import shutil
    if shutil.which("glslangValidator") is None:
        pytest.skip("glslangValidator not installed (glslang-tools)")
    env = dict(os.environ, MESA_BUILD=str(MESA_BUILD), OUT=str(OUT), PYTHONDONTWRITEBYTECODE="1")
    r = subprocess.run(["make", "-C", str(ROOT), "glsl"], env=env, capture_output=True, text=True)
    assert r.returncode == 0, r.stdout + r.stderr
    assert r.stdout.count("PASS") == 4 and "FAIL" not in r.stdout, r.stdout

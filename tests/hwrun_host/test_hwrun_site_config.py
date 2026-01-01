# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The installed Windows' ESP prefix and the write-authorisation phrase of tools/hw-run come from the site config file or the environment
(docs/hwrun-config.md: HWRUN_CONFIG, HWRUN_ESP_PREFIX, HWRUN_WRITE_AUTH); unset, the defaults are the maintainer's values."""
import os

import test_hwrun as T

DEFAULT_AUTH = "write-image opt-in authorised"


def fresh(monkeypatch, tmp_path, conf=None, **env):
    """load a new copy of hw-run with a private site config file (or none) and the given environment"""
    for k in ("HWRUN_ESP_PREFIX", "HWRUN_WRITE_AUTH"):
        monkeypatch.setenv(k, "x")      # registers the key with monkeypatch, so teardown restores "absent" even if the loader sets it
        monkeypatch.delenv(k)
    cfg = tmp_path / "hwrun.env"
    if conf is not None:
        cfg.write_text(conf)
    monkeypatch.setenv("HWRUN_CONFIG", str(cfg))
    for k, v in env.items():
        monkeypatch.setenv(k, v)
    mod = T.load("hwrun_cfg", T.TOOL / "hw-run")
    return mod


def test_defaults_are_unchanged(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path)
    assert m.ESP_PREFIX == "184DEB02" and m.WRITE_OWNER_AUTH == DEFAULT_AUTH
    assert m.INTERNAL_ESP.pattern == T.hw.INTERNAL_ESP.pattern and m.INTERNAL_PATH.pattern == T.hw.INTERNAL_PATH.pattern
    assert m.INTERNAL_ESP.search("PciRoot(0x0)/NVMe/HD(3,GPT,184DEB02-559C-4FF4-9451-DC8E645CAD76,0x1,0x2)")
    assert m.INTERNAL_PATH.search("x/HD(3,GPT,184deb02-d258")
    assert m.INTERNAL_ESP.search("HD(3,GPT,00000000-0000")      # the partition-3 clause stays whatever the prefix


def test_config_file_sets_both(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path, "# site\nHWRUN_ESP_PREFIX=AB12CD34\nHWRUN_WRITE_AUTH='lab opt-in'\n")
    assert m.ESP_PREFIX == "AB12CD34" and m.WRITE_OWNER_AUTH == "lab opt-in"
    assert m.INTERNAL_ESP.search("/HD(2,GPT,ab12cd34-0000") and not m.INTERNAL_ESP.search("/HD(2,GPT,184DEB02-0000")
    assert m.INTERNAL_PATH.search("GPT,AB12CD34") and not m.INTERNAL_PATH.search("GPT,184DEB02")


def test_environment_wins_over_the_file(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path, "HWRUN_ESP_PREFIX=AB12CD34\n", HWRUN_ESP_PREFIX="0F0F0F0F")
    assert m.ESP_PREFIX == "0F0F0F0F"


def test_prefix_is_matched_literally(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path, HWRUN_ESP_PREFIX="A.B")
    assert not m.INTERNAL_PATH.search("GPT,AXB")

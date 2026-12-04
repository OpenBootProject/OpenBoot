# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The optional ESP prefix hint and the write-authorisation phrase of tools/hw-run come from the site config file or the environment
(docs/hwrun-config.md: HWRUN_CONFIG, HWRUN_ESP_PREFIX, HWRUN_WRITE_AUTH). Unset, the ESP prefix is EMPTY (no disk constant in the tool): the ESP is learned from the
image's `boot: internal esp=` line and until then the check fails closed."""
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


def test_defaults_carry_no_disk_constant(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path)
    assert m.ESP_PREFIX == "" and m.WRITE_OWNER_AUTH == DEFAULT_AUTH
    ev = m.Events()
    assert not ev.esp_known
    # nothing known: every GPT hard-drive node not behind USB is the internal disk (fail closed), a stick is not
    assert ev.is_internal_device("PciRoot(0x0)/NVMe/HD(3,GPT,00000000-0000-0000-0000-000000000000,0x1,0x2)")
    assert ev.is_internal_device("PciRoot(0x0)/NVMe/HD(2,GPT,00000000-0000-0000-0000-000000000000,0x1,0x2)")
    assert not ev.is_internal_device("PciRoot(0x0)/USB(0x0,0x0)/HD(2,GPT,00000000-0000-0000-0000-000000000000,0x1,0x2)")
    assert not ev.internal_path_in("x/HD(3,GPT,184deb02-d258")


def test_the_esp_is_learned_from_the_boot_line(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path)
    ev = m.Events()
    ev.console(1.0, "[uptime 3.0] boot: internal esp=AB12CD34-0000-4000-8000-000000000001 part=5")
    assert "ab12cd34-0000-4000-8000-000000000001" in ev.esp_known and ev.esp_parts == {5}
    assert ev.is_internal_device("PciRoot(0x0)/NVMe/HD(5,GPT,AB12CD34-0000-4000-8000-000000000001,0x1,0x2)")
    assert ev.is_internal_device("PciRoot(0x0)/NVMe/HD(5,GPT,00000000-0000-4000-8000-000000000009,0x1,0x2)")   # the learned partition number
    assert not ev.is_internal_device("PciRoot(0x0)/NVMe/HD(2,GPT,00000000-0000-4000-8000-000000000009,0x1,0x2)")
    assert ev.internal_path_in("x/HD(5,GPT,ab12cd34-0000-4000")


def test_config_file_sets_both(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path, "# site\nHWRUN_ESP_PREFIX=AB12CD34\nHWRUN_WRITE_AUTH='lab opt-in'\n")
    assert m.ESP_PREFIX == "AB12CD34" and m.WRITE_OWNER_AUTH == "lab opt-in"
    ev = m.Events()
    assert ev.is_internal_device("/HD(2,GPT,ab12cd34-0000") and not ev.is_internal_device("/HD(2,GPT,184DEB02-0000")
    assert ev.internal_path_in("GPT,AB12CD34") and not ev.internal_path_in("GPT,184DEB02")


def test_environment_wins_over_the_file(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path, "HWRUN_ESP_PREFIX=AB12CD34\n", HWRUN_ESP_PREFIX="0F0F0F0F")
    assert m.ESP_PREFIX == "0F0F0F0F"


def test_prefix_is_matched_literally(monkeypatch, tmp_path):
    m = fresh(monkeypatch, tmp_path, HWRUN_ESP_PREFIX="A.B")
    assert not m.Events().internal_path_in("GPT,AXB")

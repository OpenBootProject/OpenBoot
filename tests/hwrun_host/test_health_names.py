# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The file a health read is saved under (hw-run read_health): the first use of a command keeps the name it always had, a repeat gets -2, -3, so a gate that
reads the same command twice (the integrated-object claim gate reads `cpuperf` before and after) finds both. No hardware."""
import test_hwrun as T

hw = T.hw


def test_a_repeated_command_gets_a_numbered_file():
    assert hw.health_file_names(["cpuperf", "input", "cpuperf"]) == ["health-cpuperf.txt", "health-input.txt", "health-cpuperf-2.txt"]


def test_words_of_a_command_are_joined_with_a_dash_and_repeat_too():
    assert hw.health_file_names(["cpuperf cppc", "cpuperf cppc"]) == ["health-cpuperf-cppc.txt", "health-cpuperf-cppc-2.txt"]


def test_third_use_is_numbered_3():
    assert hw.health_file_names(["cpuperf"] * 3) == ["health-cpuperf.txt", "health-cpuperf-2.txt", "health-cpuperf-3.txt"]


def test_a_numbered_name_a_caller_asked_for_is_not_taken_twice():
    # `cpuperf 2` is saved as health-cpuperf-2.txt: the repeat of `cpuperf` must not overwrite it
    assert hw.health_file_names(["cpuperf", "cpuperf 2", "cpuperf"]) == ["health-cpuperf.txt", "health-cpuperf-2.txt", "health-cpuperf-3.txt"]


def test_every_name_of_a_run_is_distinct():
    names = hw.health_file_names(["info", "nvme", "el2cpus", "cpuperf", "cpuperf cppc", "cpuperf", "cpuperf cppc", "info"])
    assert len(set(names)) == len(names)

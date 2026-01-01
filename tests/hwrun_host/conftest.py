# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Every host test of tools/hw-run gets its own machine-state file (the record of the last known state of the M5 that the next run reads): a test must never write the
real one, which another run on this build server may be about to read."""
import pytest


@pytest.fixture(autouse=True)
def private_machine_state(tmp_path_factory, monkeypatch):
    monkeypatch.setenv("HWRUN_STATE_FILE", str(tmp_path_factory.mktemp("machine-state") / "machine-state.json"))


@pytest.fixture(autouse=True)
def no_real_os_probe(monkeypatch):
    """The guard before a reboot probes the internal Windows (TCP 22): no host test may do that for real. Nothing answers by default (a test that wants the Windows up sets Run.os_probe itself)."""
    import test_hwrun as T
    monkeypatch.setattr(T.hw.Run, "os_probe", staticmethod(lambda host, port: (False, "ConnectionRefusedError: faked, nothing answers")))


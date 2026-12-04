# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Durable resume state: which install stages already ran and what stage 1 created, so a re-run never partitions twice.

The file lives at a fixed absolute path (root only, 0600); tests and lab runs override it with `OB_STATE` or an explicit
argument. Every write goes to a temporary file, is fsynced, renamed over the old file, and the directory is fsynced, so
the state on disk is always a complete old or a complete new one.
"""
import json
import os

STAGES = ("partitioned", "stub_built", "slot_filled", "esp_prepared", "step2_written")
DEFAULT_PATH = "/Library/Application Support/OpenBoot/state.json"


class StateError(Exception):
    pass


def default_path() -> str:
    return os.environ.get("OB_STATE") or DEFAULT_PATH


def load(path: str) -> dict:
    try:
        st = os.stat(path)
        with open(path) as f:
            s = json.load(f)
    except FileNotFoundError:
        return {}
    except (OSError, ValueError) as e:
        raise StateError("state file %s is unreadable (%s); not guessing" % (path, e))
    if st.st_mode & 0o077:
        raise StateError("state file %s is accessible to others (mode %o); expected 0600" % (path, st.st_mode & 0o777))
    if not isinstance(s, dict):
        raise StateError("state file %s does not hold an object" % path)
    return s


def save(path: str, s: dict) -> None:
    """Atomic and durable: tmp file (0600) -> fsync -> rename -> fsync of the directory."""
    d = os.path.dirname(os.path.abspath(path))
    os.makedirs(d, mode=0o700, exist_ok=True)
    tmp = path + ".tmp"
    fd = os.open(tmp, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o600)
    try:
        with os.fdopen(fd, "w") as f:
            json.dump(s, f, sort_keys=True)
            f.flush()
            os.fsync(f.fileno())
    except BaseException:
        try:
            os.unlink(tmp)
        except OSError:
            pass
        raise
    os.replace(tmp, path)
    dfd = os.open(d, os.O_RDONLY)
    try:
        os.fsync(dfd)
    finally:
        os.close(dfd)


def mark(path: str, stage: str, **kw) -> dict:
    s = load(path)
    s[stage] = True
    s.update(kw)
    save(path, s)
    return s


def update(path: str, **kw) -> dict:
    s = load(path)
    s.update(kw)
    save(path, s)
    return s

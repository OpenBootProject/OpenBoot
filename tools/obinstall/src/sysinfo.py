# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Machine facts for the installer. Pure parsers plus collect(run) with an injected runner."""
import re
import subprocess
import sys
from dataclasses import dataclass
from typing import Callable, Optional

try:
    import tomllib
except ImportError:  # pragma: no cover
    tomllib = None


class Refused(Exception):
    """The installer refuses to continue; the message is shown to the user."""


@dataclass(frozen=True)
class SysInfo:
    model: str
    chip_id: int
    board_id: int
    macos: str
    sfr: str
    console_user: str
    on_ac: bool
    filevault: bool
    chosen_preboot_uuid: str


def _text(run, argv):
    r = run(argv, capture_output=True)
    out = r.stdout
    return out.decode("utf-8", "replace") if isinstance(out, (bytes, bytearray)) else out


def parse_hex(s: str) -> int:
    return int(s.strip(), 16)


def collect(run: Callable = subprocess.run) -> SysInfo:
    """Facts come from sysctl, sw_vers, ioreg, pmset and fdesetup; nothing here writes."""
    model = _text(run, ["sysctl", "-n", "hw.model"]).strip()
    macos = _text(run, ["sw_vers", "-productVersion"]).strip()
    chosen = _text(run, ["ioreg", "-p", "IODeviceTree", "-l", "-n", "chosen"])
    m = re.search(r'"chip-id"\s*=\s*<([0-9a-fA-F]+)>', chosen)
    chip = _le_cell(m.group(1)) if m else 0
    m = re.search(r'"board-id"\s*=\s*<([0-9a-fA-F]+)>', chosen)
    board = _le_cell(m.group(1)) if m else 0
    uuid = parse_running_group(chosen)
    sfr = _text(run, ["sw_vers", "-productVersionExtra"]).strip()
    user = _text(run, ["stat", "-f", "%Su", "/dev/console"]).strip()
    batt = _text(run, ["pmset", "-g", "batt"])
    fde = _text(run, ["fdesetup", "status"])
    return SysInfo(model, chip, board, macos, sfr, user, "AC Power" in batt, "FileVault is On" in fde, uuid)


def parse_running_group(chosen_text: str) -> str:
    """The volume group the Mac is running from: `/chosen apfs-preboot-uuid` (equals boot-uuid), "" when absent.
    `bless --getBoot` is not this: it reports the NVRAM default."""
    m = re.search(r'"apfs-preboot-uuid"\s*=\s*<?"?([0-9A-Fa-f-]{36})', chosen_text)
    return m.group(1).upper() if m else ""


def running_group(run: Callable = subprocess.run) -> str:
    return parse_running_group(_text(run, ["ioreg", "-p", "IODeviceTree", "-l", "-n", "chosen"]))


def _le_cell(hexstr: str) -> int:
    """ioreg prints a device-tree cell as little-endian bytes."""
    b = bytes.fromhex(hexstr)
    return int.from_bytes(b, "little")


def load_device(path: str) -> dict:
    if tomllib is None:  # Python < 3.11 (the system Python of macOS 27.3 is 3.9.6): the installer runs on its bundled runtime only
        raise Refused("this Python (%d.%d) has no tomllib; run the installer through install.sh of a release tarball, "
                      "which uses its bundled Python" % sys.version_info[:2])
    with open(path, "rb") as f:
        return tomllib.load(f)


def check_device(si: SysInfo, desc: dict, model: str = "Mac17,8") -> None:
    """Refuse anything but the described board."""
    d = desc["device"]
    if si.model != model or si.chip_id not in d["chip_ids"] or si.board_id not in d["board_ids"]:
        raise Refused("unsupported machine: %s chip 0x%x board 0x%x" % (si.model, si.chip_id, si.board_id))

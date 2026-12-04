# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The NVRAM `boot-volume` value and the running volume group (pure parsers plus two read-only readers).

Measured on macOS 27.3 (Mac17,8):
  * `nvram boot-volume` by name fails ("data was not found"); only `nvram -p` lists the variable.
  * value: `EF57347C-0000-AA11-AA11-00306543ECAC:<PART>:<VG>`. <PART> is the APFS container's GPT unique GUID with its first three
    fields byte swapped (0AE424F0-3219-4E36-... is stored F024E40A-1932-364E-...); <VG> is the volume group id as is.
  * `bless --getBoot` reports this NVRAM default, i.e. OpenBoot's group, not the running one. The running volume group is
    `/chosen apfs-preboot-uuid` (`sysinfo.running_group`).
"""
import re
import uuid
from typing import NamedTuple, Optional

APPLE_BOOT_GUID = "EF57347C-0000-AA11-AA11-00306543ECAC"
_UUID = r"[0-9A-Fa-f]{8}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{4}-[0-9A-Fa-f]{12}"
_VALUE = re.compile(r"^(%s):(%s):(%s)$" % (_UUID, _UUID, _UUID))


class BootVolume(NamedTuple):
    part_guid: str  # GPT unique GUID of the container's partition, text order (what `diskutil info` shows as DiskUUID)
    vgid: str


def swap_guid(g: str) -> str:
    """First three GUID fields byte swapped (the mixed-endian form); its own inverse."""
    return str(uuid.UUID(bytes_le=uuid.UUID(g).bytes)).upper()


def parse_value(v: str) -> Optional[BootVolume]:
    m = _VALUE.match(v.strip())
    if not m or m.group(1).upper() != APPLE_BOOT_GUID:
        return None
    return BootVolume(swap_guid(m.group(2)), m.group(3).upper())


def parse_nvram_p(text: str, name: str = "boot-volume") -> Optional[BootVolume]:
    """The value of variable `name` from `nvram -p` output (`name<TAB>value` lines), None when absent or not of this form.
    The name must match the whole key: `upgrade-boot-volume` is another variable."""
    for line in text.splitlines():
        key, sep, val = line.partition("\t")
        if sep and key == name:
            return parse_value(val)
    return None


def read_boot_volume(run, name: str = "boot-volume") -> Optional[BootVolume]:
    """`nvram -p` (never `nvram <name>`); None when the command fails or the variable is absent."""
    r = run(["nvram", "-p"], capture_output=True)
    if r.returncode != 0:
        return None
    out = r.stdout.decode("utf-8", "replace") if isinstance(r.stdout, (bytes, bytearray)) else r.stdout
    return parse_nvram_p(out, name)

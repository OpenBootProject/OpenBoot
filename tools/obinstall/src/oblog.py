# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""Read-only reader of the OBLLLOG partition for `obinstall verify`.

The partition is found by its unique GUID (devmap, fresh `diskutil info` per call, never a remembered device name) and
read raw from its start with `dd`, at most CAP_BLOCKS blocks (the log is a small file near the start of the partition).
The newest boot block is the text from the LAST `obslot:` line on: every boot prints that line first. Nothing is written."""
import os
import subprocess
import sys

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import devmap  # noqa: E402

BLOCK = 4096
CAP_BLOCKS = 1024  # 4 MiB
MARK = "obslot: id="
DISK_MAGIC = (0x4f424c4c4449534b).to_bytes(8, "little")  # "OBLLDISK" as the boot object stores it (lifeline_exfat.c)
DISK_HDR = 0x40  # magic, capacity, write_off, generation, crc32, flags, then data[]


class OblogError(Exception):
    pass


def newest_block(text):
    """The text from the last `obslot: id=` line (at a line start) on; the later `obslot: sideload-shadow` line does not count; "" when there is none. NUL padding is dropped."""
    text = text.replace("\0", "\n")
    i = text.rfind(MARK)
    while i > 0 and text[i - 1] not in "\r\n":
        i = text.rfind(MARK, 0, i)
    return text[i:] if i >= 0 else ""


def read_newest_block(log_guid, run=subprocess.run, whole="disk0", cap_blocks=CAP_BLOCKS):
    """The newest boot block of the OBLLLOG partition whose unique GUID is `log_guid` (text or 16 raw GPT bytes). Raises OblogError."""
    try:
        dev = devmap.resolve(log_guid, run, whole)
    except devmap.DevmapError as e:
        raise OblogError("log partition not found: %s" % e)
    r = run(["dd", "if=/dev/r%s" % dev, "bs=%d" % BLOCK, "count=%d" % cap_blocks], capture_output=True)
    if r.returncode != 0:
        raise OblogError("raw read of %s failed" % dev)
    return newest_block(_data((r.stdout or b"")).decode("utf-8", "replace"))


def _data(raw):
    """data[:write_off] of an OBLLDISK image when the raw read starts with its header (stale bytes after write_off are dropped);
    the raw bytes otherwise (the plain log file of an exFAT partition)."""
    if raw[:8] == DISK_MAGIC and len(raw) >= DISK_HDR:
        write_off = int.from_bytes(raw[16:24], "little")
        return raw[DISK_HDR:DISK_HDR + write_off]
    return raw

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The NVRAM namespace of OpenBoot's variables.

macOS 27.3 keeps a variable of a non-Apple GUID out of `nvram -p` / `-xp` (measured on the Mac17,8), and a bare name is the Apple
GUID's. So every ob-* variable is read, written and deleted by its full `GUID:name` key, never found by scanning the listing."""

import os


def _load():
    guid, names = None, []
    with open(os.path.join(os.path.dirname(os.path.abspath(__file__)), "nvvars.txt")) as f:
        for line in f:
            line = line.strip()
            if not line or line.startswith("#"):
                continue
            if line.startswith("guid "):
                guid = line.split()[1]
            else:
                names.append(line)
    return guid, tuple(names)


NV_GUID, KNOWN_NAMES = _load()  # nvvars.txt is also read by tools/obinstall/gates/lib.sh


def key(name):
    """Bare ob-* names get the OpenBoot GUID; a name that already carries a GUID is left alone."""
    return name if ":" in name else "%s:%s" % (NV_GUID, name)

# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
"""The NVRAM namespace of OpenBoot's variables.

macOS 27.3 keeps a variable of a non-Apple GUID out of `nvram -p` / `-xp` (measured on the Mac17,8), and a bare name is the Apple
GUID's. So every ob-* variable is read, written and deleted by its full `GUID:name` key, never found by scanning the listing."""

NV_GUID = "FD403708-AA82-4678-8ABD-058176114E5A"


def key(name):
    """Bare ob-* names get the OpenBoot GUID; a name that already carries a GUID is left alone."""
    return name if ":" in name else "%s:%s" % (NV_GUID, name)

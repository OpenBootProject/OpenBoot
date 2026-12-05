// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* host stub of <guiddef.h> for win/gpu/agxkmd/sys/agxsys_ioctl.h (test_scancap.c): the GUIDs are not needed */
#ifndef HOST_GUIDDEF_H
#define HOST_GUIDDEF_H
#define DEFINE_GUID(name, ...) enum { name##_host_unused }
#endif

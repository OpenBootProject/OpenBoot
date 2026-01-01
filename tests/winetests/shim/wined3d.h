// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* shim: only what d3d11.c needs from wine/wined3d.h */
#ifndef WINETESTS_SHIM_WINED3D_H
#define WINETESTS_SHIM_WINED3D_H
enum wined3d_renderer { WINED3D_RENDERER_AUTO, WINED3D_RENDERER_VULKAN, WINED3D_RENDERER_OPENGL, WINED3D_RENDERER_NO3D };
#endif

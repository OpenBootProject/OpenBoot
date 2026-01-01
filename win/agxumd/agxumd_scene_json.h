// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_scene_json.h - the scene struct (agxumd_scene.h) written as the build scene of agxgen: format "agxgen-buildscene", version 1 (tools/agxgen/bscene.py,
 * README.md section "Build scene format").  It is the interchange of the parity gate: the same JSON is built by Python into a replay container and the C generator's
 * output must equal it byte for byte.  Exactly the keys of format v1, no extra field; the format is closed, so whatever it cannot carry is REFUSED with a reason.
 * Portable C (libc), no Windows headers.
 *
 * What the writer needs beyond the struct comes in through the context: the bytes of the vertex / index buffers (the scene holds their GPU VAs only), the name the
 * scene's shaders have in the shader table of the parity run (the struct holds the shader KEYS = FNV-1a of the bytes the runtime handed over), and the set name.
 *
 * Mapping decisions (each is a statement about the format, found in bscene.py):
 *   - the format has ONE pipeline.  A pass whose draws use several pipeline objects is written when they agree in every respect but identity; the depth-stencil state
 *     OBJECTS are numbered by pipeline object (pipeline.depth_states[k] = pipeline k of the pass, draw.depth_state = its pipeline index): a draw that names another
 *     pipeline than the draw before is a state change in the stream even when the contents are equal (the batch's depth scenes do exactly that).
 *   - load / store: only "clear" / "store" exist.  A target that is loaded, or a depth target whose depth is not cleared, is refused.
 *   - the mip filter: the format has none / nearest / linear; the D3D12 point mip filter is written as "none" (texstate.py refuses "nearest": its hardware bits are
 *     unverified, AGX UNRESOLVED(mip-filter-nearest)).
 *   - the texture contents are the generator rule bscene.TEX_RULE ("texel8_pattern"); the writer checks every texel of every mip level the application uploaded
 *     against the rule and refuses other contents.
 *   - primitive_restart is written true for an indexed draw (the batch's scene says so; the builder ignores it for list topologies).
 */
#ifndef AGXUMD_SCENE_JSON_H
#define AGXUMD_SCENE_JSON_H

#include <stddef.h>
#include <stdint.h>
#include "agxumd_scene.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct agx_scene_json_ctx {
    const char *name;                                  /* "name" of the scene (also the container's name) */
    const char *why;                                   /* "why", NULL = null */
    void *user;
    /* copies len bytes at GPU VA va into out; 0 or -1 */
    int (*read)(void *user, uint64_t va, size_t len, void *out);
    /* the shader-table name of a shader key; NULL when unknown */
    const char *(*shader_name)(void *user, uint64_t key, int is_vertex);
} agx_scene_json_ctx;

/* Returns the JSON text (malloc'ed, NUL terminated, *len without the NUL), or NULL with a reason in why. */
char *agx_scene_to_json(const agx_scene *s, const agx_scene_json_ctx *c, size_t *len, char *why, size_t whycap);

#ifdef __cplusplus
}
#endif
#endif /* AGXUMD_SCENE_JSON_H */

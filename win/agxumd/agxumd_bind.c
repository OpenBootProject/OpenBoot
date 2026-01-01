// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_bind.c - see agxumd_bind.h */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agxumd_bind.h"
#include "agxumd_gg.h"

#ifdef AGXUMD_WITH_AGX3C
#include "agx3_binding.h"
typedef char bind_check_ps_[(AGX3_PS_CBV_SLOTS == AGX_BIND_PS_CBV_SLOTS && AGX3_PS_UNI_CBV(0) == AGX_BIND_PS_UNI_CBV(0) && AGX3_PS_UNI_CBV(1) == AGX_BIND_PS_UNI_CBV(1) && AGX3_PS_UNI_WORDS == AGX_BIND_PS_UNI_WORDS) ? 1 : -1];
typedef char bind_check_[(AGX3_VS_CBV_SLOTS == AGX_BIND_CBV_SLOTS && AGX3_VS_UNI_VBUF0 == AGX_BIND_UNI_VBUF0 && AGX3_VS_UNI_CBV(0) == AGX_BIND_UNI_CBV(0) &&
                          AGX3_VS_UNI_CBV(2) == AGX_BIND_UNI_CBV(2) && AGX3_VS_UNI_FIRST_VERTEX == AGX_BIND_UNI_FIRST_VERTEX && AGX3_VS_UNI_BASE_INSTANCE == AGX_BIND_UNI_BASE_INSTANCE &&
                          AGX3_PS_TEX_SLOT == 0u) ? 1 : -1];
#endif

static void blog(agx_bind_log_fn log, void *user, const char *fmt, ...)
{
    char buf[300];
    va_list ap;

    if (!log)
        return;
    va_start(ap, fmt);
    vsnprintf(buf, sizeof buf, fmt, ap);
    va_end(ap);
    log(user, buf);
}

static void cbv_take(agx_bind_layout *o, uint32_t reg, uint32_t param, uint32_t in_table, uint32_t off)
{
    o->cbv_param[reg] = param;
    o->cbv_in_table[reg] = in_table;
    o->cbv_offset[reg] = off;
    if (reg < AGX_BIND_PS_CBV_SLOTS) {      /* a root CBV / constants parameter is seen by both stages */
        o->pcbv_param[reg] = param;
        o->pcbv_in_table[reg] = in_table;
        o->pcbv_offset[reg] = off;
    }
}

uint32_t agx_bind_tex_limit(void)
{
    return AGX_BIND_TEX_SLOTS;
}

uint32_t agx_bind_analyze(const agx_bind_param *p, uint32_t n, agx_bind_layout *o, agx_bind_log_fn log, void *user)
{
    uint32_t i, k, r, toff;

    memset(o, 0, sizeof *o);
    for (i = 0; i < AGX_BIND_TEX_SLOTS; i++)
        o->srv_param[i] = o->smp_param[i] = AGX_BIND_NONE;
    for (i = 0; i < AGX_BIND_CBV_SLOTS; i++)
        o->cbv_param[i] = AGX_BIND_NONE;
    for (i = 0; i < AGX_BIND_PS_CBV_SLOTS; i++)
        o->pcbv_param[i] = AGX_BIND_NONE;
    o->srv0_param = o->smp0_param = AGX_BIND_NONE;
    for (i = 0; i < AGX_BIND_TEX_SLOTS; i++)
        o->srv_root[i] = AGX_BIND_NONE;
    for (i = 0; p && i < n; i++) {
        switch (p[i].kind) {
        case AGX_BIND_PARAM_CBV:
            if (p[i].space != 0 || p[i].shader_register >= AGX_BIND_CBV_SLOTS || (o->cbv_param[p[i].shader_register] != AGX_BIND_NONE || (p[i].shader_register < AGX_BIND_PS_CBV_SLOTS && o->pcbv_param[p[i].shader_register] != AGX_BIND_NONE))) {
                blog(log, user, "bind: root CBV (param %u, b%u space %u) is not served: the contract has b0..b2 of space 0, once each", i, p[i].shader_register, p[i].space);
                o->unsupported++;
            } else {
                cbv_take(o, p[i].shader_register, i, 0, 0);
            }
            break;
        case AGX_BIND_PARAM_TABLE: {
            const uint32_t vs_sees = p[i].vis == AGX_BIND_VIS_ALL || p[i].vis == AGX_BIND_VIS_VERTEX;
            const uint32_t ps_sees = p[i].vis == AGX_BIND_VIS_ALL || p[i].vis == AGX_BIND_VIS_PIXEL;

            if (!vs_sees && !ps_sees) {
                blog(log, user, "bind: table param %u: shader visibility %u (hull / domain / geometry / mesh) is not used by the draw path, the table is accepted and ignored", i, p[i].vis);
                if (i < 32)
                    o->ignored_param[i] = 1;
                break;
            }
            for (k = 0, toff = 0; k < p[i].nranges; toff = agx_bind_range_start(&p[i].ranges[k], toff) + p[i].ranges[k].num, k++) {
                const agx_bind_range *g = &p[i].ranges[k];
                const uint32_t rbase = agx_bind_range_start(g, toff);
                uint32_t bad_first = AGX_BIND_NONE, bad_last = 0, nbad = 0;

                if (g->space != 0) {
                    blog(log, user, "bind: table param %u range %u: register space %u is not served (space 0 only; D3D11On12 shader-interface ranges live in spaces 1 and 2)", i, k, g->space);
                    o->unsupported++;
                    continue;
                }
                switch (g->type) {
                case AGX_BIND_RANGE_CBV:
                    for (r = 0; r < g->num; r++) {
                        uint32_t reg = g->base_register + r, took = 0, off = rbase + r;

                        if (vs_sees) {
                            if (reg < AGX_BIND_CBV_SLOTS && o->cbv_param[reg] == AGX_BIND_NONE) {
                                o->cbv_param[reg] = i; o->cbv_in_table[reg] = 1; o->cbv_offset[reg] = off;
                                took = 1;
                            }
                        }
                        if (ps_sees) {
                            if (reg < AGX_BIND_PS_CBV_SLOTS && o->pcbv_param[reg] == AGX_BIND_NONE) {
                                o->pcbv_param[reg] = i; o->pcbv_in_table[reg] = 1; o->pcbv_offset[reg] = off;
                                took = 1;
                            }
                        }
                        if (!took) {
                            /* what the back end has: vertex CBV b0..b2 (U2/8, U4/8, U6/8; U8 / U9 are the first vertex / base instance), pixel CBV b0..b1 (U4/8, U6/8 of the 8-word window) */
                            if (nbad++ == 0)
                                bad_first = reg;
                            bad_last = reg;
                            o->unsupported++;
                        }
                    }
                    if (nbad)
                        blog(log, user, "bind: table param %u: CBV b%u..b%u (%u registers) are not served: the shader back end has the %s; a shader that reads one is refused when its pipeline is created", i, bad_first, bad_last, nbad,
                             p[i].vis == AGX_BIND_VIS_VERTEX ? "vertex constant buffers b0..b2 (agx3_binding.h AGX3_VS_CBV_SLOTS)" : p[i].vis == AGX_BIND_VIS_PIXEL ? "pixel constant buffers b0..b1 (AGX3_PS_CBV_SLOTS)" : "constant buffers b0..b2 (vertex) and b0..b1 (pixel), once each");
                    break;
                case AGX_BIND_RANGE_SRV:
                case AGX_BIND_RANGE_SAMPLER: {
                    const int is_srv = g->type == AGX_BIND_RANGE_SRV;
                    uint32_t *par = is_srv ? o->srv_param : o->smp_param, *off = is_srv ? o->srv_offset : o->smp_offset;

                    if (!ps_sees) {
                        blog(log, user, "bind: table param %u range %u: vertex-stage %s are not served (the back end has no vertex texture fetch / vertex sampler); a vertex shader that uses one is refused when its pipeline is created",
                             i, k, is_srv ? "SRVs" : "samplers");
                        if (i < 32 && p[i].nranges == 1)
                            o->ignored_param[i] = 1;
                        else if (i < 32)
                            o->ignored_param[i] |= 2;
                        break;
                    }
                    for (r = 0; r < g->num; r++) {
                        uint32_t reg = g->base_register + r;

                        if (reg >= agx_bind_tex_limit()) {      /* the registers past t15 / s15 (t63 / s63 with AGX_GG_HIRES) (a 128-entry D3D11 range) are counted, not walked */
                            if (nbad == 0)
                                bad_first = reg;
                            nbad += g->num - r;
                            o->unsupported += g->num - r;
                            break;
                        }
                        if (par[reg] != AGX_BIND_NONE) {
                            if (nbad++ == 0)
                                bad_first = reg;
                            o->unsupported++;
                            continue;
                        }
                        par[reg] = i;
                        off[reg] = rbase + r;
                    }
                    if (nbad)
                        blog(log, user, "bind: table param %u range %u: %s registers %c%u.. (%u in all) are not served: the pixel stage has %c0..%c%u, once each; a shader that reads one is refused when its pipeline is created", i, k, is_srv ? "SRV" : "sampler",
                             is_srv ? 't' : 's', bad_first, nbad, is_srv ? 't' : 's', is_srv ? 't' : 's', agx_bind_tex_limit() - 1);
                    break;
                }
                default:   /* INTEGRATION.md 029: a UAV range (RWTexture2D / RWBuffer in a table) is the compute path's (agx_cd_resolve); the draw path has no UAVs: the table is accepted by SetGraphicsRootDescriptorTable and records nothing (a written UAV in it refuses the list) */
                    o->uav_ranges++;
                    blog(log, user, "bind: table param %u: UAV range u%u (+%u): served by the compute path only (agx_cd_resolve), not by a draw", i, g->base_register, g->num);
                    if (i < 32)
                        o->ignored_param[i] = 1;
                    break;
                }
            }
            break;
        }
        case AGX_BIND_PARAM_CONSTANTS:
            if (p[i].space != 0 || p[i].shader_register >= AGX_BIND_CBV_SLOTS || (o->cbv_param[p[i].shader_register] != AGX_BIND_NONE || (p[i].shader_register < AGX_BIND_PS_CBV_SLOTS && o->pcbv_param[p[i].shader_register] != AGX_BIND_NONE)) || p[i].num32 == 0 || p[i].num32 > 16) {
                blog(log, user, "bind: root constants (param %u, b%u space %u, %u values) are not served: b0..b2 of space 0, once each, 1..16 values", i, p[i].shader_register, p[i].space, p[i].num32);
                o->unsupported++;
            } else {
                cbv_take(o, p[i].shader_register, i, 0, 0);
                o->cbv_const[p[i].shader_register] = p[i].num32;
            }
            break;
        case AGX_BIND_PARAM_SRV:
            if (p[i].space != 0 || p[i].shader_register >= agx_bind_tex_limit() || o->srv_root[p[i].shader_register] != AGX_BIND_NONE) {
                blog(log, user, "bind: root SRV (param %u, t%u space %u) is not served: t0..t%u of space 0, once each", i, p[i].shader_register, p[i].space, agx_bind_tex_limit() - 1);
                o->unsupported++;
            } else {
                o->srv_root[p[i].shader_register] = i;
            }
            break;
        default:
            blog(log, user, "bind: root UAV (param %u) is not served by the draw path (compute only)", i);
            o->unsupported++;
            break;
        }
    }
    o->srv0_param = o->srv_param[0];
    o->smp0_param = o->smp_param[0];
    return o->unsupported;
}

uint32_t agx_bind_table_cbvs(const agx_bind_layout *lay, uint32_t param, agx_bind_cbv_use out[AGX_BIND_CBV_SLOTS + AGX_BIND_PS_CBV_SLOTS])
{
    uint32_t n, k = 0;

    for (n = 0; n < AGX_BIND_CBV_SLOTS; n++) {
        const int vs = lay->cbv_param[n] == param && lay->cbv_in_table[n];
        const int ps = n < AGX_BIND_PS_CBV_SLOTS && lay->pcbv_param[n] == param && lay->pcbv_in_table[n];

        if (vs && ps && lay->cbv_offset[n] == lay->pcbv_offset[n]) {
            out[k].reg = n; out[k].stages = 3; out[k++].offset = lay->cbv_offset[n];
            continue;
        }
        if (vs) {
            out[k].reg = n; out[k].stages = 1; out[k++].offset = lay->cbv_offset[n];
        }
        if (ps) {
            out[k].reg = n; out[k].stages = 2; out[k++].offset = lay->pcbv_offset[n];
        }
    }
    return k;
}

void agx_bind_vs_uniforms(const agx_bind_layout *lay, uint64_t vb0_va, const uint64_t cbv_va[AGX_BIND_CBV_SLOTS], uint32_t first_vertex, uint32_t base_instance, uint32_t w[AGX_BIND_UNI_WORDS])
{
    uint32_t i;

    memset(w, 0, AGX_BIND_UNI_WORDS * sizeof w[0]);
    w[AGX_BIND_UNI_VBUF0] = (uint32_t)vb0_va;
    w[AGX_BIND_UNI_VBUF0 + 1] = (uint32_t)(vb0_va >> 32);
    for (i = 0; i < AGX_BIND_CBV_SLOTS; i++) {
        uint64_t va = (lay && lay->cbv_param[i] != AGX_BIND_NONE && cbv_va) ? cbv_va[i] : 0;

        w[AGX_BIND_UNI_CBV(i)] = (uint32_t)va;
        w[AGX_BIND_UNI_CBV(i) + 1] = (uint32_t)(va >> 32);
    }
    w[AGX_BIND_UNI_FIRST_VERTEX] = first_vertex;
    w[AGX_BIND_UNI_BASE_INSTANCE] = base_instance;
}

void agx_bind_ps_uniforms(const agx_bind_layout *lay, const uint64_t cbv_va[AGX_BIND_CBV_SLOTS], uint32_t w[AGX_BIND_PS_UNI_WORDS])
{
    uint32_t i;

    memset(w, 0, AGX_BIND_PS_UNI_WORDS * sizeof w[0]);
    for (i = 0; i < AGX_BIND_PS_CBV_SLOTS; i++) {
        uint64_t va = (lay && lay->cbv_param[i] != AGX_BIND_NONE && cbv_va) ? cbv_va[i] : 0;

        w[AGX_BIND_PS_UNI_CBV(i)] = (uint32_t)va;
        w[AGX_BIND_PS_UNI_CBV(i) + 1] = (uint32_t)(va >> 32);
    }
}

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_cdisp.c - see agxumd_cdisp.h */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include "agxumd_cdisp.h"
#include "agx3_binding.h"
#include "agxumd_kmt.h"

static int fail(const char **why, const char *t)
{
    if (why)
        *why = t;
    return -1;
}

int agx_cd_sig_build(agx_cd_sig *s, const agx_bind_param *params, uint32_t n)
{
    memset(s, 0, sizeof *s);
    if (n > AGX_CD_MAX_PARAMS)
        return -1;
    s->n = n;
    for (uint32_t i = 0; i < n; i++) {
        s->p[i].kind = params[i].kind;
        s->p[i].shader_register = params[i].shader_register;
        s->p[i].space = params[i].space;
        s->p[i].num32 = params[i].num32;
        if (params[i].kind == AGX_BIND_PARAM_TABLE) {
            if (s->nrange + params[i].nranges > AGX_CD_MAX_RANGES)
                return -1;
            s->p[i].first_range = s->nrange;
            s->p[i].nranges = params[i].nranges;
            for (uint32_t r = 0; r < params[i].nranges; r++)
                s->range[s->nrange++] = params[i].ranges[r];
        }
    }
    return 0;
}

int agx_cd_set_consts(const agx_cd_sig *sig, agx_cd_args *args, uint32_t param, uint32_t dest_off, uint32_t n, const uint32_t *data, const char **why)
{
    agx_cd_arg *a;

    if (param >= sig->n || sig->p[param].kind != AGX_BIND_PARAM_CONSTANTS)
        return fail(why, "the root parameter is not root 32-bit constants");
    if (dest_off > sig->p[param].num32 || n > sig->p[param].num32 - dest_off || sig->p[param].num32 > AGX_DISP_CONST_WORDS)
        return fail(why, "root constants past the end of the parameter (or more than 64 values: not served)");
    a = &args->a[param];
    if (!a->set)
        memset(a, 0, sizeof *a);
    for (uint32_t i = 0; i < n; i++)
        a->w[dest_off + i] = data[i];
    if (dest_off + n > a->nwords)
        a->nwords = dest_off + n;
    a->set = 1;
    return 0;
}

int agx_cd_set_view(const agx_cd_sig *sig, agx_cd_args *args, uint32_t param, uint64_t va, uint64_t size, const char **why)
{
    agx_cd_arg *a;

    if (param >= sig->n || (sig->p[param].kind != AGX_BIND_PARAM_CBV && sig->p[param].kind != AGX_BIND_PARAM_SRV && sig->p[param].kind != AGX_BIND_PARAM_UAV))
        return fail(why, "the root parameter is not a root CBV / SRV / UAV");
    a = &args->a[param];
    memset(a, 0, sizeof *a);
    a->set = 1;
    a->va = va;
    a->size = size;
    return 0;
}

int agx_cd_set_table(const agx_cd_sig *sig, agx_cd_args *args, uint32_t param, const agx_cd_desc *d, uint32_t n, const char **why)
{
    agx_cd_arg *a;

    if (param >= sig->n || sig->p[param].kind != AGX_BIND_PARAM_TABLE)
        return fail(why, "the root parameter is not a descriptor table");
    if (n > AGX_CD_MAX_TABLE)
        return fail(why, "a descriptor table of more than 16 descriptors is not served");
    a = &args->a[param];
    memset(a, 0, sizeof *a);
    a->set = 1;
    a->ndesc = n;
    for (uint32_t i = 0; i < n; i++)
        a->d[i] = d[i];
    return 0;
}

static int range_class(uint32_t type)
{
    switch (type) {
    case AGX_BIND_RANGE_SRV: return 0;
    case AGX_BIND_RANGE_UAV: return 1;
    case AGX_BIND_RANGE_CBV: return 2;
    default: return 3;
    }
}

uint32_t agx_cd_table_size(const agx_cd_sig *sig, uint32_t param)
{
    uint32_t n = 0;

    if (param >= sig->n || sig->p[param].kind != AGX_BIND_PARAM_TABLE)
        return 0;
    for (uint32_t r = 0, end = 0; r < sig->p[param].nranges; r++) {     /* the end of the furthest range (explicit offsets: INTEGRATION.md 101) */
        const agx_bind_range *g = &sig->range[sig->p[param].first_range + r];

        end = agx_bind_range_start(g, end) + g->num;
        if (end > n)
            n = end;
    }
    return n;
}

int agx_cd_table_class(const agx_cd_sig *sig, uint32_t param, uint32_t idx)
{
    uint32_t off = 0;

    if (param >= sig->n || sig->p[param].kind != AGX_BIND_PARAM_TABLE)
        return -1;
    for (uint32_t r = 0; r < sig->p[param].nranges; r++) {
        const agx_bind_range *g = &sig->range[sig->p[param].first_range + r];

        off = agx_bind_range_start(g, off);
        if (idx >= off && idx < off + g->num)
            return range_class(g->type);
        off += g->num;
    }
    return -1;
}

static int put_extent(agx_dispatch *out, uint64_t va, uint64_t size, int uav)
{
    if (size == 0)
        size = 1;
    if (size > 0xffffffffull)
        size = 0xffffffffull;            /* agx_va_range.size is 32 bit: the extent check covers the first 4 GiB of a larger view */
    for (uint32_t i = 0; i < out->ndata; i++)
        if (out->data[i].va == va && out->data[i].size == size) {
            if (uav)
                out->uav_mask |= 1u << i;    /* PERF.md section 7: the same extent also bound as a UAV */
            return 0;
        }
    if (out->ndata == AGX_CS_MAX_DATA)
        return -1;
    out->data[out->ndata].va = va;
    out->data[out->ndata].size = (uint32_t)size;
    if (uav)
        out->uav_mask |= 1u << out->ndata;
    out->ndata++;
    return 0;
}

/* the size table entry of a descriptor (GG5SPEC T.3) */
static void cd_dims(const agx_cd_desc *d, int buffer, uint32_t out[4])
{
    if (d->dim[0] || d->dim[1] || d->dim[2] || d->dim[3]) {
        memcpy(out, d->dim, 16);
        return;
    }
    if (buffer) {
        out[0] = d->typed_elem ? (uint32_t)(d->size / d->typed_elem) : (uint32_t)d->size;
        return;
    }
    out[0] = d->tx.w; out[1] = d->tx.h; out[2] = d->tx.layers; out[3] = d->tx.levels;
}

#define WHY(...) do { if (why && whycap) snprintf(why, whycap, __VA_ARGS__); return -1; } while (0)

int agx_cd_resolve(const agx_cd_sig *sig, const agx_cd_args *args, const agx_rtc_prog *prog, agx_dispatch *out, char *why, size_t whycap)
{
    static const char cn[3] = {'t', 'u', 'b'};
    uint32_t dims[AGX_RTC_MAX_BINDINGS][4];             /* GG5SPEC T.3: what each binding reports to GetDimensions (the size table of class 9) */

    memset(dims, 0, sizeof dims);
    out->nslots = prog->nbuf;
    out->ndata = 0;
    out->pairs = prog->tex_pairs;
    out->load_sampler = prog->load_sampler;
    out->ntex = out->nsmp = 0;
    out->tex_src_mask = 0;
    out->img_src_mask = 0;
    out->img_inplace = 0;
    out->uav_mask = 0;
    out->uav_known = 1;
    if ((prog->tex_pairs & AGX_CS_PAIR_TEX) && prog->load_sampler >= AGX_CS_MAX_SMP)
        WHY("the kernel's Load sampler %u is outside the sampler array", prog->load_sampler);
    if (prog->tex_pairs & AGX_CS_PAIR_TEX)
        out->nsmp = prog->load_sampler + 1;
    memset(out->slot, 0, sizeof out->slot);
    memset(out->cbv_words, 0, sizeof out->cbv_words);
    if (prog->nbuf > AGX_DISP_SLOTS)
        WHY("the kernel uses %u buffer slots (at most %u)", prog->nbuf, AGX_DISP_SLOTS);
    if (prog->nbuf != 0 && prog->nbindings == 0)
        WHY("the compiler returned no slot table for a kernel with %u buffer slots (a library older than the compute interface of agx3c.h?)", prog->nbuf);
    for (uint32_t b = 0; b < prog->nbindings; b++) {
        const unsigned cls = prog->binding[b].cls, space = prog->binding[b].space, reg = prog->binding[b].reg, slot = prog->binding[b].slot;
        int found = 0;

        if (cls >= 3 && cls <= 5) {          /* E1: a texture / RW texture / sampler: its state goes into the descriptor-pair arrays (agxumd_cs.h AGX_CSB_TEXSTATE ...) */
            const int want = cls == 3 ? 0 : cls == 4 ? 1 : 3;
            const uint32_t lim = cls == 5 ? 16u : AGX_CS_MAX_TEX;

            if (slot >= lim)
                WHY("the kernel's %s %u is outside the descriptor-pair arrays (%u)", cls == 5 ? "sampler" : "texture", slot, lim);
            for (uint32_t i = 0; i < sig->n && !found; i++) {
                const agx_cd_arg *a = &args->a[i];
                uint32_t off = 0;

                if (sig->p[i].kind != AGX_BIND_PARAM_TABLE)
                    continue;
                for (uint32_t r = 0; r < sig->p[i].nranges && !found; r++) {
                    const agx_bind_range *g = &sig->range[sig->p[i].first_range + r];

                    off = agx_bind_range_start(g, off);
                    if (range_class(g->type) == want && g->space == space && reg >= g->base_register && reg - g->base_register < g->num) {
                        const uint32_t idx = off + (reg - g->base_register);

                        if (!a->set || idx >= a->ndesc || a->d[idx].kind != (cls == 5 ? AGX_CD_D_SAMPLER : AGX_CD_D_TEXTURE))
                            WHY("%s%u: descriptor %u of table parameter %u is not a written %s", cls == 5 ? "s" : cls == 3 ? "t" : "u", reg, idx, i,
                                cls == 5 ? "sampler" : "texture view");
                        if (cls == 5) {
                            uint64_t w = 0;
                            for (unsigned q = 0; q < 8; q++)
                                w |= (uint64_t)a->d[idx].state[q] << (8 * q);
                            out->smp_state[slot] = w;
                            if (slot + 1 > out->nsmp)
                                out->nsmp = slot + 1;
                        } else {
                            if (a->d[idx].tx.w) {       /* a DDI view: the state is built at run time over the swizzled shadow (agx_cfront_run) */
                                if (cls == 4)
                                    out->img_src_mask |= 1u << slot;     /* INTEGRATION.md 026: a RW texture: image (write) state + texture state over the shadow, written back */
                                else
                                    out->tex_src_mask |= 1u << slot;
                                out->tex_src[slot].va = a->d[idx].va;
                                out->tex_src[slot].w = a->d[idx].tx.w; out->tex_src[slot].h = a->d[idx].tx.h; out->tex_src[slot].pitch = a->d[idx].tx.pitch;
                                out->tex_src[slot].fmt = a->d[idx].tx.fmt; out->tex_src[slot].layout = a->d[idx].tx.layout; out->tex_src[slot].levels = a->d[idx].tx.levels;
                                out->tex_src[slot].layers = a->d[idx].tx.layers; out->tex_src[slot].nocomp = a->d[idx].tx.nocomp;
                            } else
                                memcpy(out->tex_state[slot], a->d[idx].state, 32);
                            if (cls == 4 && !a->d[idx].tx.w)
                                memcpy(out->img_state[slot], a->d[idx].state, 32);   /* a prebuilt state (tests, tools): state[] is the image state */
                            if (cls == 4 && !a->d[idx].tx.w && a->d[idx].has_rstate)
                                memcpy(out->tex_state[slot], a->d[idx].rstate, 32);  /* GENMIPS: the UAV's own read twin (Apple's pair: read state [i] and write state [i] of one texture index) */
                            if (a->d[idx].ext && !a->d[idx].tx.w) {                  /* GENMIPS: memory the GPU owns: its extent goes to the KMD's mapped-memory check */
                                if (put_extent(out, a->d[idx].va, a->d[idx].size, cls == 4))
                                    WHY("more than %u distinct buffers", AGX_CS_MAX_DATA);
                                if (cls == 4)
                                    out->img_inplace = 1;
                            }
                            if (slot + 1 > out->ntex)
                                out->ntex = slot + 1;
                        }
                        if (cls != 5 && b < AGX_RTC_MAX_BINDINGS)
                            cd_dims(&a->d[idx], 0, dims[b]);
                        found = 1;
                    }
                    off += g->num;
                }
            }
            if (!found)
                WHY("the kernel reads %s%u (space %u) and the root signature has no descriptor table for it", cls == 5 ? "s" : cls == 3 ? "t" : "u", reg, space);
            continue;
        }
        if (cls == 7) {                      /* section 15: the array-texture clamp words (agx3_binding.h AGX3_CS_ARR_QWORD; kernels compiled with AGX3C_ARRAY_CLAMP=1 only) */
            if (slot >= AGX_DISP_SLOTS)
                WHY("the kernel's array clamp words are in slot %u", slot);
            out->slot[slot] = AGX3_CS_ARR_QWORD;
            continue;
        }
        if (cls == 10) {                     /* UAVATOM1 (AGX_GG_CSIMGATOM, oracle oracle_imgatom k_add / k_xchg): the handle words of the RW textures of the image atomics, U<2 slot + j>/4 of the kernel (op16257's handle operand): the
                                              * element of the texture-state array U0/8 that the atomic addresses.  The value is the one hardware unknown of the compute form: CsAtomH 0 = k (default: the array's own index), 1 = k + 1 (the
                                              * pixel table's entry 0 is taken), 2 = 0x20 (k + 1), 3 = 0x20 k (byte offsets) */
            static int hmode = -1;
            uint64_t q = 0;

            if (slot >= AGX_DISP_SLOTS)
                WHY("the kernel's image handle words are in slot %u", slot);
            if (hmode < 0)
                hmode = agx_kmt_knob("AGXUMD_CSATOMH", "CsAtomH", 0);
            for (unsigned h = 0; h < 2; h++) {
                const uint32_t k = 2u * reg + h;

                q |= (uint64_t)(hmode == 1 ? k + 1u : hmode == 2 ? 0x20u * (k + 1u) : hmode == 3 ? 0x20u * k : k) << (32 * h);
            }
            out->slot[slot] = q;
            continue;
        }
        if (cls == 9) {                      /* GG5SPEC T.3: the size table, 16 bytes per entry of binding[] in the compiler's order (agx3c_result.binding), in one root-constant pool slot of the CS buffer */
            if (slot >= AGX_DISP_SLOTS || prog->nbindings > AGX_RTC_MAX_BINDINGS)
                WHY("the kernel's size table is in slot %u", slot);
            out->cbv_words[slot] = AGX_DISP_CONST_WORDS;
            memset(out->cbv_data[slot], 0, sizeof out->cbv_data[slot]);
            memcpy(out->cbv_data[slot], dims, sizeof dims < sizeof out->cbv_data[slot] ? sizeof dims : sizeof out->cbv_data[slot]);
            continue;
        }
        if (cls == 6) {                      /* section 15: the compiler's constant-data buffer (local constant tables): one root-constant pool slot of the CS buffer */
            if (slot >= AGX_DISP_SLOTS || prog->const_words == 0 || prog->const_words > AGX_DISP_CONST_WORDS)
                WHY("the kernel's constant data (%u words) does not fit slot %u", prog->const_words, slot);
            out->cbv_words[slot] = prog->const_words;
            memset(out->cbv_data[slot], 0, sizeof out->cbv_data[slot]);
            memcpy(out->cbv_data[slot], prog->const_data, 4u * prog->const_words);
            continue;
        }
        if ((cls > 2 && cls != 8) || slot >= AGX_DISP_SLOTS)
            WHY("the kernel's binding %u is class %u slot %u: not a slot this path serves", b, cls, slot);
        const unsigned dcls = cls == 8 ? 1u : cls;       /* GG5SPEC K.2: class 8 = the counter of UAV uN: found through u<reg>'s descriptor, the address is its counter cell */
        for (uint32_t i = 0; i < sig->n && !found; i++) {
            const agx_cd_arg *a = &args->a[i];
            const uint32_t k = sig->p[i].kind;

            if (cls != 8 && k == AGX_BIND_PARAM_CONSTANTS && cls == 2 && sig->p[i].shader_register == reg && sig->p[i].space == space) {
                if (!a->set)
                    WHY("root constants b%u (parameter %u) were never set", reg, i);
                out->cbv_words[slot] = sig->p[i].num32 ? sig->p[i].num32 : 1;
                memcpy(out->cbv_data[slot], a->w, sizeof out->cbv_data[slot]);
                found = 1;
            } else if (cls != 8 && ((k == AGX_BIND_PARAM_CBV && cls == 2) || (k == AGX_BIND_PARAM_SRV && cls == 0) || (k == AGX_BIND_PARAM_UAV && cls == 1)) && sig->p[i].shader_register == reg &&
                       sig->p[i].space == space) {
                if (!a->set || a->va == 0)
                    WHY("root %c%u (parameter %u) holds no address", cn[cls], reg, i);
                out->slot[slot] = a->va;
                if (put_extent(out, a->va, a->size, cls == 1))
                    WHY("more than %u distinct buffers", AGX_CS_MAX_DATA);
                if (b < AGX_RTC_MAX_BINDINGS)
                    dims[b][0] = (uint32_t)a->size;
                found = 1;
            } else if (k == AGX_BIND_PARAM_TABLE) {
                uint32_t off = 0;

                for (uint32_t r = 0; r < sig->p[i].nranges && !found; r++) {
                    const agx_bind_range *g = &sig->range[sig->p[i].first_range + r];

                    off = agx_bind_range_start(g, off);
                    if ((uint32_t)range_class(g->type) == dcls && g->space == space && reg >= g->base_register && reg - g->base_register < g->num) {
                        const uint32_t idx = off + (reg - g->base_register);

                        if (!a->set || idx >= a->ndesc || a->d[idx].kind != AGX_CD_D_BUFFER)
                            WHY("%c%u: descriptor %u of table parameter %u is not a written buffer view (textures and typed views are not served)", cn[dcls], reg, idx, i);
                        if (a->d[idx].cls != dcls || a->d[idx].va == 0)
                            WHY("%c%u: descriptor %u of table parameter %u is not a %c view", cn[dcls], reg, idx, i, cn[dcls]);
                        if (cls == 8 && a->d[idx].ctr_va == 0)
                            WHY("u%u has no append / consume counter (the kernel uses one: the UAV needs the APPEND or COUNTER flag)", reg);
                        out->slot[slot] = cls == 8 ? a->d[idx].ctr_va : a->d[idx].va;
                        if (put_extent(out, cls == 8 ? a->d[idx].ctr_va : a->d[idx].va, cls == 8 ? 4u : a->d[idx].size, 1))
                            WHY("more than %u distinct buffers", AGX_CS_MAX_DATA);
                        if (b < AGX_RTC_MAX_BINDINGS)
                            cd_dims(&a->d[idx], 1, dims[b]);
                        found = 1;
                    }
                    off += g->num;
                }
            }
        }
        if (!found)
            WHY("the kernel reads %c%u (space %u) and the root signature has no parameter for it", cn[dcls], reg, space);
    }
    return 0;
}

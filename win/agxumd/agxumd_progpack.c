// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_progpack.c - see agxumd_progpack.h.  Portable C. */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_render_replay.h"
#include "agxumd_progpack.h"

#define HDR_SIZE 0x50u
#define SEC_STR 1u
#define SEC_ITEM 2u
#define SEC_SITE 3u
#define SEC_HOLE 4u
#define SEC_PAY 5u
#define SEC_ROLE 6u
#define SEC_PIPE 7u
#define SEC_PROP 8u
#define ITEM_REC 64u
#define SITE_REC 32u
#define HOLE_REC 16u
#define ROLE_REC 24u
#define PIPE_REC 96u
#define PROP_REC 24u

static uint32_t ld32(const uint8_t *p) { return p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static uint64_t ld64(const uint8_t *p) { return ld32(p) | (uint64_t)ld32(p + 4) << 32; }

static int fail(char *why, size_t cap, const char *fmt, ...)
{
    va_list ap;

    if (why && cap) {
        va_start(ap, fmt);
        vsnprintf(why, cap, fmt, ap);
        va_end(ap);
    }
    return -1;
}

uint32_t agx_pp_crc32(const void *data, size_t len)
{
    static uint32_t tab[256];
    static int have;
    const uint8_t *b = (const uint8_t *)data;
    uint32_t crc = ~0u;

    if (!have) {
        for (uint32_t i = 0; i < 256; i++) {
            uint32_t c = i;

            for (int k = 0; k < 8; k++)
                c = c >> 1 ^ (0xedb88320u & (0u - (c & 1)));
            tab[i] = c;
        }
        have = 1;
    }
    while (len--)
        crc = tab[(crc ^ *b++) & 0xff] ^ crc >> 8;
    return ~crc;
}

static unsigned site_width(uint32_t form)
{
    switch (form) {
    case AGX_PP_FORM_Q64: return 8;
    case AGX_PP_FORM_ESL: return 16;
    case AGX_PP_FORM_SH4: return 8;
    case AGX_PP_FORM_SHDR: return 10;
    default: return 10;       /* jmp */
    }
}

typedef struct sec { uint32_t off, size, count; int have; } sec;

/* the string at string-table offset o: NULL for "none", "" for 0; -2 returned through *bad for an invalid offset */
static const char *str_at(const uint8_t *tab, uint32_t tsz, uint32_t o, int *bad)
{
    if (o == AGX_PP_NONE)
        return NULL;
    if (o >= tsz || !memchr(tab + o, 0, tsz - o)) {
        *bad = 1;
        return NULL;
    }
    return (const char *)tab + o;
}

void agx_pp_close(agx_progpack *pp)
{
    if (!pp)
        return;
    free(pp->items);
    free(pp->sites);
    free(pp->holes);
    free(pp->roles);
    free(pp->props);
    for (uint32_t i = 0; i < pp->nowned && i < sizeof pp->owned / sizeof pp->owned[0]; i++)
        free(pp->owned[i]);
    memset(pp, 0, sizeof *pp);
}

int agx_pp_open(agx_progpack *pp, const void *img, size_t len, char *why, size_t whycap)
{
    const uint8_t *b = (const uint8_t *)img;
    sec s[9];
    uint32_t nsec, tab_off, key_off, key_len, size, i, j;
    const uint8_t *strt, *pay;
    uint32_t strsz, paysz;
    int bad = 0;

    if (why && whycap)
        why[0] = 0;
    if (!pp || !img)
        return fail(why, whycap, "bad arguments");
    memset(pp, 0, sizeof *pp);
    if (len < HDR_SIZE || len > 0xffffffffu || memcmp(b, "AGXBPACK", 8) != 0)
        return fail(why, whycap, "not an AGXBPACK file");
    if (ld32(b + 8) != 1 || ld32(b + 0x0c) != HDR_SIZE)
        return fail(why, whycap, "pack version %u header 0x%x: this reader reads version 1, header 0x50", ld32(b + 8), ld32(b + 0x0c));
    size = ld32(b + 0x10);
    if (size != len)
        return fail(why, whycap, "pack size field %u differs from the file's %zu bytes", size, len);
    if (ld32(b + 0x14) != agx_pp_crc32(b + 0x18, len - 0x18))
        return fail(why, whycap, "pack CRC-32 mismatch");
    nsec = ld32(b + 0x18);
    tab_off = ld32(b + 0x1c);
    key_off = ld32(b + 0x20);
    key_len = ld32(b + 0x24);
    if (nsec != 8 || (uint64_t)tab_off + 16u * nsec > len || (uint64_t)key_off + key_len > len)
        return fail(why, whycap, "section table / key text outside the file");
    memset(s, 0, sizeof s);
    for (i = 0; i < nsec; i++) {
        const uint8_t *e = b + tab_off + 16u * i;
        uint32_t id = ld32(e), off = ld32(e + 4), sz = ld32(e + 8), cnt = ld32(e + 12);

        if (id < 1 || id > 8 || s[id].have)
            return fail(why, whycap, "section id %u unknown or twice", id);
        if ((uint64_t)off + sz > len || (off & 15u))
            return fail(why, whycap, "section %u (offset 0x%x size 0x%x) outside the file or not 16-byte aligned", id, off, sz);
        s[id].off = off; s[id].size = sz; s[id].count = cnt; s[id].have = 1;
    }
    for (i = 1; i <= 8; i++)
        if (!s[i].have)
            return fail(why, whycap, "section %u missing", i);
#define RECSEC(id, rec) if ((uint64_t)s[id].count * (rec) != s[id].size) return fail(why, whycap, "section %u: %u records of %u bytes do not make its size 0x%x", id, s[id].count, (unsigned)(rec), s[id].size)
    RECSEC(SEC_ITEM, ITEM_REC);
    RECSEC(SEC_SITE, SITE_REC);
    RECSEC(SEC_HOLE, HOLE_REC);
    RECSEC(SEC_ROLE, ROLE_REC);
    RECSEC(SEC_PIPE, PIPE_REC);
    RECSEC(SEC_PROP, PROP_REC);
#undef RECSEC
    if (s[SEC_ITEM].count > AGX_PP_MAX_ITEMS || s[SEC_SITE].count > AGX_PP_MAX_SITES || s[SEC_HOLE].count > AGX_PP_MAX_HOLES || s[SEC_ROLE].count > AGX_PP_MAX_ROLES ||
        s[SEC_PIPE].count > AGX_PP_MAX_PIPES || s[SEC_PROP].count > AGX_PP_MAX_PROPS)
        return fail(why, whycap, "a table is larger than this reader's limits (items %u sites %u holes %u roles %u pipelines %u properties %u)", s[SEC_ITEM].count, s[SEC_SITE].count,
                    s[SEC_HOLE].count, s[SEC_ROLE].count, s[SEC_PIPE].count, s[SEC_PROP].count);
    if (s[SEC_PAY].count != s[SEC_ITEM].count)
        return fail(why, whycap, "payload section count %u differs from the item count %u", s[SEC_PAY].count, s[SEC_ITEM].count);
    strt = b + s[SEC_STR].off;
    strsz = s[SEC_STR].size;
    pay = b + s[SEC_PAY].off;
    paysz = s[SEC_PAY].size;
    if (strsz == 0 || strt[0] != 0 || strt[strsz - 1] != 0)
        return fail(why, whycap, "string table: must start and end with a NUL");

    pp->img = b;
    pp->len = len;
    pp->key = (const char *)b + key_off;
    pp->key_len = key_len;
    pp->inline_end = ld32(b + 0x28);
    pp->donor = str_at(strt, strsz, ld32(b + 0x2c), &bad);
    if (bad || !pp->donor)
        return fail(why, whycap, "donor name: bad string offset");
    pp->nitems = s[SEC_ITEM].count; pp->nsites = s[SEC_SITE].count; pp->nholes = s[SEC_HOLE].count;
    pp->nroles = s[SEC_ROLE].count; pp->npipes = s[SEC_PIPE].count; pp->nprops = s[SEC_PROP].count;
    pp->items = (agx_pp_item *)calloc(pp->nitems ? pp->nitems : 1, sizeof *pp->items);
    pp->sites = (agx_pp_site *)calloc(pp->nsites ? pp->nsites : 1, sizeof *pp->sites);
    pp->holes = (agx_pp_hole *)calloc(pp->nholes ? pp->nholes : 1, sizeof *pp->holes);
    pp->roles = (agx_pp_role *)calloc(pp->nroles ? pp->nroles : 1, sizeof *pp->roles);
    pp->props = (agx_pp_prop *)calloc(pp->nprops ? pp->nprops : 1, sizeof *pp->props);
    if (!pp->items || !pp->sites || !pp->holes || !pp->roles || !pp->props) {
        (void)fail(why, whycap, "out of memory");
        agx_pp_close(pp);
        return -1;
    }
    /* roles */
    for (i = 0; i < pp->nroles; i++) {
        const uint8_t *e = b + s[SEC_ROLE].off + ROLE_REC * i;

        pp->roles[i].name = str_at(strt, strsz, ld32(e), &bad);
        pp->roles[i].gpu = ld64(e + 8);
        pp->roles[i].size = ld64(e + 16);
        if (bad || !pp->roles[i].name || ld32(e + 4) != 0) {
            (void)fail(why, whycap, "role %u: bad string offset or reserved word", i);
            agx_pp_close(pp);
            return -1;
        }
    }
    /* items */
    for (i = 0; i < pp->nitems; i++) {
        const uint8_t *e = b + s[SEC_ITEM].off + ITEM_REC * i;
        agx_pp_item *it = &pp->items[i];
        uint32_t poff = ld32(e + 0x24);

        it->local = str_at(strt, strsz, ld32(e + 0x00), &bad);
        it->name = str_at(strt, strsz, ld32(e + 0x04), &bad);
        it->family = str_at(strt, strsz, ld32(e + 0x08), &bad);
        it->kind = str_at(strt, strsz, ld32(e + 0x0c), &bad);
        it->tag = str_at(strt, strsz, ld32(e + 0x10), &bad);
        it->role = str_at(strt, strsz, ld32(e + 0x14), &bad);
        it->why = str_at(strt, strsz, ld32(e + 0x18), &bad);
        it->offset = ld32(e + 0x1c);
        it->length = ld32(e + 0x20);
        it->donor_length = it->length;
        it->first_site = ld32(e + 0x28); it->n_sites = ld32(e + 0x2c);
        it->first_hole = ld32(e + 0x30); it->n_holes = ld32(e + 0x34);
        if (bad || !it->local || !it->name || !it->family || !it->kind || !it->tag || !it->role || !it->why) {
            (void)fail(why, whycap, "item %u: a string offset is outside the table or not terminated", i);
            agx_pp_close(pp);
            return -1;
        }
        if ((uint64_t)poff + it->length > paysz) {
            (void)fail(why, whycap, "item %s: payload 0x%x+0x%x is outside the payload section (0x%x)", it->local, poff, it->length, paysz);
            agx_pp_close(pp);
            return -1;
        }
        it->payload = pay + poff;
        if (ld32(e + 0x38) != agx_pp_crc32(it->payload, it->length)) {
            (void)fail(why, whycap, "item %s: payload CRC-32 mismatch", it->local);
            agx_pp_close(pp);
            return -1;
        }
        if ((uint64_t)it->first_site + it->n_sites > pp->nsites || (uint64_t)it->first_hole + it->n_holes > pp->nholes) {
            (void)fail(why, whycap, "item %s: site / hole range outside the tables", it->local);
            agx_pp_close(pp);
            return -1;
        }
        for (j = 0; j < i; j++)
            if (strcmp(pp->items[j].local, it->local) == 0) {
                (void)fail(why, whycap, "item %s: local name twice", it->local);
                agx_pp_close(pp);
                return -1;
            }
    }
    /* sites */
    for (i = 0; i < pp->nsites; i++) {
        const uint8_t *e = b + s[SEC_SITE].off + SITE_REC * i;
        agx_pp_site *st = &pp->sites[i];

        st->offset = ld32(e); st->form = ld32(e + 4); st->flags = ld32(e + 12); st->target = ld32(e + 16); st->ref_off = ld32(e + 24);
        st->role = str_at(strt, strsz, ld32(e + 8), &bad);
        st->ref = str_at(strt, strsz, ld32(e + 20), &bad);
        st->ref_item = -1;
        if (bad || !st->role || st->form > AGX_PP_FORM_JMP || (st->flags & ~7u) || ld32(e + 28) != 0) {
            (void)fail(why, whycap, "site %u: bad string offset, form %u, flags 0x%x or reserved word", i, st->form, st->flags);
            agx_pp_close(pp);
            return -1;
        }
        if ((st->flags & AGX_PP_SITE_RECORD) && !st->ref) {
            (void)fail(why, whycap, "site %u: a record reference without a record name", i);
            agx_pp_close(pp);
            return -1;
        }
    }
    /* each site belongs to exactly the item that lists it: width inside the item; record references resolve */
    for (i = 0; i < pp->nitems; i++) {
        const agx_pp_item *it = &pp->items[i];

        for (j = 0; j < it->n_sites; j++) {
            agx_pp_site *st = &pp->sites[it->first_site + j];

            if ((uint64_t)st->offset + site_width(st->form) > it->length) {
                (void)fail(why, whycap, "item %s: site at +0x%x (form %u, %u bytes) leaves the item (0x%x bytes)", it->local, st->offset, st->form, site_width(st->form), it->length);
                agx_pp_close(pp);
                return -1;
            }
            if (st->flags & AGX_PP_SITE_RECORD) {
                uint32_t k;

                for (k = 0; k < pp->nitems; k++)
                    if (strcmp(pp->items[k].name, st->ref) == 0) {
                        st->ref_item = (int32_t)k;
                        break;
                    }
                if (st->ref_item < 0 || st->ref_off >= pp->items[st->ref_item].length) {
                    (void)fail(why, whycap, "item %s: the site at +0x%x references record %s +0x%x which is %s", it->local, st->offset, st->ref, st->ref_off,
                                st->ref_item < 0 ? "not in the pack" : "outside that record");
                    agx_pp_close(pp);
                    return -1;
                }
            }
        }
    }
    /* holes */
    for (i = 0; i < pp->nholes; i++) {
        const uint8_t *e = b + s[SEC_HOLE].off + HOLE_REC * i;

        pp->holes[i].offset = ld32(e);
        pp->holes[i].length = ld32(e + 4);
        pp->holes[i].kind = str_at(strt, strsz, ld32(e + 8), &bad);
        if (bad || !pp->holes[i].kind || ld32(e + 12) != 0) {
            (void)fail(why, whycap, "hole %u: bad string offset or reserved word", i);
            agx_pp_close(pp);
            return -1;
        }
    }
    for (i = 0; i < pp->nitems; i++) {
        const agx_pp_item *it = &pp->items[i];

        for (j = 0; j < it->n_holes; j++) {
            const agx_pp_hole *h = &pp->holes[it->first_hole + j];

            if ((uint64_t)h->offset + h->length > it->length) {
                (void)fail(why, whycap, "item %s: hole +0x%x+0x%x leaves the item (0x%x bytes)", it->local, h->offset, h->length, it->length);
                agx_pp_close(pp);
                return -1;
            }
        }
    }
    /* pipelines */
    for (i = 0; i < pp->npipes; i++) {
        const uint8_t *e = b + s[SEC_PIPE].off + PIPE_REC * i;
        agx_pp_pipe *p = &pp->pipes[i];
        int32_t *nm[6] = { &p->vs_esl, &p->fs_esl, &p->vs_code, &p->fs_code, &p->cf_table, &p->vs_const };

        p->index = ld32(e);
        p->flags = ld32(e + 4);
        p->vs_block_offset = ld32(e + 8); p->vs_flag_word = ld32(e + 12); p->vs_word2 = ld32(e + 16); p->vs_outputs_word = ld32(e + 20); p->vs_tail_word = ld32(e + 24);
        p->fs_block_offset = ld32(e + 28);
        for (j = 0; j < 7; j++)
            p->fs_words[j] = ld32(e + 32 + 4 * j);
        p->fs_cf_count = ld32(e + 60);
        p->fs_cf_va_low = ld32(e + 64);
        if (p->index != i || (p->flags & ~3u) || ld32(e + 92) != 0) {
            (void)fail(why, whycap, "pipeline %u: index %u, flags 0x%x or reserved word", i, p->index, p->flags);
            agx_pp_close(pp);
            return -1;
        }
        for (j = 0; j < 6; j++) {
            const char *n = str_at(strt, strsz, ld32(e + 68 + 4 * j), &bad);

            *nm[j] = -1;
            if (bad) {
                (void)fail(why, whycap, "pipeline %u: bad item-name string offset", i);
                agx_pp_close(pp);
                return -1;
            }
            if (n) {
                int k = agx_pp_find_local(pp, n);

                if (k < 0) {
                    (void)fail(why, whycap, "pipeline %u names the item %s which is not in the pack", i, n);
                    agx_pp_close(pp);
                    return -1;
                }
                *nm[j] = k;
            }
        }
    }
    /* properties */
    for (i = 0; i < pp->nprops; i++) {
        const uint8_t *e = b + s[SEC_PROP].off + PROP_REC * i;

        pp->props[i].group = str_at(strt, strsz, ld32(e), &bad);
        pp->props[i].key = str_at(strt, strsz, ld32(e + 4), &bad);
        pp->props[i].field = str_at(strt, strsz, ld32(e + 8), &bad);
        pp->props[i].value = ld64(e + 16);
        if (bad || !pp->props[i].group || !pp->props[i].key || !pp->props[i].field || ld32(e + 12) != 0) {
            (void)fail(why, whycap, "property %u: bad string offset or reserved word", i);
            agx_pp_close(pp);
            return -1;
        }
    }
    return 0;
}

int agx_pp_find_local(const agx_progpack *pp, const char *local)
{
    for (uint32_t i = 0; i < pp->nitems; i++)
        if (strcmp(pp->items[i].local, local) == 0)
            return (int)i;
    return -1;
}

int agx_pp_find_name(const agx_progpack *pp, const char *name)
{
    for (uint32_t i = 0; i < pp->nitems; i++)
        if (strcmp(pp->items[i].name, name) == 0)
            return (int)i;
    return -1;
}

const agx_pp_role *agx_pp_role_find(const agx_progpack *pp, const char *role)
{
    for (uint32_t i = 0; i < pp->nroles; i++)
        if (strcmp(pp->roles[i].name, role) == 0)
            return &pp->roles[i];
    return NULL;
}

int agx_pp_prop_get(const agx_progpack *pp, const char *group, const char *field, uint64_t *value)
{
    for (uint32_t i = 0; i < pp->nprops; i++)
        if (strcmp(pp->props[i].group, group) == 0 && strcmp(pp->props[i].field, field) == 0) {
            *value = pp->props[i].value;
            return 0;
        }
    return -1;
}

int agx_pp_key_has_records(const agx_progpack *pp, const char *vs_hash16, const char *fs_hash16)
{
    char want[64];
    const char *k = pp->key;
    uint32_t n = pp->key_len, i;
    int hv = 0, hf = 0;

    snprintf(want, sizeof want, "\"vs_record\":\"%s\"", vs_hash16);
    for (i = 0; i + strlen(want) <= n; i++)
        if (memcmp(k + i, want, strlen(want)) == 0) {
            hv = 1;
            break;
        }
    snprintf(want, sizeof want, "\"fs_record\":\"%s\"", fs_hash16);
    for (i = 0; i + strlen(want) <= n; i++)
        if (memcmp(k + i, want, strlen(want)) == 0) {
            hf = 1;
            break;
        }
    return hv && hf;
}

/* one site's VA into the bytes at p by its form: 0, or 1 / 2 / 3 = the VA does not fit an sh4 / shdr / jmp site */
int agx_pp_site_encode(uint32_t form, uint8_t *p, uint64_t va)
{
    switch (form) {
    case AGX_PP_FORM_Q64:
        for (int k = 0; k < 8; k++)
            p[k] = (uint8_t)(va >> (8 * k));
        return 0;
    case AGX_PP_FORM_ESL:
        agx_esl_pair_set(p, va);
        return 0;
    case AGX_PP_FORM_SH4: {
        uint64_t w = 0, nw;

        if ((va & 0xf) || (va >> 44))
            return 1;
        for (int k = 0; k < 8; k++)
            w |= (uint64_t)p[k] << (8 * k);
        nw = (w & ~AGX_RPL_SH4_MASK) | ((va >> 4) & AGX_RPL_SH4_MASK);
        for (int k = 0; k < 8; k++)
            p[k] = (uint8_t)(nw >> (8 * k));
        return 0;
    }
    case AGX_PP_FORM_SHDR:
        if ((va & 0x3f) || (va >> 48))
            return 2;
        agx_rpl_shdr_set(p, va);
        return 0;
    default:
        if ((va & 1) || (va >> 48))
            return 3;
        agx_rpl_jmp_set(p, va);
        return 0;
    }
}

int agx_pp_place(const agx_progpack *pp, uint32_t idx, const agx_pp_resolver *r, uint8_t *out, size_t cap, char *why, size_t whycap)
{
    const agx_pp_item *it;
    uint32_t j;

    if (!pp || !r || !out || idx >= pp->nitems)
        return fail(why, whycap, "bad arguments");
    it = &pp->items[idx];
    if (cap < it->length)
        return fail(why, whycap, "item %s: the buffer holds %zu bytes, the item has %u", it->local, cap, it->length);
    memcpy(out, it->payload, it->length);
    for (j = 0; j < it->n_sites; j++) {
        const agx_pp_site *st = &pp->sites[it->first_site + j];
        uint64_t va = 0, base = 0;
        uint8_t *p = out + st->offset;      /* the site lies inside the item: checked when the pack was opened */

        if (r->site_va && r->site_va(r->user, it, st, &va) == 0) {
            /* the caller decided */
        } else if (st->flags & AGX_PP_SITE_RECORD) {
            if (!r->record_va || r->record_va(r->user, st->ref, &va) != 0)
                return fail(why, whycap, "item %s: site +0x%x: no VA for the record %s", it->local, st->offset, st->ref);
            va += st->ref_off;
        } else {
            uint32_t t = st->target;

            if (!r->role_va || r->role_va(r->user, st->role, &base) != 0)
                return fail(why, whycap, "item %s: site +0x%x: no VA for the role %s", it->local, st->offset, st->role);
            if (st->flags & AGX_PP_SITE_PARAM) {
                uint32_t pt;

                if (r->param_target && r->param_target(r->user, it, st, &pt) == 0)
                    t = pt;
                else if (!(st->flags & AGX_PP_SITE_TARGET))
                    return fail(why, whycap, "item %s: parameter site +0x%x has no target", it->local, st->offset);
            } else if (!(st->flags & AGX_PP_SITE_TARGET)) {
                return fail(why, whycap, "item %s: fixed site +0x%x has no target", it->local, st->offset);
            }
            va = base + t;
        }
        switch (agx_pp_site_encode(st->form, p, va)) {
        case 0:
            break;
        case 1:
            return fail(why, whycap, "item %s: sh4 site +0x%x cannot encode VA 0x%llx (16-byte aligned, below 2^44)", it->local, st->offset, (unsigned long long)va);
        case 2:
            return fail(why, whycap, "item %s: shdr site +0x%x cannot encode VA 0x%llx (64-byte aligned, below 2^48)", it->local, st->offset, (unsigned long long)va);
        default:
            return fail(why, whycap, "item %s: jmp site +0x%x cannot encode VA 0x%llx (even, below 2^48)", it->local, st->offset, (unsigned long long)va);
        }
    }
    return 0;
}

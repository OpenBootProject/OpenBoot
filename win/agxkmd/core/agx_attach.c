// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Detach / attach: see agx_attach.h. */
#include <stddef.h>
#include "agx_attach.h"
#include "agx_regs.h"
#include "agx_probe.h"

_Static_assert(AGX_FWRES_COUNT <= AGX_DESC_MAX_RES, "descriptor: resources");
_Static_assert(AGX_KSM_BUFS <= AGX_DESC_MAX_KSM, "descriptor: ksm buffers");
_Static_assert(AGX_RB_COUNT <= AGX_DESC_MAX_RB, "descriptor: render buffers");
_Static_assert(AGX_MM_MAX_EXT <= AGX_DESC_MAX_EXT, "descriptor: extents");
_Static_assert(AGX_RPL_ARENA_PAGES / 8 <= AGX_DESC_ARENA_BITS, "descriptor: arena bitmap");
_Static_assert(sizeof(((struct agx_rnd_rpl *)0)->amap) <= AGX_DESC_ARENA_BITS, "descriptor: arena bitmap size");

/* ---- pure ---- */

uint32_t agx_desc_crc(const struct agx_desc *d)
{
    const uint8_t *p = (const uint8_t *)d;
    uint32_t c = 0xffffffffu;

    for (size_t i = 0; i < sizeof *d; i++) {
        uint8_t b = p[i];

        if (i >= offsetof(struct agx_desc, crc) && i < offsetof(struct agx_desc, crc) + 4)
            b = 0;
        c ^= b;
        for (unsigned k = 0; k < 8; k++)
            c = (c >> 1) ^ (0xedb88320u & (uint32_t)-(int32_t)(c & 1));
    }
    return ~c;
}

void agx_desc_seal(struct agx_desc *d)
{
    d->magic = AGX_DESC_MAGIC;
    d->version = AGX_DESC_VERSION;
    d->size = (uint32_t)sizeof *d;
    d->crc = 0;
    d->crc = agx_desc_crc(d);
}

uint64_t agx_attach_layout_id(void)
{
    uint64_t h = 0xcbf29ce484222325ull;
    const uint64_t v[] = {AGX_FWRES_COUNT, AGX_KSM_BUFS, AGX_RB_COUNT, AGX_MM_MAX_EXT, AGX_RTKIT_NSHMEM, AGX_RPL_ARENA_PAGES, AGX_UAT_ROOT_ENTRIES, AGX_UAT_TABLE_ENTRIES,
                          AGX_KSM_ENTRY_BYTES, AGX_KSM_UMA_BLOCKS, AGX_FWINIT_BLOCK_BYTES, sizeof(struct agx_desc), AGX_DESC_MAX_RSLOT, sizeof(struct agx_desc_rslots)};

    for (unsigned i = 0; i < sizeof v / sizeof v[0]; i++) {
        h ^= v[i];
        h *= 0x100000001b3ull;
    }
    return h;
}

int agx_desc_check(const struct agx_desc *d, uint64_t layout_id, const char **why)
{
    const char *w = NULL;
    int rc = 0;

    if (d == NULL) {
        w = "no descriptor";
        rc = 1;
    } else if (d->magic != AGX_DESC_MAGIC) {
        w = "bad magic";
        rc = 1;
    } else if (d->version != AGX_DESC_VERSION) {
        w = "unknown version";
        rc = 2;
    } else if (d->size != sizeof *d) {
        w = "bad size";
        rc = 3;
    } else if (agx_desc_crc(d) != d->crc) {
        w = "checksum mismatch";
        rc = 4;
    } else if (d->layout_id != layout_id) {
        w = "built for a different structure layout";
        rc = 5;
    }
    if (why != NULL)
        *why = w;
    return rc;
}

uint64_t agx_attach_ts_scan(const void *queue, unsigned slots, unsigned entry_bytes, uint64_t *last)
{
    const uint8_t *q = queue;
    uint64_t max = 0;

    for (unsigned i = 0; q != NULL && i < slots; i++) {
        uint64_t w = 0, ts;

        for (unsigned k = 8; k-- > 0;)
            w = w << 8 | q[(size_t)i * entry_bytes + k];
        ts = (w >> 2) & 0xffffffffffull;
        if (ts != 0 && (ts & (slots - 1)) == i && ts > max)
            max = ts;
    }
    if (last != NULL)
        *last = max;
    return max + 1;
}

/* ---- capture ---- */

static void cap_buf(struct agx_desc_buf *o, const struct agx_ksm_buf *b)
{
    *o = (struct agx_desc_buf){0};
    if (b->va == NULL)
        return;
    o->pa = b->pa;
    o->fwva = b->fwva;
    o->gpu = b->gpu;
    o->bytes = b->bytes;
}

static void cap_role(struct agx_desc_role *o, const struct agx_rtkit *rk, uint64_t guard_pa)
{
    *o = (struct agx_desc_role){0};
    o->up = 1;
    o->buf_flags = rk->buf_flags;
    o->announced = rk->announced;
    o->buf_va_next = rk->buf_va_next;
    o->crash_addr = rk->crashlog_offer.addr;
    o->crash_info = rk->crashlog_offer.unit | (uint32_t)rk->crashlog_offer.count << 8 | (uint32_t)rk->crashlog_offer.seen << 16;
    o->iop_power = rk->iop_power;
    o->guard_pa = guard_pa;
    for (unsigned i = 0; i < AGX_RTKIT_NSHMEM; i++) {
        if (rk->shmem[i].va == NULL)
            continue;
        o->shmem[i] = (struct agx_desc_shmem){.pa = rk->shmem[i].pa, .gpu_va = rk->shmem[i].gpu_va, .bytes = rk->shmem[i].bytes, .map_bytes = rk->shmem[i].map_bytes};
    }
}

agx_status agx_desc_capture(struct agx_desc *d, const struct agx_attach_ctx *c)
{
    agx_os *os;
    const struct agx_uat *u;
    unsigned nm = 0;

    if (d == NULL || c == NULL || c->dev[0] == NULL || c->uat == NULL || c->mm == NULL || c->fw == NULL || c->rtkit[0] == NULL || c->ksm == NULL || c->rnd == NULL)
        return AGX_EINVAL;
    os = c->dev[0]->os;
    if (os->coherent_pa == NULL)
        return AGX_EINVAL;
    u = c->uat;
    *d = (struct agx_desc){0};
    d->layout_id = agx_attach_layout_id();
    d->boot_word = c->boot_word;
    d->init_magic = c->init_magic;
    d->roles_up = 1u | (c->dev[1] != NULL && c->rtkit[1] != NULL ? 2u : 0u);
    d->flags = (c->ksm->gpu_r6 ? AGX_DESC_F_GPU_R6 : 0) | (c->ksm->cs_user ? AGX_DESC_F_CS_USER : 0) | (c->ksm->gen_layout ? AGX_DESC_F_GEN_LAYOUT : 0) |
               (c->ksm->gen_valloc ? AGX_DESC_F_GEN_VALLOC : 0) | (c->fw->params.fw1_present ? AGX_DESC_F_FW1_PRESENT : 0) |
               (c->dm_done ? AGX_DESC_F_DM_DONE : 0) | (c->rnd_queues ? AGX_DESC_F_RND_QUEUES : 0);
    d->pool_pa = c->pool_pa;
    d->pool_bytes = c->pool_bytes;
    d->pool_used = c->pool_used;
    d->pool_high = c->pool_high;
    d->pool_allocs = c->pool_allocs;
    d->pool_leaked_frees = c->pool_leaked_frees;
    /* init data */
    d->fw_n_res = AGX_FWRES_COUNT;
    for (unsigned i = 0; i < AGX_FWRES_COUNT; i++)
        d->fw_res[i] = (struct agx_desc_buf){.pa = c->fw->res[i].pa, .fwva = c->fw->res[i].fwva, .gpu = 0, .bytes = c->fw->res[i].bytes};
    if (c->fw->block1.va != NULL) {
        d->fw_has_block1 = 1;
        d->fw_block1 = (struct agx_desc_buf){.pa = c->fw->block1.pa, .fwva = c->fw->block1.fwva, .gpu = 0, .bytes = c->fw->block1.bytes};
    }
    /* UAT */
    d->uat_gptbat_pa = u->gptbat_pa;
    d->uat_root_pa[0] = u->root_pa[0];
    d->uat_root_pa[1] = u->root_pa[1];
    d->uat_shl2_pa = u->shl2_pa;
    d->uat_shl2_l3_page_pa = u->shl2_l3 ? os->coherent_pa(os, u->shl2_l3) : 0;
    d->uat_shl2_l3_pa_page_pa = u->shl2_l3_pa ? os->coherent_pa(os, u->shl2_l3_pa) : 0;
    for (unsigned b = 0; b < 2; b++)
        for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
            if (u->leaf[b][t] == NULL)
                continue;
            if (nm >= AGX_DESC_MAX_MIRROR)
                return AGX_EUNRESOLVED;
            d->uat_mirror[nm].bank = b;
            d->uat_mirror[nm].top = t;
            d->uat_mirror[nm].pa = os->coherent_pa(os, u->leaf[b][t]);
            if (d->uat_mirror[nm].pa == 0)
                return AGX_EUNRESOLVED;
            nm++;
        }
    d->uat_n_mirror = nm;
    /* mm */
    if (c->mm->n > AGX_DESC_MAX_EXT)
        return AGX_EUNRESOLVED;
    d->mm_n = c->mm->n;
    for (unsigned i = 0; i < c->mm->n; i++)
        d->mm_ext[i] = (struct agx_desc_ext){.va = c->mm->ext[i].va, .pa = c->mm->ext[i].pa, .len = c->mm->ext[i].len, .cls = (uint32_t)c->mm->ext[i].cls,
                                             .owner = c->mm->ext[i].owner, .band = (uint32_t)c->mm->ext[i].band};
    /* RTKit */
    cap_role(&d->role[0], c->rtkit[0], c->guard_pa[0]);
    if (d->roles_up & 2u)
        cap_role(&d->role[1], c->rtkit[1], c->guard_pa[1]);
    /* KSM */
    d->ksm_n = AGX_KSM_BUFS;
    d->ksm_cl_n = c->ksm->cl_n;
    d->ksm_cl_x = c->ksm->cl_x;
    d->ksm_cl_m = c->ksm->cl_m;
    d->ksm_va_next = c->ksm->va_next;
    for (unsigned i = 0; i < AGX_KSM_BUFS; i++)
        cap_buf(&d->ksm_b[i], &c->ksm->b[i]);
    if (c->ksm->low_va != NULL)
        d->ksm_low = (struct agx_desc_buf){.pa = c->ksm->low_pa, .bytes = c->ksm->low_bytes};
    if (c->ksm->rtb_va != NULL)
        d->ksm_rtb = (struct agx_desc_buf){.pa = c->ksm->rtb_pa, .bytes = c->ksm->rtb_bytes};
    /* render */
    d->rnd_allocated = c->rnd->allocated;
    if (c->rnd->allocated) {
        d->rnd_n = AGX_RB_COUNT;
        for (unsigned i = 0; i < AGX_RB_COUNT; i++)
            cap_buf(&d->rnd_b[i], &c->rnd->b[i]);
        d->rnd_alias[0] = c->rnd->pmb_alias;
        d->rnd_alias[1] = c->rnd->rtm_alias;
        d->rnd_alias[2] = c->rnd->pml_alias;
        d->rnd_alias[3] = c->rnd->opb_alias;
        if (c->rnd->rpl.arena_va != NULL) {
            d->arena_pa = c->rnd->rpl.arena_pa;
            for (unsigned i = 0; i < sizeof c->rnd->rpl.amap; i++) {
                d->arena_amap[i] = c->rnd->rpl.amap[i];
                d->arena_aalias[i] = c->rnd->rpl.aalias[i];
            }
        }
        if (c->rnd->rpl.own.have) {
            d->own_have = 1;
            d->own_pa = c->rnd->rpl.own.stage_pa;
            d->own_bytes = c->rnd->rpl.own.bytes;
            d->own_nseg = c->rnd->rpl.own.nseg;
            for (unsigned i = 0; i < AGX_RPL_MAXSEG; i++) {
                d->own_dst[i] = c->rnd->rpl.own.dst[i];
                d->own_size[i] = c->rnd->rpl.own.size[i];
                d->own_off[i] = c->rnd->rpl.own.off[i];
                d->own_alias[i] = c->rnd->rpl.own.alias[i];
            }
        }
    }
    return AGX_OK;
}

/* ---- adopt ---- */

static void *get(agx_os *os, uint64_t pa, uint64_t bytes)
{
    return pa != 0 && bytes != 0 ? os->adopt_coherent(os, pa, (size_t)bytes) : NULL;
}

static void adopt_buf(agx_os *os, struct agx_ksm_buf *b, const struct agx_desc_buf *s)
{
    *b = (struct agx_ksm_buf){0};
    if (s->pa == 0)
        return;
    b->pa = s->pa;
    b->fwva = s->fwva;
    b->gpu = s->gpu;
    b->bytes = (size_t)s->bytes;
    b->va = get(os, s->pa, s->bytes);
}

static agx_status adopt_role(agx_dev *dev, struct agx_rtkit *rk, const struct agx_desc_role *r, unsigned role, _Bool fw1)
{
    agx_os *os = dev->os;

    (void)agx_rtkit_init(rk, dev);
    rk->state = AGX_RTKIT_ROLLCALL_DONE;
    rk->gfx_ready = 1;
    rk->ready_seen = 1;
    rk->defer_ack = fw1;
    rk->buf_flags = r->buf_flags;
    rk->announced = r->announced;
    rk->buf_va_next = r->buf_va_next;
    rk->buf_va_base = role ? AGX_RTKIT_BUF_VA_FW1 : 0;
    rk->iop_power = (uint8_t)r->iop_power;
    rk->crashlog_offer = (struct agx_rtkit_offer){.addr = r->crash_addr, .unit = (uint8_t)(r->crash_info & 0xff), .count = (uint8_t)(r->crash_info >> 8 & 0xff), .seen = (r->crash_info >> 16 & 1) != 0};
    for (unsigned i = 0; i < AGX_RTKIT_NSHMEM; i++) {
        const struct agx_desc_shmem *s = &r->shmem[i];

        if (s->pa == 0)
            continue;
        rk->shmem[i].pa = s->pa;
        rk->shmem[i].gpu_va = s->gpu_va;
        rk->shmem[i].bytes = s->bytes;
        rk->shmem[i].map_bytes = s->map_bytes;
        rk->shmem[i].va = get(os, s->pa, s->map_bytes ? s->map_bytes : s->bytes);
        if (rk->shmem[i].va == NULL)
            return AGX_EUNRESOLVED;
    }
    return AGX_OK;
}

static agx_status adopt_uat(const struct agx_desc *d, struct agx_attach_ctx *c)
{
    struct agx_uat *u = c->uat;
    agx_os *os = c->dev[0]->os;

    *u = (struct agx_uat){.os = os};
    u->winram_top = c->dev[0]->winram_top;
    u->gptbat_pa = d->uat_gptbat_pa;
    u->root_pa[0] = d->uat_root_pa[0];
    u->root_pa[1] = d->uat_root_pa[1];
    u->gptbat = get(os, u->gptbat_pa, AGX_UAT_PAGE);
    u->root[0] = get(os, u->root_pa[0], AGX_UAT_PAGE);
    u->root[1] = get(os, u->root_pa[1], AGX_UAT_PAGE);
    if (!u->gptbat || !u->root[0] || !u->root[1])
        return AGX_EUNRESOLVED;
    u->map_phys = c->map_phys;
    u->unmap_phys = c->unmap_phys;
    u->shl2_pa = d->uat_shl2_pa;
    u->shl2 = c->map_phys ? c->map_phys(os, d->uat_shl2_pa, AGX_UAT_PAGE) : NULL;
    if (u->shl2 == NULL)
        return AGX_ENOMEM;
    u->fw_live = 1;
    /* the pde pointer of each used root entry is the table the root entry names; the leaf mirror (CPU pointers to the leaf tables) is one pool page per root entry whose
     * content is rebuilt here from the PDE table: the GPU's own tables are the truth */
    for (unsigned b = 0; b < 2; b++)
        for (unsigned t = 0; t < AGX_UAT_ROOT_ENTRIES; t++) {
            uint64_t e = u->root[b][t];

            if (e & 1)
                u->pde[b][t] = get(os, e & AGX_UAT_PA_MASK, AGX_UAT_PAGE);
        }
    for (unsigned i = 0; i < d->uat_n_mirror; i++) {
        const struct agx_desc_mirror *m = &d->uat_mirror[i];
        uint64_t **mir;
        uint64_t *pde;

        if (m->bank > 1 || m->top >= AGX_UAT_ROOT_ENTRIES)
            return AGX_EINVAL;
        pde = u->pde[m->bank][m->top];
        mir = get(os, m->pa, AGX_UAT_PAGE);
        if (pde == NULL || mir == NULL)
            return AGX_EUNRESOLVED;
        for (unsigned k = 0; k < AGX_UAT_TABLE_ENTRIES; k++)
            mir[k] = (pde[k] & 1) ? get(os, pde[k] & AGX_UAT_PA_MASK, AGX_UAT_PAGE) : NULL;
        u->leaf[m->bank][m->top] = mir;
    }
    /* the shared L2: the L3 tables this driver linked are the entries that name a page of the surviving pool */
    u->shl2_l3 = get(os, d->uat_shl2_l3_page_pa, AGX_UAT_PAGE);
    u->shl2_l3_pa = get(os, d->uat_shl2_l3_pa_page_pa, AGX_UAT_PAGE);
    if (u->shl2_l3 == NULL || u->shl2_l3_pa == NULL)
        return AGX_EUNRESOLVED;
    for (unsigned i = 0; i < AGX_UAT_SHL2_ENTRIES; i++) {
        uint64_t e = ((const volatile uint64_t *)u->shl2)[i];
        uint64_t pa = e & 0x1fffffff000ull;
        uint64_t *l3 = (e & 3) == 3 ? get(os, pa, AGX_UAT_PAGE) : NULL;

        u->shl2_l3[i] = l3;
        u->shl2_l3_pa[i] = l3 ? pa : 0;
    }
    return AGX_OK;
}

agx_status agx_attach_adopt(const struct agx_desc *d, struct agx_attach_ctx *c)
{
    agx_dev *d0, *d1;
    agx_os *os;
    agx_status st;
    uint32_t chip_info, chip, sub;
    const _Bool fw1 = (d->roles_up & 2u) != 0;
    uint64_t adopt_pa[AGX_FWRES_COUNT + 1];

    if (d == NULL || c == NULL || c->dev[0] == NULL || c->dev[0]->os == NULL || c->dev[0]->os->adopt_coherent == NULL || c->uat == NULL || c->mm == NULL || c->fw == NULL ||
        c->rtkit[0] == NULL || c->chans == NULL || c->ksm == NULL || c->rnd == NULL || (fw1 && (c->dev[1] == NULL || c->rtkit[1] == NULL)))
        return AGX_EINVAL;
    d0 = c->dev[0];
    os = d0->os;
    c->dm_done = (d->flags & AGX_DESC_F_DM_DONE) != 0;
    c->rnd_queues = (d->flags & AGX_DESC_F_RND_QUEUES) != 0;
    /* the device: the hardware tells the chip; the pointer fields are the caller's (the same ones the boot sets) */
    chip_info = agx_rd32(os, d0->gfx_base + AGX_GFX_CHIP_INFO_0);
    if ((st = agx_chip_decode(chip_info, &chip, &sub)) != AGX_OK) {
        agx_log(os, "agx attach: CHIP_INFO_0 0x%08x: not a known G17X chip/revision\n", chip_info);
        return st;
    }
    d0->chip_id = chip;
    d0->chip_subvariant = sub;
    d0->invalid_ctx_rec_free = 1; /* the earlier instance's detach removed its user contexts: their invalidated records are free */
    d0->uat = c->uat;
    d0->mm = c->mm;
    d0->fw = c->fw;
    d0->chans = c->chans;
    if ((st = adopt_uat(d, c)) != AGX_OK) {
        agx_log(os, "agx attach: UAT adopt failed: %d\n", (int)st);
        return st;
    }
    /* GPU VA bookkeeping */
    (void)agx_mm_init(c->mm, os, c->uat);
    for (unsigned i = 0; i < d->mm_n && i < AGX_MM_MAX_EXT; i++) {
        c->mm->ext[i] = (struct agx_mm_ext){.va = d->mm_ext[i].va, .pa = d->mm_ext[i].pa, .len = d->mm_ext[i].len, .cls = (enum agx_uat_class)d->mm_ext[i].cls,
                                           .owner = d->mm_ext[i].owner, .band = (enum agx_mm_band)d->mm_ext[i].band};
        c->mm->n = i + 1;
    }
    /* init data: the same computation as the boot's allocation, over the surviving buffers */
    for (unsigned i = 0; i < AGX_FWRES_COUNT; i++)
        adopt_pa[i] = d->fw_res[i].pa;
    adopt_pa[AGX_FWRES_COUNT] = d->fw_block1.pa;
    c->fw->role = 0;
    c->fw->params.fw1_present = (d->flags & AGX_DESC_F_FW1_PRESENT) != 0;
    c->fw->adopt_pa = adopt_pa;
    st = agx_fwinit_gart_build(AGX_FWINIT_PAGE_SHIFT, c->fw->gart);
    if (st == AGX_OK)
        st = agx_fwinit_alloc(d0, c->fw);
    c->fw->adopt_pa = NULL;
    if (st != AGX_OK) {
        agx_log(os, "agx attach: init data adopt failed: %d\n", (int)st);
        return st;
    }
    for (unsigned i = 0; i < AGX_FWRES_COUNT; i++)
        if (c->fw->res[i].fwva != d->fw_res[i].fwva || c->fw->res[i].bytes != d->fw_res[i].bytes) {
            agx_log(os, "agx attach: init data buffer %u differs from the descriptor (fwva 0x%llx / 0x%llx, bytes 0x%llx / 0x%llx)\n", i, (unsigned long long)c->fw->res[i].fwva,
                    (unsigned long long)d->fw_res[i].fwva, (unsigned long long)c->fw->res[i].bytes, (unsigned long long)d->fw_res[i].bytes);
            return AGX_EIO;
        }
    /* RTKit, both roles */
    if ((st = adopt_role(d0, c->rtkit[0], &d->role[0], 0, fw1)) != AGX_OK)
        return st;
    if (fw1) {
        d1 = c->dev[1];
        *d1 = *d0;
        d1->asc_base = d0->gfx_base + AGX_OFF_ASC_GFX1;
        d1->asc_rvbar_off = AGX_OFF_ASC_GFX1_REG1;
        d1->asc_started = 0;
        if ((st = adopt_role(d1, c->rtkit[1], &d->role[1], 1, 1)) != AGX_OK)
            return st;
    }
    /* channels: the rings are bound to the init data tables; the indices stay in the ring headers */
    if ((st = agx_chan_init_fw(d0, c->chans, c->fw)) != AGX_OK)
        return st;
    c->chans->submission_enabled = 1;
    /* KSM queue 0 */
    c->ksm->cl_n = d->ksm_cl_n;
    c->ksm->cl_x = d->ksm_cl_x;
    c->ksm->cl_m = d->ksm_cl_m;
    c->ksm->va_next = d->ksm_va_next;
    for (unsigned i = 0; i < AGX_KSM_BUFS; i++)
        adopt_buf(os, &c->ksm->b[i], &d->ksm_b[i]);
    for (unsigned i = 0; i < AGX_KSM_BUFS; i++)
        if (d->ksm_b[i].pa != 0 && c->ksm->b[i].va == NULL)
            return AGX_EUNRESOLVED;
    if (d->ksm_low.pa != 0) {
        c->ksm->low_pa = d->ksm_low.pa;
        c->ksm->low_bytes = (size_t)d->ksm_low.bytes;
        c->ksm->low_va = get(os, d->ksm_low.pa, d->ksm_low.bytes);
    }
    if (d->ksm_rtb.pa != 0) {
        c->ksm->rtb_pa = d->ksm_rtb.pa;
        c->ksm->rtb_bytes = (size_t)d->ksm_rtb.bytes;
        c->ksm->rtb_va = get(os, d->ksm_rtb.pa, d->ksm_rtb.bytes);
    }
    agx_rp2_set_big(c->ksm->b[AGX_KSM_B_BIG].va);
    agx_ksm_fwinit_in(c->ksm, &c->fw->params.ksm);
    /* from the shared memory: the next kick-queue timestamp, the record counter */
    c->ksm->ts = agx_attach_ts_scan(c->ksm->b[AGX_KSM_B_QUEUE].va, 256, AGX_KSM_ENTRY_BYTES, NULL);
    if (c->ksm->b[AGX_KSM_B_CL].va != NULL)
        c->ksm->cl_count = *(const volatile uint32_t *)((const uint8_t *)c->ksm->b[AGX_KSM_B_CL].va + AGX_KSM_CL_REC + 4) + 1u; /* the record carries the id of the last type-3 job */
    c->ksm->hw = 0; /* the doorbell words are written again before the first job, as after a recovery */
    /* render */
    if (d->rnd_allocated) {
        struct agx_rnd *r = c->rnd;
        uint64_t last = 0;

        agx_rnd_cfg_reset(&r->cfg);
        for (unsigned i = 0; i < AGX_RB_COUNT; i++) {
            adopt_buf(os, &r->b[i], &d->rnd_b[i]);
            if (d->rnd_b[i].pa != 0 && r->b[i].va == NULL)
                return AGX_EUNRESOLVED;
            r->lay.gpu[i] = r->b[i].gpu;
            r->lay.fw[i] = r->b[i].fwva;
        }
        r->lay.stamp_fw = c->ksm->b[AGX_KSM_B_STAMP].fwva;
        r->lay.hwm_gpu = c->ksm->b[AGX_KSM_B_HWM].gpu;
        r->pmb_alias = d->rnd_alias[0];
        r->rtm_alias = d->rnd_alias[1];
        r->pml_alias = d->rnd_alias[2];
        r->opb_alias = d->rnd_alias[3];
        r->allocated = 1;
        r->ts[0] = agx_attach_ts_scan(r->b[AGX_RB_KQ_TA].va, 256, AGX_KSM_ENTRY_BYTES, &last);
        r->last_ta_ts = last;
        r->ts[1] = agx_attach_ts_scan(r->b[AGX_RB_KQ_3D].va, 256, AGX_KSM_ENTRY_BYTES, &last);
        r->last_3d_ts = last;
        r->have_prev3d = last != 0;
        if (d->arena_pa != 0) {
            r->rpl.arena_pa = d->arena_pa;
            r->rpl.arena_va = get(os, d->arena_pa, AGX_RPL_ARENA_BYTES);
            if (r->rpl.arena_va == NULL)
                return AGX_EUNRESOLVED;
            for (unsigned i = 0; i < sizeof r->rpl.amap; i++) {
                r->rpl.amap[i] = d->arena_amap[i];
                r->rpl.aalias[i] = d->arena_aalias[i];
            }
        }
        if (d->own_have) {
            r->rpl.own.have = 1;
            r->rpl.own.stage_pa = d->own_pa;
            r->rpl.own.bytes = d->own_bytes;
            r->rpl.own.nseg = d->own_nseg;
            r->rpl.own.stage = get(os, d->own_pa, d->own_bytes);
            if (r->rpl.own.stage == NULL)
                return AGX_EUNRESOLVED;
            for (unsigned i = 0; i < AGX_RPL_MAXSEG; i++) {
                r->rpl.own.dst[i] = d->own_dst[i];
                r->rpl.own.size[i] = d->own_size[i];
                r->rpl.own.off[i] = d->own_off[i];
                r->rpl.own.alias[i] = d->own_alias[i];
            }
        }
    }
    return AGX_OK;
}

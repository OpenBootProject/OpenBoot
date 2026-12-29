// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx_chan.h"
#include "agx_rtkit.h"
#include "agx_winram.h"
#include "agx_submit_abi.h" /* agx_cmd_compute: the user compute job (agx_ksm_cl_user_compute_send) */

static void agx_chan_copy(uint8_t *dst, const uint8_t *src, size_t n)
{
    for (size_t i = 0; i < n; i++)
        dst[i] = src[i];
}

/* DataMemoryBarrier(2,3) = dmb ish between the entry stores and the index store;
 * clang/gcc __sync_synchronize on AArch64 is the same dmb ish, MSVC spells it __dmb(ISH) */
#if defined(_MSC_VER) && !defined(__clang__)
#include <intrin.h>
static void agx_chan_dmb(void) { __dmb(_ARM64_BARRIER_ISH); }
#else
static void agx_chan_dmb(void) { __sync_synchronize(); }
#endif

#ifndef AGX_RT_SPLIT /* the analysis notes (not published) experiment 3: 0 = the kext's list; 1 = only the 0x17e0 / 0x17d8 bracket of a ray-tracing job (0x101d0, 0xd478, 0x107a0, 0xd4a0 as a plain job);
                     * 2 = the ray-tracing registers without the bracket */
#define AGX_RT_SPLIT 0
#endif
#ifndef AGX_RT_PTC /* the analysis notes (not published) experiment 4: desc+0x558 of a ray-tracing job (halUpdatePTCMaxCount kext: min(user[0x2c] / n, 0x200) when above 0x60); 0 = 0x60 */
#define AGX_RT_PTC 0
#endif
#ifndef AGX_RT_UW /* gate 25: replay the captured RT user words (open3c-report.md): bit 0 = the mode words user[0x2f..0x32], bit 1 = the pointer / limit words user[0x3f..0x46]; 0 = leave them zero */
#define AGX_RT_UW 2
#endif

static agx_status ring_alloc(agx_dev *dev, struct agx_chan_ring *r, uint32_t entry_size, uint32_t role)
{
    r->entry_size = entry_size;
    r->role = role;
    r->entries_bytes = (size_t)entry_size * AGX_CHAN_SLOTS;
    r->owned = 1;
    r->hdr = agx_alloc_coherent(dev->os, sizeof(*r->hdr), 64, &r->hdr_pa);
    r->entries = agx_alloc_coherent(dev->os, r->entries_bytes, 64, &r->entries_pa);
    if (!r->hdr || !r->entries)
        return AGX_ENOMEM;
    return AGX_OK;
}

agx_status agx_chan_init(agx_dev *dev, struct agx_chans *chans)
{
    agx_status st;

    if (!dev || !dev->os || !chans)
        return AGX_EINVAL;
    for (size_t i = 0; i < sizeof(*chans); i++)
        ((uint8_t *)chans)[i] = 0;
    for (unsigned i = 0; i < AGX_CHAN_DM_RINGS; i++) {
        /* every DataMaster kick goes to the role-0 object */
        st = ring_alloc(dev, &chans->ring[i], sizeof(agx_dm_entry), 0);
        if (st != AGX_OK)
            goto fail;
    }
    for (unsigned role = 0; role < 2; role++) {
        st = ring_alloc(dev, &chans->ring[AGX_CHAN_RING_DEVCTL(role)], sizeof(agx_devctl_entry), role);
        if (st != AGX_OK)
            goto fail;
    }
    chans->send_kick = agx_rtkit_send_kick; /* kicks travel on endpoint 0x21 via role slot +0x8a8 [PROVEN code] */
    dev->chans = chans;
    return AGX_OK;
fail:
    agx_chan_fini(dev, chans);
    return st;
}

void agx_chan_fini(agx_dev *dev, struct agx_chans *chans)
{
    for (unsigned i = 0; i < AGX_CHAN_RINGS; i++) {
        struct agx_chan_ring *r = &chans->ring[i];
        /* a ring bound into the fwinit tables (owned = 0) is not ours to free: the tables are agx_fwinit_free's */
        if (r->owned && r->hdr)
            agx_free_coherent(dev->os, r->hdr, sizeof(*r->hdr));
        if (r->owned && r->entries)
            agx_free_coherent(dev->os, r->entries, r->entries_bytes);
        r->hdr = 0;
        r->entries = 0;
        r->hdr_pa = r->entries_pa = 0;
        r->hdr_gpu = r->entries_gpu = 0;
        r->owned = 0;
    }
    if (dev->chans == chans)
        dev->chans = 0;
}

/* nextEntry: full while (write+1) & 0xff == read; entry stores, dmb ish, then
 * setWriteIndex(write+1) as a u8. The kext sleeps 10 ms on the gate when full;
 * the caller gets AGX_EIO and retries. */
static agx_status ring_push(struct agx_chan_ring *r, const void *entry)
{
    uint32_t write = r->hdr->write & 0xff;
    uint32_t read = r->hdr->read & 0xff;

    if (((write + 1) & 0xff) == read)
        return AGX_EIO;
    agx_chan_copy(r->entries + (size_t)write * r->entry_size, entry, r->entry_size);
    agx_chan_dmb();
    r->hdr->write = (write + 1) & 0xff;
    return AGX_OK;
}

agx_status agx_chan_push_dm(struct agx_chans *chans, unsigned ring, const agx_dm_entry *e)
{
    agx_status st;

    if (!chans || !e || ring >= AGX_CHAN_DM_RINGS || e->type >= AGX_DM_TYPES)
        return AGX_EINVAL;
    st = ring_push(&chans->ring[ring], e);
    if (st != AGX_OK)
        return st;
    chans->ring[ring].last_slot = e->slot;
    chans->ring[ring].last_type = (uint8_t)e->type;
    return AGX_OK;
}

/* AGXK_CMD_TYPE_TO_FW_ROLE at <kext address>: role-1 opcodes listed, the rest of 0..0x3c role 0,
 * 0x3d..0x3f hold 100, 200, 300 */
static agx_status devctl_role(uint32_t op, unsigned *role)
{
    static const uint8_t role1[] = { 11, 12, 13, 15, 16, 17, 18, 24, 25, 29, 30, 34, 35, 36,
                                     42, 45, 48, 49, 52, 53, 54, 55, 56 };

    if (op > AGX_DC_OP_MAX)
        return AGX_EINVAL;
    if (op > AGX_DC_OP_ROLE_TABLE_LAST)
        return AGX_EUNRESOLVED;
    *role = 0;
    for (size_t i = 0; i < sizeof(role1); i++)
        if (role1[i] == op)
            *role = 1;
    return AGX_OK;
}

int agx_chan_devctl_role(uint32_t opcode)
{
    unsigned role;

    return devctl_role(opcode, &role) == AGX_OK ? (int)role : -1;
}

agx_status agx_chan_push_devctl(struct agx_chans *chans, const agx_devctl_entry *e)
{
    unsigned role;
    agx_status st;

    if (!chans || !e)
        return AGX_EINVAL;
    st = devctl_role(e->opcode, &role);
    if (st != AGX_OK)
        return st;
    st = ring_push(&chans->ring[AGX_CHAN_RING_DEVCTL(role)], e);
    if (st != AGX_OK)
        return st;
    chans->ring[AGX_CHAN_RING_DEVCTL(role)].last_opcode = e->opcode;
    return AGX_OK;
}

agx_status agx_chan_ringtab_write(void *state_block, const struct agx_chan_ringtab *t)
{
    uint64_t *q;

    if (!state_block || !t)
        return AGX_EINVAL;
    q = (uint64_t *)((uint8_t *)state_block + AGX_CHAN_RINGTAB_CONSUMER_PTR);
    q[0] = t->consumer_ptr;
    q[1] = t->cfi_ptr;
    q[2] = t->tail_ptr;
    q[3] = t->cmd_base;
    q[4] = t->event_hdr;
    q[5] = t->event_base;
    return AGX_OK;
}

static _Bool fw_tables_up(const struct agx_fwinit *fw)
{
    return fw && fw->res[AGX_FWRES_T1].va && fw->res[AGX_FWRES_T2].va;
}

static uint64_t t1_gpu(const struct agx_fwinit *fw, unsigned e) { return fw->res[AGX_FWRES_T1].fwva + fw->t1_off[e]; }
static uint64_t t2_gpu(const struct agx_fwinit *fw, unsigned e) { return fw->res[AGX_FWRES_T2].fwva + fw->t2_off[e]; }

agx_status agx_chan_ringtab_from_fw(const struct agx_fwinit *fw, struct agx_chan_ringtab *t)
{
    uint64_t hdr;

    if (!t || !fw_tables_up(fw))
        return AGX_EINVAL;
    hdr = t2_gpu(fw, AGX_CHAN_T2_DEVCTL_HDR_ROLE0);
    t->consumer_ptr = hdr + 0x00; /* read  G-2 sec 2 [PROVEN] */
    t->cfi_ptr = hdr + 0x10;      /* cfi */
    t->tail_ptr = hdr + 0x20;     /* write */
    t->cmd_base = t1_gpu(fw, AGX_CHAN_T1_DEVCTL_REC_ROLE0);
    t->event_hdr = t2_gpu(fw, AGX_CHAN_T2_EVENT_HDR);
    t->event_base = t2_gpu(fw, AGX_CHAN_T2_EVENT_REC);
    return AGX_OK;
}

agx_status agx_chan_dm_desc_from_chans(const struct agx_chans *chans, struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT])
{
    if (!chans || !d)
        return AGX_EINVAL;
    for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++)
        if (chans->ring[r].hdr_gpu == 0 || chans->ring[r].entries_gpu == 0)
            return AGX_EINVAL;
    for (unsigned k = 0; k < AGX_CHAN_DM_RINGS_PER_TYPE; k++)
        for (unsigned j = 0; j < AGX_DM_TYPES; j++) {
            const struct agx_chan_ring *r = &chans->ring[AGX_CHAN_RING_DM(j, k)];
            struct agx_chan_dm_desc *e = &d[AGX_DM_TYPES * k + j]; /* i = 3k + j (VR 2 T-2 [PROVEN]) */

            e->read_ptr = r->hdr_gpu + 0x00;
            e->cfi_ptr = r->hdr_gpu + 0x10;
            e->write_ptr = r->hdr_gpu + 0x20;
            e->entries = r->entries_gpu;
        }
    return AGX_OK;
}

agx_status agx_chan_dm_desc_write(void *state_block, const struct agx_chan_dm_desc d[AGX_CHAN_DM_DESC_COUNT])
{
    uint64_t *q;

    if (!state_block || !d)
        return AGX_EINVAL;
    q = (uint64_t *)((uint8_t *)state_block + AGX_CHAN_DM_DESC_BASE);
    for (unsigned i = 0; i < AGX_CHAN_DM_DESC_COUNT; i++) {
        q[4 * i + 0] = d[i].read_ptr;
        q[4 * i + 1] = d[i].cfi_ptr;
        q[4 * i + 2] = d[i].write_ptr;
        q[4 * i + 3] = d[i].entries;
    }
    return AGX_OK;
}

agx_status agx_chan_auxtab_from_fw(const struct agx_fwinit *fw, struct agx_chan_auxtab *a)
{
    if (!a || !fw_tables_up(fw))
        return AGX_EINVAL;
    /* table-2 entry index -> GPU-out slot; the six indices are also private constants in agx_fwring.c (keep the two in step) */
    a->log_hdr = t2_gpu(fw, 17);   /* e17 (log header), VR 2 T-3 [PROVEN]: slot 0xb28 */
    a->log_rec = t2_gpu(fw, 21);   /* e21 (log records), slot 0xb48 */
    a->trace_hdr = t2_gpu(fw, 18); /* e18 (trace header), slot 0xb30 */
    a->trace_rec = t2_gpu(fw, 23); /* e23 (trace records), slot 0xb50 */
    a->stat_hdr = t2_gpu(fw, 19);  /* e19 (statistics header), slot 0xb38 */
    a->stat_rec = t2_gpu(fw, 24);  /* e24 (statistics records), slot 0xb58 */
    return AGX_OK;
}

agx_status agx_chan_ringtab_from_fw1(const struct agx_fwinit *fw, struct agx_chan_ringtab *t)
{
    uint64_t hdr;

    if (!t || !fw_tables_up(fw))
        return AGX_EINVAL;
    hdr = t2_gpu(fw, AGX_CHAN_T2_DEVCTL_HDR_ROLE1);
    t->consumer_ptr = hdr + 0x00;
    t->cfi_ptr = hdr + 0x10;
    t->tail_ptr = hdr + 0x20;
    t->cmd_base = t1_gpu(fw, AGX_CHAN_T1_DEVCTL_REC_ROLE1);
    t->event_hdr = t2_gpu(fw, AGX_CHAN_T2_EVENT_HDR_ROLE1);
    t->event_base = t2_gpu(fw, AGX_CHAN_T2_EVENT_REC_ROLE1);
    return AGX_OK;
}

agx_status agx_chan_auxtab_from_fw1(const struct agx_fwinit *fw, struct agx_chan_auxtab *a)
{
    if (!a || !fw_tables_up(fw))
        return AGX_EINVAL;
    a->log_hdr = t2_gpu(fw, 27);
    a->log_rec = t2_gpu(fw, 31);
    a->trace_hdr = t2_gpu(fw, 28);
    a->trace_rec = t2_gpu(fw, 33);
    a->stat_hdr = t2_gpu(fw, 29);
    a->stat_rec = t2_gpu(fw, 34);
    return AGX_OK;
}

agx_status agx_chan_auxtab_write(void *state_block, const struct agx_chan_auxtab *a)
{
    uint64_t *q;

    if (!state_block || !a)
        return AGX_EINVAL;
    q = (uint64_t *)((uint8_t *)state_block + AGX_CHAN_AUXTAB_BASE);
    q[0] = a->log_hdr;
    q[1] = a->log_rec;
    q[2] = a->trace_hdr;
    q[3] = a->trace_rec;
    q[4] = a->stat_hdr;
    q[5] = a->stat_rec;
    return AGX_OK;
}

void agx_chan_dm_reset(struct agx_chans *chans)
{
    if (!chans)
        return;
    for (unsigned r = 0; r < AGX_CHAN_DM_RINGS; r++) {
        agx_chan_record *h = chans->ring[r].hdr;

        if (!h)
            continue;
        h->read = h->write; /* initFirmwareData :160-180: read := write, then cfi := write */
        h->cfi = h->write;
        agx_chan_dmb();
    }
}

/* bind ring r to table 2 entry h (header) and table 1 entry e (records) */
static void ring_bind(struct agx_chan_ring *r, const struct agx_fwinit *fw, unsigned h, unsigned e,
                      uint32_t entry_size, uint32_t role)
{
    const agx_fwinit_buf *b1 = &fw->res[AGX_FWRES_T1], *b2 = &fw->res[AGX_FWRES_T2];

    r->hdr = (agx_chan_record *)((uint8_t *)b2->va + fw->t2_off[h]);
    r->hdr_pa = b2->pa + fw->t2_off[h];
    r->hdr_gpu = b2->fwva + fw->t2_off[h];
    r->entries = (uint8_t *)b1->va + fw->t1_off[e];
    r->entries_pa = b1->pa + fw->t1_off[e];
    r->entries_gpu = b1->fwva + fw->t1_off[e];
    r->entry_size = entry_size;
    r->entries_bytes = (size_t)entry_size * AGX_CHAN_SLOTS;
    r->role = role;
    r->owned = 0;
}

/* index of the entry of tab[0..n) whose CPU slot is cpu_slot, or -1 */
static int slot_lookup(const agx_fwinit_entry *tab, unsigned n, unsigned cpu_slot)
{
    for (unsigned i = 0; i < n; i++)
        if (tab[i].cpu_slot == cpu_slot)
            return (int)i;
    return -1;
}

static const unsigned dm_obj_base[AGX_DM_TYPES] = { 0x3a8, 0x448, 0x4e8 }; /* TA, 3D, CL [PROVEN] */

agx_status agx_chan_init_fw(agx_dev *dev, struct agx_chans *chans, const struct agx_fwinit *fw)
{
    if (!dev || !dev->os || !chans || !fw_tables_up(fw))
        return AGX_EINVAL;
    for (size_t i = 0; i < sizeof(*chans); i++)
        ((uint8_t *)chans)[i] = 0;
    for (unsigned type = 0; type < AGX_DM_TYPES; type++)
        for (unsigned k = 0; k < AGX_CHAN_DM_RINGS_PER_TYPE; k++) {
            unsigned obj = dm_obj_base[type] + 0x28 * k;
            int h = slot_lookup(agx_fwinit_t2, AGX_FWINIT_T2_ENTRIES, obj + 8);
            int e = slot_lookup(agx_fwinit_t1, AGX_FWINIT_T1_ENTRIES, obj + 0x18);

            if (h < 0 || e < 0 || agx_fwinit_t1[e].size != AGX_CHAN_SLOTS * sizeof(agx_dm_entry) ||
                agx_fwinit_t2[h].size != sizeof(agx_chan_record)) {
                agx_log(dev->os, "agx_chan: no fwinit table entry for DataMaster ring type %u k %u (obj 0x%x)\n", type, k, obj);
                for (size_t i = 0; i < sizeof(*chans); i++)
                    ((uint8_t *)chans)[i] = 0;
                return AGX_EIO;
            }
            ring_bind(&chans->ring[AGX_CHAN_RING_DM(type, k)], fw, (unsigned)h, (unsigned)e, sizeof(agx_dm_entry), 0);
        }
    ring_bind(&chans->ring[AGX_CHAN_RING_DEVCTL(0)], fw, AGX_CHAN_T2_DEVCTL_HDR_ROLE0, AGX_CHAN_T1_DEVCTL_REC_ROLE0,
              sizeof(agx_devctl_entry), 0);
    ring_bind(&chans->ring[AGX_CHAN_RING_DEVCTL(1)], fw, AGX_CHAN_T2_DEVCTL_HDR_ROLE1, AGX_CHAN_T1_DEVCTL_REC_ROLE1,
              sizeof(agx_devctl_entry), 1);
    chans->send_kick = agx_rtkit_send_kick; /* [PROVEN code] */
    dev->chans = chans;
    return AGX_OK;
}

void agx_chan_devctl_reset(struct agx_chans *chans, _Bool fresh_boot)
{
    if (!chans)
        return;
    for (unsigned role = 0; role < 2; role++) {
        struct agx_chan_ring *r = &chans->ring[AGX_CHAN_RING_DEVCTL(role)];

        if (!r->hdr)
            continue;
        if (fresh_boot)
            r->hdr->write = 0;
        r->hdr->cfi = r->hdr->write;
        r->hdr->read = r->hdr->write;
        agx_chan_dmb();
    }
}

agx_status agx_chan_kick(agx_dev *dev, unsigned ring)
{
    struct agx_chans *chans;
    struct agx_chan_ring *r;
    agx_status st;

    if (!dev || !dev->chans || ring >= AGX_CHAN_RINGS)
        return AGX_EINVAL;
    chans = dev->chans;
    r = &chans->ring[ring];
    /* kickFirmware panics "Command submission is disabled!" */
    if (!chans->submission_enabled)
        return AGX_EINVAL;
    if (!chans->send_kick) {
        agx_log(dev->os, "agx_chan: no kick sender installed (role slot +0x8a8, endpoint 0x21)\n");
        return AGX_EUNRESOLVED;
    }
    if (ring < AGX_CHAN_DM_RINGS)
        return chans->send_kick(dev, 0, AGX_KICK_DM(r->last_slot, r->last_type));
    st = chans->send_kick(dev, r->role, AGX_KICK_DEVCTL);
    if (st != AGX_OK || r->role == 0)
        return st;
    if (r->last_opcode <= AGX_DC_OP_ROLE_TABLE_LAST && (AGX_KICK_DEVCTL_ALSO_ROLE0_MASK >> r->last_opcode) & 1)
        return chans->send_kick(dev, 0, AGX_KICK_DEVCTL);
    return AGX_OK;
}

agx_status agx_dm_entry_check(const agx_dm_entry *e, unsigned j, uint32_t n)
{
    if (!e || j >= AGX_DM_TYPES || e->type != j || e->channel == 0 || n == 0 || e->stamp >= n)
        return AGX_EINVAL;
    return AGX_OK;
}

/* ---- DataMaster channel state and header (VR2 Q6 [PROVEN], see agx_chan.h) ---- */
static void agx_chan_put32(uint8_t *b, size_t off, uint32_t v)
{
    for (unsigned i = 0; i < 4; i++)
        b[off + i] = (uint8_t)(v >> (8 * i));
}

static void agx_chan_put64(uint8_t *b, size_t off, uint64_t v)
{
    agx_chan_put32(b, off, (uint32_t)v);
    agx_chan_put32(b, off + 4, (uint32_t)(v >> 32));
}

agx_status agx_chan_dm_state_init(void *p, void *h, uint64_t hdr_fwva, uint64_t array_fwva, uint64_t param10, uint64_t param70, uint32_t pid, uint32_t n)
{
    uint8_t *ps = p, *hs = h;

    if (!p || !h || hdr_fwva == 0 || array_fwva == 0 || n == 0 || n > AGX_CHAN_N_MAX || (uint64_t)n * 8 > AGX_CHAN_ELEM_BYTES_G17X)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_CHAN_STATE_BYTES; i++)
        ps[i] = 0;
    agx_chan_put64(ps, 0x00, hdr_fwva);     /* resetChannelState:22-62 [PROVEN] */
    agx_chan_put64(ps, 0x08, array_fwva);
    agx_chan_put64(ps, 0x10, param10);
    agx_chan_put32(ps, 0x24, 0xffffffffu);
    agx_chan_put32(ps, 0x28, 4);
    agx_chan_put32(ps, 0x40, 0xffffffffu);
    agx_chan_put32(ps, 0x44, pid);
    agx_chan_put64(ps, 0x70, param70);
    agx_chan_put32(hs, 0x00, 0);
    agx_chan_put32(hs, 0x10, 0);
    agx_chan_put32(hs, 0x20, 0);
    agx_chan_put32(hs, 0x30, 0);
    agx_chan_put32(hs, 0x40, 0);
    agx_chan_put32(hs, 0x50, 0xffffffffu);
    agx_chan_put32(hs, AGX_CHAN_HDR_N, n);
    return AGX_OK;
}

agx_status agx_chan_dm_push(void *h, uint64_t *array, uint32_t n, uint64_t rec_fwva)
{
    volatile uint32_t *w = h;     /* H words: head +0x00 (firmware), producer +0x40, N +0x60 */
    volatile uint64_t *a = array;
    uint32_t head, slot;

    if (!h || !array || rec_fwva == 0 || n == 0 || (uint64_t)n * 8 > AGX_CHAN_ELEM_BYTES_G17X)
        return AGX_EINVAL;
    if (w[AGX_CHAN_HDR_N / 4] != n)
        return AGX_EINVAL;
    slot = w[0x40 / 4];
    head = w[0];
    if (slot >= n || head >= n)
        return AGX_EINVAL;
    if ((slot + 1) % n == head)   /* writeChannelCommandPointer:20-36 [PROVEN]: the kext spins here */
        return AGX_EAGAIN;
    a[slot] = rec_fwva;
    agx_chan_dmb();
    w[0x40 / 4] = (slot + 1) % n;
    return AGX_OK;
}

uint32_t agx_chan_dm_record_bytes(uint32_t type)
{
    switch (type) {   /* FUN_12450 jump table 0xfffffc0000013810 [PROVEN]; see agx_chan.h */
    case 0: return 0x9a0;
    case 1: return 0x2240;
    case 2: return 0x9e0;
    case 3: return 0x1040;
    case 4: return 0x48;
    case 5: return 0x18;
    case 7: return 0x60;
    case 9: return 0x88;
    case 0xc: return 0x18;
    case 0xe: return 0x18;
    case 0xf: return 0x88;
    case 0x10: return 0x18;
    case 0x12: return 0x48;
    default: return 0;   /* 6, 8, 0xa, 0xb, 0xd, 0x11, > 0x12: fatal in the firmware */
    }
}

agx_status agx_chan_barrier_build(const struct agx_chan_barrier_in *in, void *rec)
{
    if (!in || !rec || in->stamp_base_fwva == 0 || in->slot >= 0x20000000u)
        return AGX_EINVAL;   /* slot >= 0x20000000 (u32): for 0x20000000..0xdfffffff the kext traps, 4 * (int32)slot does not fit an int32 (setupBarrierCommand <kext address>-0xb50bf8 [PROVEN]);
                         for 0xe0000000..0xffffffff (negative int32) the kext does not trap and writes base + (uint32_t)(slot << 2) (<kext address> [PROVEN]),
                         the driver refuses them by fail-closed policy (the firmware uses +0x24 as an unbounded C index). A future caller must bound slot against numStamps before any record reaches a ring. */
    uint8_t *b = rec;
    for (size_t i = 0; i < AGX_CHAN_BARRIER_BYTES; i++)
        b[i] = 0;                                                        /* the four ranges the kext leaves unwritten stay 0 */
    agx_chan_put32(b, 0x00, AGX_CHAN_REC_BARRIER);                       /* VR3 Q5 [PROVEN] */
    agx_chan_put64(b, 0x04, in->stamp_base_fwva + 4ull * in->slot);      /* getStampOffset = slot << 2 [PROVEN] */
    agx_chan_put64(b, 0x0c, in->ksm_ts);
    agx_chan_put32(b, 0x14, in->queue_id);
    agx_chan_put32(b, 0x18, in->value);
    agx_chan_put32(b, 0x24, in->slot);
    agx_chan_put32(b, 0x28, in->x);
    agx_chan_put64(b, 0x2c, in->param);
    agx_chan_put32(b, 0x34, 1);
    return AGX_OK;                                                       /* +0x3c and +0x40 are 0 [PROVEN] */
}

/* ---- G17X SKSM kick queues (VR4 Q5 [PROVEN]); see agx_chan.h. Pure: no hardware, no call site. ---- */

#define KSM_PROD_MASK40 ((1ULL << 40) - 1)

agx_status agx_ksm_kick_encode(struct agx_ksm_q *k, const struct agx_ksm_kick_in *in, void *slot)
{
    uint8_t *s = slot;
    uint64_t w0, w1 = 0, next;

    if (!k || !in || !slot || k->q >= AGX_KSM_NQ || k->x > 3 || (k->prod >> 40) != 0 || in->rec_fwva == 0)
        return AGX_EINVAL;
    if (in->mcache_count > 64 || k->inflight > AGX_KSM_N)   /* driver policy, see agx_chan.h */
        return AGX_EINVAL;
    if (k->inflight == AGX_KSM_N)                           /* fn:108-118: the kext panics, the driver refuses */
        return AGX_EAGAIN;
    /* advance, fn:94-107: idx + 1; at N idx = 0 and the wrap counter += 0x100 */
    if ((k->prod & 0xffu) + 1u == AGX_KSM_N)
        next = (k->prod & ~0xffULL) + 0x100u;               /* N = 0x100 == the 8-bit index range: idx 0, counter bits 8..39 += 1 */
    else
        next = k->prod + 1;
    if ((next >> 40) != 0)                                  /* the counter would carry into bit 40: driver policy */
        return AGX_EINVAL;

    /* word 0, asm 0xbbb9e0-0xbbba2c [PROVEN] */
    w0 = (in->sig_flag ? 2ULL : 0) | ((k->prod & KSM_PROD_MASK40) << 2) | ((uint64_t)(k->q & 0x7f) << 42) |
         (in->mcache_count != 0 ? 1ULL << 58 : 0) | ((uint64_t)(k->x & 3) << 59) | (in->flag61 ? 1ULL << 61 : 0) | (in->flag63 ? 1ULL << 63 : 0);
    if (in->mcache_count != 0)
        w1 = ((uint64_t)in->m8 & 0x3f) | (((in->m0 >> 5) & ((1ULL << 38) - 1)) << 6) | ((uint64_t)((in->mcache_count - 1) & 0x3f) << 54);

    for (size_t i = 0; i < AGX_KSM_ENTRY_BYTES; i++)
        s[i] = 0;
    agx_chan_put64(s, 0x00, w0);
    agx_chan_put64(s, 0x08, w1);
    agx_chan_put64(s, 0x10, in->rec_fwva);
    agx_chan_put64(s, 0x18, in->chan_p_fwva);
    k->prod = next;
    k->inflight++;
    return AGX_OK;
}

agx_status agx_ksm_doorbell_words(const struct agx_ksm_q *k, uint64_t *word_a, uint64_t *word_b)
{
    if (!k || !word_a || !word_b || k->dm > 2 || k->x > 3 || k->q >= AGX_KSM_NQ || (k->k80 & 0x7ffffffffe0ULL) == 0)
        return AGX_EINVAL;   /* queue address 0 after the mask is refused too; dm > 2: the kext panics "Invalid DataMaster %u" (fn:37-40) */
    *word_a = ((uint64_t)k->q << 44) | 0x20080000021008ULL;                                     /* fn:41 [PROVEN] */
    *word_b = (((uint64_t)k->dm << 60) + (1ULL << 60)) | (k->k80 & 0x7ffffffffe0ULL) |         /* fn:42-44 [PROVEN] */
              ((uint64_t)((((4u - k->x) * 3u) + 0x3feu) & 0x3ffu) << 54);
    return AGX_OK;
}

agx_status agx_ksm_cfg_record(const struct agx_ksm_q *k, uint32_t in_191, uint32_t v190, uint32_t v154, uint32_t in_190, uint32_t v1e0, void *rec88)
{
    uint8_t *r = rec88;

    if (!k || !rec88 || k->q >= AGX_KSM_NQ || k->x > 3 || k->k80 == 0 || k->k88 == 0)
        return AGX_EINVAL;
    for (size_t i = 0; i < 0x88; i++)
        r[i] = 0;                                      /* +0x26, +0x2a, +0x36, +0x4a..+0x61, +0x6a, +0x6e and +0x86..+0x87 stay 0 */
    agx_chan_put64(r, 0x00, AGX_KSM_REC_CFG);          /* kext __TEXT file 0x4770 [PROVEN] */
    agx_chan_put64(r, 0x08, k->k80);
    agx_chan_put64(r, 0x10, k->k88);
    r[0x18] = (uint8_t)k->q;                           /* u16 q (q < 128) */
    r[0x19] = 0;
    agx_chan_put32(r, 0x1a, in_191 & 1u);
    agx_chan_put32(r, 0x1e, k->x);
    agx_chan_put32(r, 0x22, v190);
    agx_chan_put32(r, 0x32, v154);
    agx_chan_put64(r, 0x3e, ~0ULL);                    /* file 0x4a58 */
    agx_chan_put32(r, 0x46, 0xffffffffu);
    agx_chan_put32(r, 0x62, in_190 & 1u);
    agx_chan_put32(r, 0x66, v1e0);
    agx_chan_put64(r, 0x76, ~0ULL);
    agx_chan_put64(r, 0x7e, ~0ULL);
    return AGX_OK;
}

agx_status agx_ksm_count_record(uint16_t q, uint16_t count, uint8_t x, uint64_t value, uint32_t v190, void *rec18)
{
    uint8_t *r = rec18;

    if (!rec18 || q >= AGX_KSM_NQ || x > 3)
        return AGX_EINVAL;
    for (size_t i = 0; i < 0x18; i++)
        r[i] = 0;                                      /* +0x15..+0x17 stay 0 (policy) */
    agx_chan_put32(r, 0x00, AGX_KSM_REC_COUNT);
    r[0x04] = (uint8_t)q;
    r[0x05] = (uint8_t)(q >> 8);
    r[0x06] = (uint8_t)count;
    r[0x07] = (uint8_t)(count >> 8);
    r[0x08] = x;
    agx_chan_put64(r, 0x09, value);
    agx_chan_put32(r, 0x11, v190);
    return AGX_OK;
}

/* ---- G17X minimal job path (WORK-SUBMISSION-RE.md 2026-11-17); see agx_chan.h ---- */

agx_status agx_ksm_nop_record(uint64_t stamp_a, uint64_t stamp_b, uint32_t value, uint32_t index, uint32_t chan38, void *rec28)
{
    uint8_t *r = rec28;

    if (!rec28 || stamp_a == 0 || index >= AGX_KSM_NQ)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_KSM_NOP_BYTES; i++)
        r[i] = 0;
    agx_chan_put32(r, 0x00, AGX_KSM_REC_NOP);
    agx_chan_put64(r, 0x04, stamp_a);
    agx_chan_put64(r, 0x0c, stamp_b);
    agx_chan_put32(r, 0x14, value);
    agx_chan_put32(r, 0x18, index);
    agx_chan_put32(r, 0x1c, chan38);
    agx_chan_put32(r, 0x20, 1);
    return AGX_OK;
}

agx_status agx_ksm_nop_kick(uint64_t ts, uint64_t prev_ts, uint32_t q, uint32_t x, uint64_t rec_fwva, uint64_t p_fwva, void *slot200)
{
    uint8_t *s = slot200;

    if (!slot200 || q >= AGX_KSM_NQ || x > 3 || rec_fwva == 0 || (ts >> 40) != 0 || (prev_ts >> 40) != 0)
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_KSM_ENTRY_BYTES; i++)
        s[i] = 0;
    agx_chan_put64(s, 0x000, 2 | ts << 2 | (uint64_t)q << 42 | (uint64_t)x << 59);
    agx_chan_put64(s, 0x010, rec_fwva);
    agx_chan_put64(s, 0x018, p_fwva);
    agx_chan_put64(s, 0x020, 1);
    agx_chan_put64(s, 0x028, prev_ts | (uint64_t)q << 40);
    agx_chan_put64(s, 0x180, 1);
    return AGX_OK;
}

agx_status agx_ksm_addkicks_words(uint32_t q, uint32_t count, uint64_t *word_a, uint32_t *word_b)
{
    if (!word_a || !word_b || q >= AGX_KSM_NQ || count == 0)
        return AGX_EINVAL;
    *word_a = (uint64_t)q << 44 | 0x20080000021018ULL;
    *word_b = count;
    return AGX_OK;
}

/* CL channel context buffer layout (section F): S = (N*0x40 + (X + 10*N - 10)*0x1800 + 0x3ff) & ~0x3ff, size (2*S + N*0x800) | 0x400 */
uint32_t agx_ksm_cl_ctx_s(uint32_t n, uint32_t x)
{
    return (uint32_t)((n * 0x40ull + (x + 10ull * n - 10) * 0x1800ull + 0x3ff) & ~0x3ffull);
}

#define KSM_HWM_BYTES (AGX_UAT_PAGE + 0x40u * 0x50u) /* page + 0x40 * 0x50 (accel+0x700), page rounded by the allocator */

static uint32_t ksm_bytes(const struct agx_ksm *k, unsigned i)
{
    if (i == AGX_KSM_B_CTX) {
        uint32_t s = agx_ksm_cl_ctx_s(k->cl_n, k->cl_x);

        return (uint32_t)((((2ull * s + k->cl_n * 0x800ull) | 0x400) + AGX_UAT_PAGE - 1) & ~((uint64_t)AGX_UAT_PAGE - 1));
    }
    if (i == AGX_KSM_B_CS) /* the launch fault of run m3c5 was the first byte past a 16 KiB CS page: slack for hardware over-reads */
        return 0x10000u;
    if (i == AGX_KSM_B_UMA)
        return AGX_UMA_TABLE_BYTES;
    if (i == AGX_KSM_B_PBD)
        return AGX_PBD_TABLE_BYTES;
    if (i == AGX_KSM_B_UMAL)
        return AGX_KSM_UMAL_LIST_BYTES + (uint32_t)AGX_UAT_PAGE;
    if (i == AGX_KSM_B_UMAB)
        return AGX_KSM_UMA_BLOCK_BYTES * AGX_KSM_UMA_BLOCKS;
    if (i == AGX_KSM_B_OUT)
        return AGX_KSM_OUT_BYTES;
    if (i == AGX_KSM_B_BIG)
        return AGX_KSM_BIG_BYTES;
    if (i == AGX_KSM_B_ABI)
        return AGX_KSM_ABI_BYTES;
    if (i == AGX_KSM_B_Z58)
        return AGX_KSM_Z58_BYTES;
    if (i == AGX_KSM_B_HEAP)
        return AGX_KSM_HEAP_BYTES;
    if (i == AGX_KSM_B_SCR)
        return AGX_KSM_SCR_BYTES;
    if (i == AGX_KSM_B_HWM)
        return (uint32_t)((KSM_HWM_BYTES + AGX_UAT_PAGE - 1) & ~((uint64_t)AGX_UAT_PAGE - 1));
    return i < AGX_KSM_B_QUEUE ? AGX_KSM_CQ_BYTES : i == AGX_KSM_B_QUEUE ? AGX_KSM_QUEUE_BYTES : (uint32_t)AGX_UAT_PAGE;
}

/* The driver's VA allocator of the generated layout (gen_valloc): the next AGX_KSM_VA_ALIGN aligned range of the window, a guard gap after it. AGX_ENOMEM when the window is used up. */
static agx_status ksm_va_alloc(struct agx_ksm *k, uint64_t bytes, uint64_t *va)
{
    uint64_t at = (k->va_next + AGX_KSM_VA_ALIGN - 1) & ~(AGX_KSM_VA_ALIGN - 1);

    if (!bytes || at + bytes > AGX_KSM_VAWIN_BASE + AGX_KSM_VAWIN_BYTES)
        return AGX_ENOMEM;
    *va = at;
    k->va_next = at + bytes + AGX_KSM_VA_GUARD;
    return AGX_OK;
}

/* The GPU VA of one of the five user-window buffers (OUT, SCR, ABI, Z58, HEAP) for the layout of k: the macOS mirror VA, the AGX_KSM_GEN_* constant, or a range of the allocator. */
static agx_status ksm_user_va(struct agx_ksm *k, unsigned i, bool gen, bool valloc, uint64_t bytes, uint64_t *at)
{
    switch (i) {
    case AGX_KSM_B_OUT:
        *at = gen ? AGX_KSM_GEN_OUT_VA : AGX_KSM_OUT_VA;
        break;
    case AGX_KSM_B_SCR:
        *at = gen ? AGX_KSM_GEN_SCR_VA : AGX_KSM_SCR_VA;
        break;
    case AGX_KSM_B_ABI:
        *at = gen ? AGX_KSM_GEN_ABI_VA : AGX_KSM_ABI_VA;
        break;
    case AGX_KSM_B_Z58:
        *at = gen ? AGX_KSM_GEN_Z58_VA : AGX_KSM_Z58_VA;
        break;
    case AGX_KSM_B_HEAP:
        *at = gen ? AGX_KSM_GEN_HEAP_VA : AGX_KSM_HEAP_VA;
        break;
    default:
        return AGX_EINVAL;
    }
    return gen && valloc ? ksm_va_alloc(k, bytes, at) : AGX_OK;
}

agx_status agx_ksm_alloc(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k)
{
    agx_status st;
    uint8_t *p;
    uint64_t rec;

    bool r6, csu, gen, valloc;
    uint32_t n, x, m;
    uint64_t r6va = AGX_KSM_GPU_R6_BASE;

    if (!dev || !dev->os || !mm || !k)
        return AGX_EINVAL;
    r6 = k->gpu_r6;
    csu = k->cs_user;
    gen = k->gen_layout;
    valloc = k->gen_valloc;
    if (valloc && !gen)
        return AGX_EINVAL; /* the allocator places the generated layout only */
    n = k->cl_n;
    x = k->cl_x;
    m = k->cl_m;
    if (!n && !x && !m && dev->gfx_base) {
        uint32_t w2 = agx_rd32(dev->os, dev->gfx_base + AGX_GFX_CORE_CFG);

        n = (w2 >> 16 & 0xf) * (w2 >> 8 & 0xff);
        x = w2 & 0xff;
        m = n * x;
    }
    if (!n || !x || !m) {
        n = k->cl_n ? k->cl_n : AGX_KSM_CL_N_DEFAULT;
        x = k->cl_x ? k->cl_x : AGX_KSM_CL_X_DEFAULT;
        m = k->cl_m ? k->cl_m : AGX_KSM_CL_M_DEFAULT;
    }
    for (size_t i = 0; i < sizeof(*k); i++)
        ((uint8_t *)k)[i] = 0;
    k->gpu_r6 = r6;
    k->cs_user = csu;
    k->gen_layout = gen;
    k->gen_valloc = valloc;
    k->va_next = AGX_KSM_VAWIN_BASE;
    k->cl_n = n;
    k->cl_x = x;
    k->cl_m = m;
    for (unsigned i = 0; i < AGX_KSM_BUFS; i++) {
        struct agx_ksm_buf *b = &k->b[i];

        b->bytes = ksm_bytes(k, i);
        if (i >= AGX_KSM_B_CTX && !r6)
            continue; /* only a GPU view in range 6 makes them useful */
        if (i == AGX_KSM_B_PBD && !AGX_PBD_TABLE)
            continue;
        b->va = agx_alloc_coherent(dev->os, b->bytes, AGX_UAT_PAGE, &b->pa);
        if (!b->va)
            return AGX_ENOMEM;
        st = agx_winram_dev_check(dev, b->pa, b->bytes);
        /* Firmware mapping: band FW9 (GUESS), class FWBUF_RW = the firmware's uncached attribute (MAIR index 2, 0xF4). The firmware
         * stores into the channel header, the kick entries and the stamp words with at most a DSB, and its data cache is private:
         * through a cached mapping (SHARED_RW, MAIR index 0) those stores never reach RAM (hardware run gpu-real-m3b-2/-3: ring entries
         * consumed, H+0x00/H+0x30 unchanged; static pass 2026-11-17: no check between the entry and the stores). The kext maps the
         * header pool and the kick queue with option 0x800000084 (uncached); P, the array and the records are cached there and the
         * firmware cleans them before reading, which is harmless on an uncached page, so one class serves the whole set. */
        if (st == AGX_OK)
            st = agx_mm_map(mm, AGX_MM_BAND_FW9, b->pa, b->bytes, AGX_UAT_CLASS_FWBUF_RW, AGX_MM_OWNER_KSM, &b->fwva);
        if (i == AGX_KSM_B_UMAB && AGX_KSM_UMA_BLOCKS <= 8)
            r6va = (r6va + AGX_KSM_UMA_BLOCK_BYTES - 1) & ~(uint64_t)(AGX_KSM_UMA_BLOCK_BYTES - 1);
        if (st == AGX_OK && (i <= AGX_KSM_B_QUEUE || i == AGX_KSM_B_CL || i >= AGX_KSM_B_CTX) && r6) { /* the kext's placement: range 6, ctx 0 bank 0, flags 0x308 (class GPU_RW) */
            uint64_t at = i == AGX_KSM_B_CS && csu ? AGX_KSM_CS_USER_VA : r6va;

            if (i == AGX_KSM_B_OUT || i == AGX_KSM_B_SCR || i == AGX_KSM_B_ABI || i == AGX_KSM_B_Z58 || i == AGX_KSM_B_HEAP) /* the user-window buffers: mirror, own constants, or the allocator */
                st = ksm_user_va(k, i, gen, valloc, b->bytes, &at);
            if (i == AGX_KSM_B_BIG)
                at = k->b[AGX_KSM_B_OUT].gpu + AGX_KSM_BIG_OFF; /* replay relocations reach it as out_gpu + offset */
            if (i == AGX_KSM_B_UMAB && AGX_KSM_UMA_BLOCKS > 8)
                at = AGX_KSM_UMAB_FAR_VA; /* a big pool keeps clear of AGX_RND_R6_BASE (agx_chan.h) */
            if (st == AGX_OK)
                st = agx_uat_map(mm->uat, at, b->pa, b->bytes, AGX_UAT_CLASS_GPU_RW);
            if (st == AGX_OK)
                b->gpu = at;
            if (at == r6va)
                r6va += b->bytes;
        } else if (st == AGX_OK && i <= AGX_KSM_B_QUEUE) /* first guess: band SEGMENT, class SHARED_RW */
            st = agx_mm_map(mm, AGX_MM_BAND_SEGMENT, b->pa, b->bytes, AGX_UAT_CLASS_SHARED_RW, AGX_MM_OWNER_KSM, &b->gpu);
        if (st != AGX_OK)
            return st;
    }
    agx_rp2_set_big(k->b[AGX_KSM_B_BIG].va);
    if (r6) {
        /* UMA pool setup the macOS way (header comment of AGX_KSM_B_UMA): one filled 4 MiB block (agx_uma_state_filled), entries for slots 0 and 1 (the probe's pool ids, k->cl_uma) */
        struct agx_uma_state us;

        st = agx_uma_fill_lists(k->b[AGX_KSM_B_UMAL].va, AGX_KSM_UMAL_LIST_BYTES, (uint8_t *)k->b[AGX_KSM_B_UMAL].va + AGX_KSM_UMAL_LIST_BYTES, AGX_UAT_PAGE,
                                k->b[AGX_KSM_B_UMAB].gpu, AGX_KSM_UMA_BLOCK_BYTES, AGX_KSM_UMA_BLOCKS);
        if (st == AGX_OK)
            st = agx_uma_state_filled(&us, k->b[AGX_KSM_B_UMAL].gpu, k->b[AGX_KSM_B_UMAL].gpu + AGX_KSM_UMAL_LIST_BYTES, AGX_KSM_UMA_BLOCK_BYTES, AGX_KSM_UMA_BLOCKS);
        if (st == AGX_OK && AGX_UMA_RING)
            st = agx_uma_state_ring(&us, AGX_KSM_UMA_RING_ENTRIES);
        for (uint32_t slot = 0; st == AGX_OK && slot < 2; slot++)
            st = agx_uma_desc_load(k->b[AGX_KSM_B_UMA].va, slot, &us);
        if (st != AGX_OK)
            return st;
        agx_dcache_clean(dev->os, k->b[AGX_KSM_B_UMA].va, k->b[AGX_KSM_B_UMA].bytes);
        agx_dcache_clean(dev->os, k->b[AGX_KSM_B_UMAL].va, k->b[AGX_KSM_B_UMAL].bytes);
    }
    k->ts = 1; /* initial KSM TS (0x2850 block +0x2734) */
    p = k->b[AGX_KSM_B_REC].va;
    rec = k->b[AGX_KSM_B_REC].fwva;
    st = agx_chan_dm_state_init(p + AGX_KSM_PG_P, p + AGX_KSM_PG_H, rec + AGX_KSM_PG_H, rec + AGX_KSM_PG_ARRAY, 0, 0, 0, AGX_KSM_CHAN_N);
    agx_chan_put32(p, AGX_KSM_PG_P + 0x28, 0); /* priority k = CL ring 0: GUESS (agx_chan.h) */
    /* P+0x10 = the channel's time-stamp queue (resetChannelState kext, resetTimeStampQueueState kext):
     * the firmware links a type-3 record's notifier into it at completion; not read for a NOP */
    agx_chan_put64(p, AGX_KSM_PG_P + 0x10, k->b[AGX_KSM_B_CL].fwva + AGX_KSM_CL_TSQ);
    agx_chan_put64(k->b[AGX_KSM_B_CL].va, AGX_KSM_CL_TSQ + 8, k->b[AGX_KSM_B_CL].fwva + AGX_KSM_CL_TSQ);
    agx_dcache_clean(dev->os, k->b[AGX_KSM_B_CL].va, AGX_UAT_PAGE);
    agx_dcache_clean(dev->os, p, AGX_UAT_PAGE);
    return st;
}

agx_status agx_ksm_uctx_create(agx_dev *dev, struct agx_ksm *k, const struct agx_uat *base, struct agx_ksm_uctx *u, unsigned mirror, bool no_out)
{
    static const unsigned user[] = {AGX_KSM_B_ABI, AGX_KSM_B_SCR, AGX_KSM_B_Z58, AGX_KSM_B_HEAP, AGX_KSM_B_CS};
    static const unsigned m1[] = {AGX_KSM_B_UMA, AGX_KSM_B_UMAL, AGX_KSM_B_UMAB, AGX_KSM_B_CTX, AGX_KSM_B_HWM, AGX_KSM_B_PBD};
    agx_status st;

    if (!dev || !k || !base || !u || !k->gen_layout || !k->gpu_r6 || !k->b[AGX_KSM_B_OUT].gpu || !k->b[AGX_KSM_B_CS].gpu)
        return AGX_EINVAL;
    *u = (struct agx_ksm_uctx){0};
    u->mirror = mirror;
    u->no_out = no_out;
    st = agx_uat_ctx_init(&u->uat, base, dev->os);
    if (st != AGX_OK)
        return st;
    u->out_va = agx_alloc_coherent(dev->os, k->b[AGX_KSM_B_OUT].bytes, AGX_UAT_PAGE, &u->out_pa);
    if (!u->out_va)
        return AGX_ENOMEM;
    st = agx_winram_dev_check(dev, u->out_pa, k->b[AGX_KSM_B_OUT].bytes);
    for (size_t i = 0; st == AGX_OK && i < k->b[AGX_KSM_B_OUT].bytes; i++)
        ((uint8_t *)u->out_va)[i] = 0;
    if (st == AGX_OK)
        agx_dcache_clean(dev->os, u->out_va, k->b[AGX_KSM_B_OUT].bytes);
    if (st == AGX_OK && !no_out)
        st = agx_uat_map(&u->uat, k->b[AGX_KSM_B_OUT].gpu, u->out_pa, k->b[AGX_KSM_B_OUT].bytes, AGX_UAT_CLASS_GPU_RW);
    for (unsigned i = 0; st == AGX_OK && i < sizeof user / sizeof user[0]; i++)
        if (!(k->user_off & AGX_KSM_USER_OFF_VALID & (1u << user[i])))
            st = agx_uat_map(&u->uat, k->b[user[i]].gpu, k->b[user[i]].pa, k->b[user[i]].bytes, AGX_UAT_CLASS_GPU_RW);
    for (unsigned i = 0; st == AGX_OK && mirror >= 1 && i < sizeof m1 / sizeof m1[0]; i++)
        if (!(k->user_off & AGX_KSM_USER_OFF_VALID & (1u << m1[i])))
            st = agx_uat_map(&u->uat, k->b[m1[i]].gpu, k->b[m1[i]].pa, k->b[m1[i]].bytes, AGX_UAT_CLASS_GPU_RW);
    if (st == AGX_OK && mirror >= 2)
        st = agx_uat_map(&u->uat, k->b[AGX_KSM_B_CL].gpu, k->b[AGX_KSM_B_CL].pa, k->b[AGX_KSM_B_CL].bytes, AGX_UAT_CLASS_GPU_RW);
    u->ready = st == AGX_OK;
    return st;
}

int agx_ksm_uctx_reconcile(agx_dev *dev, struct agx_ksm *k, struct agx_ksm_uctx *u, unsigned ctx, uint32_t off)
{
    static const unsigned sw[] = {AGX_KSM_B_ABI, AGX_KSM_B_SCR, AGX_KSM_B_Z58, AGX_KSM_B_HEAP, AGX_KSM_B_CS, AGX_KSM_B_UMA, AGX_KSM_B_UMAL, AGX_KSM_B_UMAB, AGX_KSM_B_CTX, AGX_KSM_B_HWM, AGX_KSM_B_PBD};
    int n = 0;

    if (!dev || !k || !u || !k->gen_layout || !k->gpu_r6)
        return 0;
    off &= AGX_KSM_USER_OFF_VALID;
    for (unsigned i = 0; i < sizeof sw / sizeof sw[0]; i++) {
        const struct agx_ksm_buf *b = &k->b[sw[i]];
        const _Bool is_m1 = i >= 5, want = !(off >> sw[i] & 1) && (!is_m1 || u->mirror >= 1);
        const _Bool has = b->gpu != 0 && agx_uat_leaf_pa(&u->uat, b->gpu) == (b->pa & AGX_UAT_PA_MASK);
        agx_status st = AGX_OK;

        if (b->gpu == 0 || want == has)
            continue;
        if (has)
            st = agx_uat_unmap(&u->uat, b->gpu, b->bytes);
        else {
            st = agx_uat_map(&u->uat, b->gpu, b->pa, b->bytes, AGX_UAT_CLASS_GPU_RW);
            if (st == AGX_EUNRESOLVED)
                st = agx_uat_map_replace(&u->uat, b->gpu, b->pa, b->bytes, AGX_UAT_CLASS_GPU_RW);
        }
        if (st != AGX_OK) {
            agx_log(dev->os, "agx: ksm reconcile ctx %u: buffer %u at 0x%llx: %s refused, status %d\n", ctx, sw[i], (unsigned long long)b->gpu, has ? "unmap" : "map", (int)st);
            return -1;
        }
        n++;
    }
    if (n != 0 && agx_uat_ctx_invalidate_closed(dev, ctx) != AGX_OK) { /* SECS2: fail closed, see agx_rnd_reconcile */
        agx_log(dev->os, "agx: ksm reconcile ctx %u: the invalidate did not reach the GPU: %d buffer(s) changed but NOT done\n", ctx, n);
        return -1;
    }
    return n;
}

void agx_ksm_uctx_exchange_out(struct agx_ksm *k, struct agx_ksm_uctx *u)
{
    void *v = k->b[AGX_KSM_B_OUT].va;
    uint64_t p = k->b[AGX_KSM_B_OUT].pa;

    k->b[AGX_KSM_B_OUT].va = u->out_va;
    k->b[AGX_KSM_B_OUT].pa = u->out_pa;
    u->out_va = v;
    u->out_pa = p;
}

static volatile uint32_t *ksm_w32(const struct agx_ksm *k, unsigned buf, uint32_t off)
{
    return (volatile uint32_t *)((uint8_t *)k->b[buf].va + off);
}

static void ksm_q0(const struct agx_ksm *k, struct agx_ksm_q *kq)
{
    *kq = (struct agx_ksm_q){.q = AGX_KSM_Q0, .dm = AGX_DM_CL, .k80 = k->b[AGX_KSM_B_QUEUE].gpu, .k88 = k->b[AGX_KSM_B_QUEUE].fwva};
}

agx_status agx_ksm_queue_setup(agx_dev *dev, struct agx_chans *chans, struct agx_ksm *k, uint32_t etype)
{
    struct agx_chan_ring *r;
    struct agx_ksm_q kq;
    agx_dm_entry e = {0};
    uint8_t *p;
    uint64_t rec;
    agx_status st;

    if (!dev || !dev->os || !chans || !k || !k->b[AGX_KSM_B_REC].va || etype > 2)
        return AGX_EINVAL;
    r = &chans->ring[AGX_CHAN_RING_DM(AGX_DM_CL, 0)];
    p = k->b[AGX_KSM_B_REC].va;
    rec = k->b[AGX_KSM_B_REC].fwva;
    ksm_q0(k, &kq);
    /* record 0xf, NOP-path values: +0x1a = 1, +0x1e = x, +0x22 = dm 2, +0x32 = 0, +0x62 = 0 */
    st = agx_ksm_cfg_record(&kq, 1, AGX_DM_CL, 0, 0, 0, p + AGX_KSM_PG_CFG);
    if (st == AGX_OK)
        st = agx_chan_dm_push(p + AGX_KSM_PG_H, (uint64_t *)(p + AGX_KSM_PG_ARRAY), AGX_KSM_CHAN_N, rec + AGX_KSM_PG_CFG);
    e.channel = rec + AGX_KSM_PG_P;
    e.type = etype;
    e.stamp = (uint16_t)*ksm_w32(k, AGX_KSM_B_REC, AGX_KSM_PG_H + 0x40);
    e.slot = AGX_KSM_Q0;
    e.flags = 1;
    agx_dcache_clean(dev->os, p, AGX_UAT_PAGE);
    if (st == AGX_OK)
        st = agx_chan_push_dm(chans, AGX_CHAN_RING_DM(AGX_DM_CL, 0), &e);
    agx_dcache_clean(dev->os, r->entries, r->entries_bytes);
    agx_dcache_clean(dev->os, r->hdr, sizeof *r->hdr);
    if (st == AGX_OK) /* k = 0 in the kick, not the slot (AGX_KICK_DM's first field is the priority) */
        st = agx_rtkit_send_kick(dev, 0, AGX_KICK_DM(0, AGX_DM_CL));
    return st;
}

/* H+0x40 is the producer index: the firmware's head (H+0x00) and last applied end (H+0x30) reach it. P+0x1c is not part of the test: the
 * firmware keeps P cached and writes it back only at its next walk's clean. */
bool agx_ksm_queue_setup_done(const struct agx_chans *chans, const struct agx_ksm *k)
{
    const agx_chan_record *h;
    uint32_t end;

    if (!chans || !k || !k->b[AGX_KSM_B_REC].va)
        return false;
    h = chans->ring[AGX_CHAN_RING_DM(AGX_DM_CL, 0)].hdr;
    end = *ksm_w32(k, AGX_KSM_B_REC, AGX_KSM_PG_H + 0x40);
    return h->read == h->write && *ksm_w32(k, AGX_KSM_B_REC, AGX_KSM_PG_H) == end && *ksm_w32(k, AGX_KSM_B_REC, AGX_KSM_PG_H + 0x30) == end;
}

agx_status agx_ksm_hw_config(agx_dev *dev, struct agx_ksm *k)
{
    struct agx_ksm_q kq;
    uint64_t a, b;
    agx_status st;

    if (!dev || !dev->os || !k || !k->b[AGX_KSM_B_QUEUE].gpu)
        return AGX_EINVAL;
    if (k->hw)
        return AGX_OK;
    ksm_q0(k, &kq);
    st = agx_ksm_doorbell_words(&kq, &a, &b);
    if (st != AGX_OK)
        return st;
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_A_OFF, a);
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_B_OFF, b);
    /* the kext stores both halves of the set vector, high first (kext/e8c) */
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_PIO_KICK_SET + 8, kq.q >= 64 ? 1ULL << (kq.q & 63) : 0);
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_PIO_KICK_SET, kq.q < 64 ? 1ULL << (kq.q & 63) : 0);
    k->hw = 1;
    return AGX_OK;
}

/* addKicks(1) for queue AGX_KSM_Q0 through the port, the next TS, the mode-1 wake-up word */
static agx_status ksm_go(agx_dev *dev, struct agx_ksm *k)
{
    uint64_t a = 0;
    uint32_t cnt = 0;
    agx_status st = agx_ksm_addkicks_words(AGX_KSM_Q0, 1, &a, &cnt);

    if (st != AGX_OK)
        return st;
    if (k->go_hook)
        k->go_hook(k->go_ctx);
    agx_ksm_lsub_note(dev, AGX_KSM_Q0, k->ts); /* FWREC.md: the entry at k->ts is the one this doorbell submits */
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_A_OFF, a);
    agx_wr64(dev->os, dev->gfx_base + AGX_KSM_DOORBELL_B_OFF, cnt); /* 64-bit like the selector (kext/6730); a 32-bit store did nothing in run gpu-real-m3c */
    k->ts++;
    return agx_rtkit_send_kick(dev, 0, AGX_KICK_KSM_WAKE);
}

static uint8_t *lsub_entry(const agx_dev *dev, uint32_t q)
{
    const struct agx_fwinit *fw = dev != NULL ? dev->fw : NULL;

    if (fw == NULL || fw->res[AGX_FWRES_T1].va == NULL || q >= AGX_FWINIT_LSUB_QUEUES ||
        (size_t)fw->t1_off[AGX_FWINIT_T1_LSUB] + AGX_FWINIT_LSUB_QUEUES * AGX_FWINIT_LSUB_ENTRY > fw->res[AGX_FWRES_T1].bytes)
        return NULL;
    return (uint8_t *)fw->res[AGX_FWRES_T1].va + fw->t1_off[AGX_FWINIT_T1_LSUB] + (size_t)q * AGX_FWINIT_LSUB_ENTRY;
}

void agx_ksm_lsub_note(agx_dev *dev, uint32_t q, uint64_t ts)
{
    uint8_t *e = lsub_entry(dev, q);

    if (e == NULL || dev->os == NULL)
        return;
    /* the kext's two stores (kext): u32 valid at +0, u64 TS at +8; +4 is not written */
    *(volatile uint32_t *)e = 1;
    *(volatile uint64_t *)(e + 8) = ts;
    agx_dcache_clean(dev->os, e, AGX_FWINIT_LSUB_ENTRY);
}

void agx_ksm_lsub_sync(agx_dev *dev)
{
    uint8_t *e = lsub_entry(dev, 0);

    if (e != NULL && dev->os != NULL)
        agx_dcache_clean(dev->os, e, AGX_FWINIT_LSUB_QUEUES * AGX_FWINIT_LSUB_ENTRY);
}

int agx_ksm_lsub_get(const agx_dev *dev, uint32_t q, uint32_t *valid, uint64_t *ts)
{
    const uint8_t *e = lsub_entry(dev, q);

    if (e == NULL)
        return 0;
    if (valid != NULL)
        *valid = *(const volatile uint32_t *)e;
    if (ts != NULL)
        *ts = *(const volatile uint64_t *)(e + 8);
    return 1;
}

agx_status agx_ksm_nop_send(agx_dev *dev, struct agx_ksm *k, uint32_t value)
{
    uint64_t rec, ts, stamp;
    uint8_t *p, *slot;
    agx_status st = agx_ksm_hw_config(dev, k);

    if (st != AGX_OK)
        return st;
    if (!k->b[AGX_KSM_B_REC].va || !k->b[AGX_KSM_B_STAMP].fwva || k->ts == 0)
        return AGX_EINVAL;
    ts = k->ts;
    p = k->b[AGX_KSM_B_REC].va;
    rec = k->b[AGX_KSM_B_REC].fwva;
    stamp = k->b[AGX_KSM_B_STAMP].fwva;
    slot = (uint8_t *)k->b[AGX_KSM_B_QUEUE].va + (ts & 0xff) * AGX_KSM_ENTRY_BYTES;
    st = agx_ksm_nop_record(stamp + 4 * AGX_KSM_Q0, stamp + AGX_KSM_STAMP_B + 4 * AGX_KSM_Q0, value, AGX_KSM_Q0, 0, p + AGX_KSM_PG_NOP);
    if (st == AGX_OK)
        st = agx_ksm_nop_kick(ts, ts - 1, AGX_KSM_Q0, 0, rec + AGX_KSM_PG_NOP, rec + AGX_KSM_PG_P, slot);
    agx_dcache_clean(dev->os, p, AGX_UAT_PAGE);
    agx_dcache_clean(dev->os, slot, AGX_KSM_ENTRY_BYTES);
    if (st != AGX_OK)
        return st;
    return ksm_go(dev, k);
}

static uint64_t rd_slot0(const uint8_t *s)
{
    uint64_t v = 0;

    for (unsigned i = 8; i-- > 0;)
        v = v << 8 | s[i];
    return v;
}

#include "agx_store_mirror.h"
#include "agx_vendor_data.h"

/* Contents of the mirrored macOS resources (agx_store_mirror.h, capture cap-store post-run dumps); every other byte stays zero (zeroed allocation). */
static void agx_store_mirror_fill(struct agx_ksm *k)
{
    uint8_t *b;

    b = k->b[AGX_KSM_B_ABI].va;
    for (unsigned i = 0; i < sizeof(mir_abi); i++)
        b[i] = mir_abi[i];
    b = k->b[AGX_KSM_B_OUT].va;
    for (unsigned i = 0, s = 0; i < sizeof(mir_out_runs) / sizeof(mir_out_runs[0]); i++)
        for (unsigned j = 0; j < mir_out_runs[i].len; j++)
            b[mir_out_runs[i].off + j] = mir_out[s++];
    agx_chan_put64(k->b[AGX_KSM_B_SCR].va, AGX_KSM_SCR_TABLE, k->b[AGX_KSM_B_OUT].gpu);
    b = k->b[AGX_KSM_B_HEAP].va;
    for (unsigned i = 0; i < sizeof(mir_heap); i++)
        b[0x200 + i] = mir_heap[i];
}

/* Own layout: the generated table and descriptor runs, the out VA in the pointer-table slot (zeroed pool otherwise); the heap page stays zero (the shader lives in the
 * control-stream page, the helper programs are not used without the tail). */
static void agx_store_gen_fill(struct agx_ksm *k)
{
    agx_store_abi_fill(k->b[AGX_KSM_B_ABI].va);
    agx_store_desc_fill(k->b[AGX_KSM_B_OUT].va, k->b[AGX_KSM_B_Z58].gpu);
    agx_chan_put64(k->b[AGX_KSM_B_SCR].va, AGX_KSM_GEN_SCR_TABLE, k->b[AGX_KSM_B_OUT].gpu);
}

static agx_status cl_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, bool lists, bool run, const void *code, size_t len, const agx_cmd_compute *ucs)
{
    uint64_t fw, stamp, ts;
    uint8_t *c, *slot;
    uint32_t not_off = AGX_KSM_CL_NOTIFIER, thr_off = AGX_KSM_CL_THRESH;
    agx_status st = agx_ksm_hw_config(dev, k);

    if (st != AGX_OK)
        return st;
    if (!k->b[AGX_KSM_B_CL].va || !k->b[AGX_KSM_B_STAMP].fwva || k->ts == 0 || ctx >= 64)
        return AGX_EINVAL;
    ts = k->ts;
    c = k->b[AGX_KSM_B_CL].va;
    fw = k->b[AGX_KSM_B_CL].fwva;
    stamp = k->b[AGX_KSM_B_STAMP].fwva;
    slot = (uint8_t *)k->b[AGX_KSM_B_QUEUE].va + (ts & 0xff) * AGX_KSM_ENTRY_BYTES;
    if (k->cl_nbank) { /* experiment M3C-24: a notifier slot of its own per job, behind the time-stamp queue (the shared one is linked into the queue by every completion) */
        not_off = AGX_KSM_CL_TSQ + 0x40 + 0x100u * (k->cl_nbank - 1);
        thr_off = not_off + 0xd0;
        for (size_t i = 0; i < 0x100; i++)
            c[not_off + i] = 0;
    }
    for (size_t i = 0; i < AGX_KSM_CL_TSQ; i++) /* record, notifier and threshold word; the time-stamp queue stays */
        c[i] = 0;
    agx_chan_put32(c, AGX_KSM_CL_REC + 0x000, AGX_KSM_REC_CL);
    agx_chan_put64(c, AGX_KSM_CL_REC + 0x004, k->cl_count);
    agx_chan_put32(c, AGX_KSM_CL_REC + 0x00c, ctx);
    agx_chan_put64(c, AGX_KSM_CL_REC + 0x010, fw + not_off);
    agx_chan_put64(c, AGX_KSM_CL_REC + 0xf40, stamp + 4 * AGX_KSM_Q0);
    agx_chan_put64(c, AGX_KSM_CL_REC + 0xf48, stamp + AGX_KSM_STAMP_B + 4 * AGX_KSM_Q0);
    agx_chan_put32(c, AGX_KSM_CL_REC + 0xf50, value);
    agx_chan_put32(c, AGX_KSM_CL_REC + 0xf54, AGX_KSM_Q0);
    agx_chan_put64(c, AGX_KSM_CL_REC + 0xf60, ts);
    agx_chan_put64(c, not_off + 0x00, fw + thr_off);
    agx_chan_put32(c, not_off + 0x08, k->cl_count);
    agx_chan_put32(c, not_off + 0x10, 0x50);
    agx_chan_put32(c, thr_off, 1); /* incrementSubmittedKicks: one kick in this stage */
    k->cl_count++;
    st = agx_ksm_nop_kick(ts, ts - 1, AGX_KSM_Q0, 0, fw + AGX_KSM_CL_REC, k->b[AGX_KSM_B_REC].fwva + AGX_KSM_PG_P, slot);
    if (st != AGX_OK)
        return st;
    agx_chan_put64(slot, 0x178, 0x003fffffffffffffULL); /* accel+0x137a0[q] (kext) */
    if (lists) {
        struct agx_cl_regs_in in = {0};
        uint64_t gpu = k->b[AGX_KSM_B_CL].gpu;

        if (!gpu || !k->b[AGX_KSM_B_CTX].gpu || !k->b[AGX_KSM_B_HWM].gpu || !k->b[AGX_KSM_B_CS].gpu)
            return AGX_EINVAL; /* needs gpu_r6 */
        in.chan180 = k->b[AGX_KSM_B_CTX].gpu;
        in.chan178 = in.chan180 + agx_ksm_cl_ctx_s(k->cl_n, k->cl_x);
        in.chan188 = in.chan178 + agx_ksm_cl_ctx_s(k->cl_n, k->cl_x);
        in.chan190 = in.chan188 + (uint64_t)k->cl_n * 0x800;
        in.hwmetrics_gva = k->b[AGX_KSM_B_HWM].gpu;
        /* CDM stream Terminate (Mesa cmdbuf.xml "CDM Stream Terminate": block type 2 in bits 31:29, 8 bytes, G13-G15 layout: G17X UNCONFIRMED) */
        if (ucs) { /* COMPUTE.md: the control stream, state block, table and shader are the process's own 64 KiB buffer at ucs->cs.va (built by the UMD, range-checked by the caller); only the user words are ours */
            const uint64_t cs = ucs->cs.va;

            for (unsigned i = 0; i < 4; i++)
                in.user[0xe + i] = cs + AGX_CS_SLOTS_OFF + 8 * i;
            in.user[0xb] = cs + AGX_CS_SLOTS_OFF;
            in.user[0x13] = cs + AGX_CS_SCRATCH_OFF;
            in.user[0x14] = 0x1c00000002ull;
            in.user[0x18] = 0x1619c682ull;
            in.user[0x19] = 0xffffffff00000000ull;
            in.user[0x2f] = (ucs->flags & AGX_CMD_COMPUTE_F_CMPR) ? 0x104054bull : 0x54b;   /* RTVSUB: Apple's word of a kernel on a compressed chain (g6_genmips_*) */
            in.user[0x46] = 0x800000000ull;
        } else if (code) {
            const struct agx_rp2 *uwr = NULL; /* gate 25: the replay's captured user words (struct agx_rp2.uw) */
            const uint32_t usc = k->cl_usc ? k->cl_usc : AGX_CS_USC;
            uint32_t cod = k->cl_code ? k->cl_code : AGX_CS_CODE;

            st = agx_cdm_build_launch_at(k->b[AGX_KSM_B_CS].va, k->b[AGX_KSM_B_CS].gpu, code, len, usc, cod);
            if (st == AGX_OK && !k->cl_tail) { /* default since m3c15b: the 28-byte head, end instruction at 0x1c, no tail */
                for (unsigned o = 0x1c; o < AGX_ESL_MIN_BYTES; o += 4)
                    agx_chan_put32(k->b[AGX_KSM_B_CS].va, usc + o, 0);
                agx_chan_put32(k->b[AGX_KSM_B_CS].va, usc + 0x1c, 0x0eu);
            }
            if (st == AGX_OK && k->cl_store) {
                const enum agx_kernel kind = k->cl_store == 3 ? AGX_KERNEL_IOTA : k->cl_store == 4 ? AGX_KERNEL_COPY : k->cl_store == 5 ? AGX_KERNEL_ADDK : k->cl_store == 6 ? AGX_KERNEL_MULK : k->cl_store == 7 ? AGX_KERNEL_TAB : AGX_KERNEL_STORE;
                const uint32_t slot_off = k->gen_layout ? AGX_KSM_GEN_SCR_TABLE : AGX_KSM_SCR_TABLE;

                if (kind != AGX_KERNEL_STORE && !k->gen_layout)
                    return AGX_EINVAL; /* iota/copy are built on the generated layout only */
                const struct agx_ktab_ent *te = kind == AGX_KERNEL_TAB ? agx_ktab_any(k->cl_tab) : (const struct agx_ktab_ent *)0;

                if (te && te->cfg && (te->cfg->rp2 || te->cfg->big) && te->len > AGX_KTAB_CODE_MAX)
                    cod = AGX_KTAB_BIG_OFF; /* a long macOS shader: past the helper and the slots, in the 64 KiB CS buffer */
                if (kind != AGX_KERNEL_STORE) {
                    static const uint32_t one[3] = {1, 1, 1}, local[3] = {AGX_KERNEL_THREADS, 1, 1};

                    st = te && te->cfg ? agx_cdm_set_dims_ex(k->b[AGX_KSM_B_CS].va, te->cfg->grid, te->cfg->local, te->cfg->w0bits) : agx_cdm_set_dims(k->b[AGX_KSM_B_CS].va, one, local);
                    if (st != AGX_OK)
                        return st;
                    if (te && te->cfg && te->cfg->w1t) { /* launch word 1 template bits (replay: the captured 0x40) */
                        uint8_t *w1 = (uint8_t *)k->b[AGX_KSM_B_CS].va + 4;

                        agx_chan_put32(w1, 0, ((uint32_t)w1[0] | (uint32_t)w1[1] << 8 | (uint32_t)w1[2] << 16 | (uint32_t)w1[3] << 24) | (te->cfg->w1t & 0x3fffffu));
                    }
                }
                if (te && te->cfg && te->cfg->w10x) /* launch word 10 = 0x60000160 | bit 12 when a texture is written (captured 0x60001160) */
                    agx_chan_put32(k->b[AGX_KSM_B_CS].va, 40, 0x60000160u | te->cfg->w10x);
                if (te && te->cfg && te->cfg->rp2) { /* replay of another captured kernel: its state block, memory pages and relocations (zeros-replay-report.md) */
                    size_t blen = 0;

                    if (agx_rp2_indirect((uint8_t *)k->b[AGX_KSM_B_CS].va, te->cfg->rp2, k->b[AGX_KSM_B_OUT].gpu, te->cfg->w10x) < 0)
                        return AGX_EINVAL;
                    if ((st = agx_rp2_low_map(dev, k, te->cfg->rp2)) != AGX_OK)
                        return st;
                    uwr = te->cfg->rp2;

                    /* a block past 0x180 bytes (scenes3/r_rt: 0x2c2) may run up to the helper only when the code is not at AGX_CS_CODE */
                    const size_t stcap = cod >= AGX_KTAB_BIG_OFF && usc == AGX_CS_USC ? AGX_RP2_ST_MAX : 0x180;

                    st = agx_rp2_state_block((uint8_t *)k->b[AGX_KSM_B_CS].va + usc, stcap, &blen, te->cfg->rp2, k->b[AGX_KSM_B_CS].gpu + cod, k->b[AGX_KSM_B_CS].gpu + AGX_CS_HELPER,
                                             k->b[AGX_KSM_B_OUT].gpu);
                    if (st == AGX_OK && k->cl_rpv) { /* one-change variants of the replay (the bisect chains of zeros-replay-report.md): state block here, preamble after the shader is placed */
                        agx_rp2_variant((uint8_t *)k->b[AGX_KSM_B_CS].va + usc, NULL, te->cfg->rp2, k->cl_rpv);
                        if (k->cl_rpv & AGX_RPV_W0OFF) {
                            uint8_t *w0 = (uint8_t *)k->b[AGX_KSM_B_CS].va;

                            agx_chan_put32(w0, 0, ((uint32_t)w0[0] | (uint32_t)w0[1] << 8 | (uint32_t)w0[2] << 16 | (uint32_t)w0[3] << 24) & ~0x80000u);
                            agx_chan_put32(w0, 40, 0x60000160u);
                        }
                    }
                } else if (te && te->cfg && te->cfg->rp) { /* replay: Apple's state block, relocated (groups-capture-report.md) */
                    size_t blen = 0;

                    st = agx_rp_state_block((uint8_t *)k->b[AGX_KSM_B_CS].va + usc, 0x180, &blen, te->cfg->rp, k->b[AGX_KSM_B_CS].gpu + cod, k->b[AGX_KSM_B_SCR].gpu + slot_off,
                                            k->b[AGX_KSM_B_OUT].gpu + AGX_RP_DATA + 0x100, k->b[AGX_KSM_B_CS].gpu + AGX_CS_HELPER);
                } else if (te && te->cfg) { /* gate 3/5 kernel: its own pointer-table loads and SPECLM (the proven kernels take the unchanged path below); cl_grp: AGX_TAB_* experiments */
                    size_t blen = 0;

                    st = agx_esl_tab_block_ex((uint8_t *)k->b[AGX_KSM_B_CS].va + usc, 0x180, &blen, k->b[AGX_KSM_B_CS].gpu + cod, (k->cl_grp & AGX_TAB_CLS) ? te->len : len,
                                              k->b[AGX_KSM_B_SCR].gpu + slot_off, te->cfg, k->cl_grp & (AGX_TAB_TAIL | AGX_TAB_CLS), k->b[AGX_KSM_B_CS].gpu + AGX_CS_HELPER);
                } else
                    st = agx_esl_kernel_block((uint8_t *)k->b[AGX_KSM_B_CS].va + usc, kind, k->b[AGX_KSM_B_CS].gpu + cod, len, k->b[AGX_KSM_B_SCR].gpu + slot_off,
                                              k->b[AGX_KSM_B_ABI].gpu, k->cl_store != 2);
                if (st != AGX_OK)
                    return st;
                if (kind == AGX_KERNEL_TAB) {
                    if (agx_ktab_place_at((uint8_t *)k->b[AGX_KSM_B_CS].va, k->cl_tab, cod) == 0)
                        return AGX_EINVAL;
                    if (te && te->cfg && te->cfg->rp2 && k->cl_rpv)
                        agx_rp2_variant(NULL, (uint8_t *)k->b[AGX_KSM_B_CS].va + cod - 0x40, te->cfg->rp2, k->cl_rpv);
                } else
                    (void)agx_kernel_place((uint8_t *)k->b[AGX_KSM_B_CS].va, kind);
                if (!k->cl_fast) { /* experiment: a fast repeat skips the per-job zeroing, fills and cleans (M3C-24, host time between jobs) */
                    /* A job starts from the out buffer and the pointer-table page of a fresh boot (zero, then its own generated bytes), so kernels sent back to back on one boot
                     * (agxsys) never see what the job before left there (copy's descriptor area overlaps the iota/store one; slot qword 1). One job per boot: zero on zero. */
                    for (size_t i = 0; i < k->b[AGX_KSM_B_OUT].bytes; i++)
                        ((uint8_t *)k->b[AGX_KSM_B_OUT].va)[i] = 0;
                    for (size_t i = 0; i < k->b[AGX_KSM_B_SCR].bytes; i++)
                        ((uint8_t *)k->b[AGX_KSM_B_SCR].va)[i] = 0;
                    if (kind != AGX_KERNEL_STORE)
                        agx_store_abi_fill(k->b[AGX_KSM_B_ABI].va); /* descriptors and slot: agx_kernel_data_fill */
                    else if (k->gen_layout)
                        agx_store_gen_fill(k);
                    else
                        agx_store_mirror_fill(k);
                    if (kind == AGX_KERNEL_STORE)
                        agx_chan_put32(k->b[AGX_KSM_B_OUT].va, 0, 0xdeadbeefu); /* sentinel: the kernel must overwrite it with 0x12345678 */
                    else if (kind == AGX_KERNEL_TAB)
                        agx_ktab_data_fill(k->cl_tab, k->b[AGX_KSM_B_OUT].va, k->b[AGX_KSM_B_OUT].gpu, k->b[AGX_KSM_B_Z58].gpu, (uint8_t *)k->b[AGX_KSM_B_SCR].va + slot_off);
                    else
                        agx_kernel_data_fill(kind, k->b[AGX_KSM_B_OUT].va, k->b[AGX_KSM_B_OUT].gpu, k->b[AGX_KSM_B_Z58].gpu, (uint8_t *)k->b[AGX_KSM_B_SCR].va + slot_off);
                    agx_dcache_clean(dev->os, k->b[AGX_KSM_B_OUT].va, k->b[AGX_KSM_B_OUT].bytes);
                    if (te && te->cfg && te->cfg->rp2 && (te->cfg->rp2->lane || te->cfg->rp2->out_off >= AGX_KSM_BIG_OFF || te->cfg->big_bytes))
                        agx_dcache_clean(dev->os, k->b[AGX_KSM_B_BIG].va, k->b[AGX_KSM_B_BIG].bytes); /* the sentinel words, and no stale line over the GPU's result */
                    agx_dcache_clean(dev->os, k->b[AGX_KSM_B_SCR].va, k->b[AGX_KSM_B_SCR].bytes);
                    agx_dcache_clean(dev->os, k->b[AGX_KSM_B_ABI].va, k->b[AGX_KSM_B_ABI].bytes);
                    agx_dcache_clean(dev->os, k->b[AGX_KSM_B_HEAP].va, k->b[AGX_KSM_B_HEAP].bytes);
                }
            }
            if (st == AGX_OK && k->cl_state0) { /* probe: replace the minimal block by the bare end instruction (no LoadShader) */
                for (unsigned o = 0; o < AGX_ESL_MIN_BYTES; o += 4)
                    agx_chan_put32(k->b[AGX_KSM_B_CS].va, usc + o, 0);
                agx_chan_put32(k->b[AGX_KSM_B_CS].va, usc, k->cl_state0);
            }
            if (st == AGX_OK && k->cl_zero)
                for (unsigned o = 16; o < 28; o += 4)
                    agx_chan_put32(k->b[AGX_KSM_B_CS].va, o, 0);
            if (st != AGX_OK)
                return st;
            /* user words per the analysis notes: 0xb = 0, 0xe..0x11 = four distinct mapped 8-byte slots off the stream page, 0x2f = 0x54b, 0x3f..0x44 = 0 */
            for (unsigned i = 0; i < 4; i++)
                in.user[0xe + i] = k->b[AGX_KSM_B_CS].gpu + AGX_CS_SLOTS + 8 * i;
            /* macOS capture 2026-11-18 (capture/rec-dump.txt): user word 0xb (reg 0x1a510) is NOT 0, it is the base VA of the pool region that holds the four slots */
            in.user[0xb] = k->b[AGX_KSM_B_CS].gpu + AGX_CS_SLOTS;
            in.user[0x2f] = 0x54b;
            /* nonzero user words of the real macOS record (capture/rec-dump.txt, empty kernel) that the kext copies into the descriptor: 0x13 = a mapped VA
             * (desc+0x560), 0x14 = 2 | 0x1c << 32 (desc+0x568 / +0x774, register 0x101d8 = 0x1c), 0x18 = a per-job tag (desc+0x50c, high half of 0x1a540/0x14a8/0xa350),
             * 0x19 = 0xffffffff00000000 (desc+0x510), 0x46 = 8 << 32 (desc+0x5c0, register 0x1a0e8 = 8) */
            in.user[0x13] = k->b[AGX_KSM_B_CS].gpu + AGX_CS_SCRATCH;
            in.user[0x14] = 0x1c00000002ull;
            in.user[0x18] = 0x1619c682ull;
            in.user[0x19] = 0xffffffff00000000ull;
            in.user[0x46] = 0x800000000ull;
            /* gate 25 (open3c-report.md): the user words the capture's compute block has only in ray-tracing scenes (u[0x30]/u[0x31] mode words, u[0x3f..0x46] the RT unit's
             * pointer / limit registers), replayed as captured; AGX_RT_UW=0 leaves them zero */
            if (AGX_RT_UW && uwr && uwr->uw)
                for (uint32_t i = 0; i < uwr->nuw; i++) {
                    const uint64_t ix = uwr->uw[2 * i];

                    if (ix < 0x48 && (AGX_RT_UW >> (ix >= 0x3f ? 1 : 0) & 1))
                        in.user[ix] = uwr->uw[2 * i + 1];
                }
            if (k->cl_scratch) {
                in.user[0xb] = k->b[AGX_KSM_B_CS].gpu + AGX_CS_SCRATCH;
                for (unsigned i = 0x3f; i <= 0x44; i++)
                    in.user[i] = k->b[AGX_KSM_B_CS].gpu + AGX_CS_SCRATCH;
            }
            if (k->cl_ubase)
                in.user[0xb] = k->cl_ubase;
            in.uma_pool = k->cl_uma;
        } else {
            agx_chan_put32(k->b[AGX_KSM_B_CS].va, 0, 2u << 29);
            agx_chan_put32(k->b[AGX_KSM_B_CS].va, 4, 0);
        }
        if (!ucs)
            agx_dcache_clean(dev->os, k->b[AGX_KSM_B_CS].va, k->b[AGX_KSM_B_CS].bytes);
        in.user[0] = ucs ? ucs->cs.va : k->b[AGX_KSM_B_CS].gpu;
        in.ctx_id = ctx;
        in.accel_4a8 = k->cl_m;
        in.dupm_min = 1; /* vt+0x1100 / +0x1108, kext / bdee28 */
        in.dupm_max = 2;
        in.job_id = k->cl_jobid ? k->cl_jobid : value;
        st = agx_ksm_cl_reglist(&in, gpu + AGX_KSM_CL_REC, c + AGX_KSM_CL_REC);
        if (st == AGX_OK)
            st = agx_ksm_cl_kick_lists(c + AGX_KSM_CL_REC, gpu + AGX_KSM_CL_REC, slot);
        if (st != AGX_OK)
            return st;
        if (run)
            agx_chan_put64(slot, 0x000, rd_slot0(slot) & ~3ull);
    }
    agx_dcache_clean(dev->os, c, AGX_UAT_PAGE);
    agx_dcache_clean(dev->os, slot, AGX_KSM_ENTRY_BYTES);
    return ksm_go(dev, k);
}

static void cl_put16(uint8_t *b, size_t off, uint32_t v)
{
    b[off] = (uint8_t)v;
    b[off + 1] = (uint8_t)(v >> 8);
}

static size_t cl_entry(uint8_t *list, size_t n, uint32_t reg, unsigned flag, uint64_t val)
{
    agx_chan_put32(list, n * 12, (reg & 0x3fff8u) | (flag & 1u));
    agx_chan_put64(list, n * 12 + 4, val);
    return n + 1;
}

agx_status agx_ksm_cl_reglist(const struct agx_cl_regs_in *in, uint64_t rec_gpu, void *rec)
{
    uint8_t *r = rec, *l0, *l1;
    const uint64_t *u;
    size_t n = 0;
    uint64_t v, a, ctxid;
    const uint64_t mask = 0x7fffffffc00ull;

    if (!in || !rec || in->ctx_id >= 64)
        return AGX_EINVAL;
    ctxid = (uint64_t)in->ctx_id << 8 | (in->flush_id & 0x3f);
    u = in->user;
    l0 = r + AGX_CL_LIST0_OFF;
    l1 = r + AGX_CL_LIST1_OFF;
    for (size_t i = 0; i < AGX_CL_LIST0_MAX; i++)
        l0[i] = 0;
    for (size_t i = 0; i < AGX_CL_LIST0_MAX; i++)
        l1[i] = 0;
    v = in->v_base ? in->v_base : 0x154004200ull;
    v |= 1; /* bit 0 = !(desc+0x540 & 1), desc+0x540 = 0 */
    a = (in->job_id & 0xffffffffu) | (u[0x18] & 0xffffffffu) << 32; /* desc+0x50c = user[0x18] low u32 (processComputeSetup) */
    const bool rtm = (uint32_t)u[0x30] != 0; /* desc+0x5d8 = (int)user[0x30] != 0 (ray-tracing job, kext) */
    const bool rt_bracket = rtm && AGX_RT_SPLIT != 2, rt_regs = rtm && AGX_RT_SPLIT != 1; /* AGX_RT_SPLIT: the two halves of the ray-tracing mode apart (experiment only) */
    const uint64_t ptc = in->ptc_max ? in->ptc_max : rtm && AGX_RT_PTC ? (uint64_t)(AGX_RT_PTC) : 0x60;

    if (rt_bracket)
        n = cl_entry(l0, n, 0x17e0, 1, 1);
    n = cl_entry(l0, n, 0x1a510, 0, u[0xb]);
    n = cl_entry(l0, n, 0x1a420, 0, u[0]);
    n = cl_entry(l0, n, 0x1a4d0, 0, u[0xe]);
    n = cl_entry(l0, n, 0x1a4d8, 0, u[0xf]);
    n = cl_entry(l0, n, 0x1a4e0, 0, u[0x10]);
    n = cl_entry(l0, n, 0x1a4e8, 0, u[0x11]);
    n = cl_entry(l0, n, 0x1a440, 0, v);
    n = cl_entry(l0, n, 0x0d4a0, 1, rtm && !rt_regs ? u[0x2f] & ~0x40000ull : u[0x2f]); /* plain compute jobs carry 0x54b, the ray-tracing job 0x4054b (capture) */
    n = cl_entry(l0, n, 0x0d410, 1, in->dupm_min | in->dupm_max << 32);
    n = cl_entry(l0, n, 0x0a598, 1, ptc << 32 | 0x400020ull);
    n = cl_entry(l0, n, 0x1a458, 0, 0x10c08860ull);
    n = cl_entry(l0, n, 0x101d8, 1, (u[0x14] >> 32) & 0x7f); /* desc+0x774 = user[0x14] high u32 */
    n = cl_entry(l0, n, 0x1a088, 1, u[0x3f]);
    n = cl_entry(l0, n, 0x1a090, 1, u[0x40]);
    n = cl_entry(l0, n, 0x1a058, 1, u[0x41]);
    n = cl_entry(l0, n, 0x1a060, 1, u[0x42]);
    n = cl_entry(l0, n, 0x1a0b8, 1, u[0x43]);
    n = cl_entry(l0, n, 0x1a0c0, 1, u[0x44]);
    n = cl_entry(l0, n, 0x101d0, 1, rtm && !rt_regs ? 0 : ((u[0x30] & 0xffffffffull) & 0xffffffffffe0ffffull) | (u[0x30] >> 32) << 16); /* desc+0x5a0 / +0x5a8 = user[0x30] low / high u32 */
    n = cl_entry(l0, n, 0x0d478, 1, rtm && !rt_regs ? 0 : u[0x31] & 0xffffffffull); /* desc+0x5b0 = user[0x31] low u32 */
    n = cl_entry(l0, n, 0x1a0e8, 1, (u[0x46] >> 32) & ~7ull); /* desc+0x5c4 = user[0x46] high u32 */
    n = cl_entry(l0, n, 0x1a140, 1, (u[0x45] & 0xffffffull) | ((u[0x45] >> 32) >> 3) << 24); /* desc+0x5b8 / +0x5bc = user[0x45] low / high u32 */
    n = cl_entry(l0, n, 0x107a0, 1, rt_regs ? (u[0x46] & 0xffffffffull) << 16 | 0x1000000ull : 0xff0000ull);
    n = cl_entry(l0, n, 0x1a540, 0, a);
    n = cl_entry(l0, n, 0x014a8, 1, a);
    n = cl_entry(l0, n, 0x0a350, 1, a);
    n = cl_entry(l0, n, 0x0a730, 1, 0);
    n = cl_entry(l0, n, 0x10200, 1, ctxid);
    n = cl_entry(l0, n, 0x10428, 0, ctxid);
    n = cl_entry(l0, n, 0x14028, 0, (uint64_t)(int64_t)(int32_t)in->uma_pool);
    n = cl_entry(l0, n, 0x14070, 0, (in->hwmetrics_gva & 0x7ffffffffc0ull) | 1);
    n = cl_entry(l0, n, 0x10228, 1, in->chan188 & 0x7ffffffffc0ull);
    n = cl_entry(l0, n, 0x140a8, 0, in->chan190 & 0x7ffffffffc0ull);
    if (rt_bracket)
        n = cl_entry(l0, n, 0x017d8, 1, 1);
    n = cl_entry(l0, n, 0x10098, 1, (in->chan178 & mask) | 5);
    n = cl_entry(l0, n, 0x10090, 1, (in->chan178 & mask) + in->accel_4a8 * 0x1800);
    n = cl_entry(l0, n, 0x0a5c0, 1, (in->chan180 & mask) | 5);
    n = cl_entry(l0, n, 0x0a5c8, 1, (in->chan180 & mask) + in->accel_4a8 * 0x1800);
    cl_put16(r, 0x18, (uint32_t)n);
    n = cl_entry(l0, n, 0x0a730, 1, 0);
    n = cl_entry(l0, n, 0x1a440, 0, v | 8);
    cl_put16(r, 0x1a, (uint32_t)n);
    cl_put16(r, 0x1c, (uint32_t)n);
    n = cl_entry(l0, n, 0x0a598, 1, 0x6000400020ull);
    cl_put16(r, 0x1e, (uint32_t)n);
    agx_chan_put64(r, 0x740, rec_gpu + AGX_CL_LIST0_OFF);
    cl_put16(r, 0x748, (uint32_t)n);
    l0 = l1;
    n = 0;
    n = cl_entry(l0, n, 0x10098, 1, (in->chan180 & mask) | 5);
    n = cl_entry(l0, n, 0x10090, 1, (in->chan180 & mask) + in->accel_4a8 * 0x1800);
    n = cl_entry(l0, n, 0x0a5c0, 1, (in->chan178 & mask) | 5);
    n = cl_entry(l0, n, 0x0a5c8, 1, (in->chan178 & mask) + in->accel_4a8 * 0x1800);
    agx_chan_put64(r, 0xe60, rec_gpu + AGX_CL_LIST1_OFF);
    cl_put16(r, 0xe68, (uint32_t)n);
    return AGX_OK;
}

agx_status agx_cdm_build_launch(void *page, uint64_t gpu, const void *code, size_t len)
{
    return agx_cdm_build_launch_at(page, gpu, code, len, AGX_CS_USC, AGX_CS_CODE);
}

agx_status agx_cdm_build_launch_at(void *page, uint64_t gpu, const void *code, size_t len, uint32_t usc_off, uint32_t code_off)
{
    uint8_t *b = page;
    const uint8_t *src = code;
    uint64_t sva = gpu + usc_off;
    size_t o = 0;

    if (!page || !code || len == 0 || len > 0x100 || (gpu & 0x3f))
        return AGX_EINVAL;
    for (size_t i = 0; i < AGX_UAT_PAGE; i++)
        b[i] = 0;
    /* G17X direct launch, 10 words (U:ComputeContext::performEnqueueKernel, the analysis notes): word 0 mode 0 and the two state-size fields
     * (n15c at 14:3), word 1 = A[47:38] at 31:22 | n158 at 20:3, word 2 = A >> 6, word 3 = 0x40000001, thread counts, local sizes. */
    agx_chan_put32(b, 0, AGX_CS_N15C << 3);
    agx_chan_put32(b, 4, (uint32_t)(sva >> 38 & 0x3ff) << 22 | AGX_CS_N158 << 3);
    agx_chan_put32(b, 8, (uint32_t)(sva >> 6));
    agx_chan_put32(b, 12, 0x40000001u);
    for (int i = 0; i < 3; i++) {
        agx_chan_put32(b, 16 + 4 * i, 1); /* thread counts */
        agx_chan_put32(b, 28 + 4 * i, 1); /* local size */
    }
    o = 40;
    agx_chan_put32(b, o, 0x60000160u); /* Barrier (FenceToken, same as Mesa) */
    o += 4;
    agx_chan_put32(b, o, 0x40000000u); /* end of stream */
    /* State block at AGX_CS_USC: the 32-byte minimal ESL program loading the shader at AGX_CS_CODE (the project notes section 2; the shader VA is 64-aligned
     * because the page is). Validity of `stop` 0x0088 on G17: unknown. */
    for (size_t i = 0; i < len; i++)
        b[code_off + i] = src[i];
    agx_esl_helper_copy(b + AGX_CS_HELPER);
    {
        agx_status st = agx_esl_min_block(b + usc_off, gpu + code_off, len);

        return st != AGX_OK ? st : agx_esl_set_helper(b + usc_off, gpu + AGX_CS_HELPER);
    }
}

static uint64_t cl_listword(uint64_t gpu, uint32_t count)
{
    return (gpu >> 5 & 0x3fffffffffull) | (uint64_t)(count & 0x7f) << 43;
}

agx_status agx_ksm_cl_kick_lists(const void *rec, uint64_t rec_gpu, void *slot200)
{
    const uint8_t *r = rec;

    if (!rec || !slot200 || rec_gpu == 0)
        return AGX_EINVAL;
    agx_chan_put64(slot200, 0x150, cl_listword(rec_gpu + AGX_CL_LIST0_OFF, r[0x18] | (uint32_t)r[0x19] << 8));
    agx_chan_put64(slot200, 0x158, cl_listword(rec_gpu + AGX_CL_LIST1_OFF, r[0xe68] | (uint32_t)r[0xe69] << 8));
    return AGX_OK;
}

agx_status agx_ksm_cl_skip_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx)
{
    return cl_send(dev, k, value, ctx, false, false, NULL, 0, NULL);
}

agx_status agx_ksm_cl_lists_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, bool run)
{
    return cl_send(dev, k, value, ctx, true, run, NULL, 0, NULL);
}

agx_status agx_ksm_cl_launch_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, const void *code, size_t len)
{
    if (!code || len == 0 || len > 0x100)
        return AGX_EINVAL;
    return cl_send(dev, k, value, ctx, true, true, code, len, NULL);
}

/* COMPUTE.md: one compute launch whose buffers live in the submitter's own address space (user context ctx, 1..): everything cl_send does for the kernel table, but the control stream is
 * rec->cs.va (user word 0) and user words 0xb, 0xe..0x11, 0x13 are derived from it; nothing is written into the KSM's CS page and no probe knob applies. The caller has validated rec
 * (agx_submit_validate_mapped) and checked cs and data[] against the context's mapped memory, and cleaned the CPU caches of them. */
agx_status agx_ksm_cl_user_compute_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t ctx, const agx_cmd_compute *rec)
{
    if (!k || !rec || ctx == 0 || ctx >= 64 || rec->cs.size != AGX_CS_BYTES)
        return AGX_EINVAL;
    k->cl_scratch = 0; /* a knob a probe left armed must not reach a user job */
    k->cl_ubase = 0;
    k->cl_uma = 0;
    return cl_send(dev, k, value, ctx, true, true, NULL, 0, rec);
}

/* The two proven compute jobs, as the EL2 probe's `nop 0x400` (run gpu-real-m3c15b) and `nop 0x10400` (run gpu-real-m3c18a) send them: context 0,
 * the 64-byte G17 minimal kernel (`0e 00 00 00` end of shader, `06 00` filler), no tail, UMA pool id 0; store = the macOS store kernel with the four
 * register moves (cl_store 1). Every probe knob is reset here, so a caller cannot leave a negative control armed. */
static agx_status compute_job(agx_dev *dev, struct agx_ksm *k, uint32_t value, uint32_t cl_store)
{
    uint8_t code[64];

    if (!k)
        return AGX_EINVAL;
    k->cl_scratch = 0;
    k->cl_tail = 0;
    k->cl_ubase = 0;
    k->cl_uma = 0;
    k->cl_state0 = 0;
    k->cl_zero = 0;
    k->cl_store = cl_store;
    for (unsigned i = 0; i < sizeof code; i++)
        code[i] = i < 4 ? (i == 0 ? 0x0e : 0x00) : (i & 1) ? 0x00 : 0x06;
    return agx_ksm_cl_launch_send(dev, k, value, k->cl_ctx, code, sizeof code);
}

agx_status agx_ksm_compute_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, bool store)
{
    return compute_job(dev, k, value, store ? 1u : 0u);
}

/* The M3C-20 jobs: `nop 0x30400` (iota) and `nop 0x40400` (copy) of the EL2 probe, on the generated layout. */
agx_status agx_ksm_kernel_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, enum agx_kernel kind)
{
    if (!k || (kind != AGX_KERNEL_IOTA && kind != AGX_KERNEL_COPY && kind != AGX_KERNEL_ADDK && kind != AGX_KERNEL_MULK) || !k->gen_layout)
        return AGX_EINVAL;
    return compute_job(dev, k, value, kind == AGX_KERNEL_IOTA ? 3u : kind == AGX_KERNEL_COPY ? 4u : kind == AGX_KERNEL_ADDK ? 5u : 6u);
}

uint32_t agx_ksm_kernel_check(const struct agx_ksm *k, enum agx_kernel kind, uint32_t *stray)
{
    return agx_kernel_check(kind, k ? (const uint8_t *)k->b[AGX_KSM_B_OUT].va : NULL, stray);
}

agx_status agx_ksm_ktab_send(agx_dev *dev, struct agx_ksm *k, uint32_t value, unsigned idx)
{
    if (!k || !k->gen_layout || !agx_ktab_any(idx))
        return AGX_EINVAL;
    k->cl_tab = idx;
    return compute_job(dev, k, value, 7u);
}

uint32_t agx_ksm_store_out(const struct agx_ksm *k, unsigned word)
{
    return k && k->b[AGX_KSM_B_OUT].va && word < 4 ? *ksm_w32(k, AGX_KSM_B_OUT, 4 * word) : 0xdeadbeefu;
}

bool agx_ksm_nop_done(const struct agx_ksm *k, uint32_t value)
{
    return k && k->b[AGX_KSM_B_STAMP].va && *ksm_w32(k, AGX_KSM_B_STAMP, 4 * AGX_KSM_Q0) == value;
}

void agx_ksm_fwinit_in(const struct agx_ksm *k, agx_fwinit_ksm_in *in)
{
    in->present = 1;
    for (unsigned i = 0; i < AGX_FWINIT_KSM_CQS; i++) {
        in->cq_gpu[i] = k->b[i].gpu;
        in->cq_fwva[i] = k->b[i].fwva;
    }
    in->shared_fwva = k->b[AGX_KSM_B_SHARED].fwva;
    in->qos_fwva = k->b[AGX_KSM_B_QOS].fwva;
    in->uma_gpu = k->b[AGX_KSM_B_UMA].gpu; /* 0 without gpu_r6: the state block keeps its +0x2e8 / +0x2f0 inputs */
    in->uma_fwva = k->b[AGX_KSM_B_UMA].gpu ? k->b[AGX_KSM_B_UMA].fwva : 0;
    in->pbd_gpu = k->b[AGX_KSM_B_PBD].gpu; /* 0 without the buffer: the state block keeps its +0x2d8 / +0x2e0 inputs */
    in->pbd_fwva = k->b[AGX_KSM_B_PBD].gpu ? k->b[AGX_KSM_B_PBD].fwva : 0;
}

void agx_ksm_free(agx_dev *dev, struct agx_mm *mm, struct agx_ksm *k)
{
    if (!dev || !mm || !k || (mm->uat && mm->uat->fw_live))
        return;
    for (unsigned i = AGX_KSM_BUFS; i-- > 0;) {
        struct agx_ksm_buf *b = &k->b[i];

        if (b->gpu && k->gpu_r6)
            (void)agx_uat_unmap(mm->uat, b->gpu, b->bytes);
        else if (b->gpu)
            (void)agx_mm_unmap(mm, b->gpu);
        if (b->fwva)
            (void)agx_mm_unmap(mm, b->fwva);
        if (b->va)
            agx_free_coherent(dev->os, b->va, b->bytes);
        b->va = 0;
        b->gpu = b->fwva = 0;
    }
}

agx_status agx_esl_min_block(uint8_t out[AGX_ESL_MIN_BYTES], uint64_t shader_va, size_t shader_bytes)
{
    static const uint8_t speclm[8] = {0x07, 0x00, 0x00, 0x0c, 0, 0, 0, 0};          /* operand id 0xa5: local memory, all zero = none */
    static const uint8_t sizes[10] = {0x07, 0x00, 0x00, 0x0d, 0, 0, 0, 0, 0, 0};    /* operand id 0xa6: LDSHDR sizes; byte 0 = 0x07 in the real macOS state block (capture, empty kernel) */
        unsigned cls = shader_bytes >> 7 > 3 ? 3u : (unsigned)(shader_bytes >> 7);
    uint8_t *o = out;

    if (!out || (shader_va & 0x3f) || shader_va >> 48)
        return AGX_EINVAL;
    if (!AGX_VENDOR_DATA)
        return AGX_EUNRESOLVED; /* vendor data not supplied (agx_vendor_data.h) */
    for (unsigned i = 0; i < 8; i++)
        o[i] = speclm[i];
    o += 8;
    o[0] = (uint8_t)((shader_va & 0xffc0) | 0x07);   /* U:LoadShader::emit */
    o[1] = (uint8_t)((shader_va & 0xffc0) >> 8);
    o[2] = (uint8_t)(0x40 | cls << 3);
    o[3] = 0x0e;
    o[4] = o[5] = 0;
    o[6] = (uint8_t)(shader_va >> 16);
    o[7] = (uint8_t)(shader_va >> 24);
    o[8] = (uint8_t)(shader_va >> 32);
    o[9] = (uint8_t)(shader_va >> 40);
    o += 10;
    for (unsigned i = 0; i < 10; i++)
        o[i] = sizes[i];
    o += 10;
    for (unsigned i = 0; i < 56; i++)
        o[i] = esl_tail[i];
    return AGX_OK;
}



void agx_store_shader_copy(uint8_t dst[AGX_STORE_SHADER_BYTES])
{
    for (unsigned i = 0; i < AGX_STORE_SHADER_BYTES; i++)
        dst[i] = store_shader[i];
}

/* The absolute-VA immediate pair of a G17 ESL state block (U:ESLStateLoadEncoderGen2::EslBuilder::loadAbsolute, decoded by running it in the emulator
 * for single bits and 300 random VAs, openboot-windows-drivers/tools/agxcap/esl_va.py): two 8-byte instructions {op, b1, 02, b3, data32}, the first for VA[31:0], the second for VA[63:32].
 * Per half v: b1 = 0x80 | v[6:0], b3 = v[31:25] << 1, data = v[10:7] << 1 | v[12:11] << 10 | v[24:13] << 16. The op bytes (register numbers) stay as they are.
 * This is the long form. The encoder emits it only when the low half has a bit >= 7 and the high half a bit >= 7 (VA bit >= 39); otherwise it writes a 2-byte short
 * form that would change the block length, so such VAs are refused. */
static void esl_va_half(uint8_t *ins, uint32_t v)
{
    ins[1] = (uint8_t)(0x80u | (v & 0x7fu));
    ins[3] = (uint8_t)((v >> 24) & 0xfeu);
    agx_chan_put32(ins, 4, (v >> 7 & 0xfu) << 1 | (v >> 11 & 3u) << 10 | (v >> 13 & 0xfffu) << 16);
}

agx_status agx_esl_patch_va_pair(uint8_t pair[AGX_ESL_VA_PAIR_BYTES], uint64_t va)
{
    if (!pair || va >> 48 || !(va >> 7 & 0x1ffffffu) || !(va >> 39 & 0x1ffu))
        return AGX_EINVAL;
    esl_va_half(pair, (uint32_t)va);
    esl_va_half(pair + 8, (uint32_t)(va >> 32));
    return AGX_OK;
}

agx_status agx_esl_rld_ex(uint8_t ins[8], unsigned dest, unsigned pair_reg, unsigned count)
{
    if (!ins || dest > 31 || pair_reg > 15 || count < 1 || count > 4)
        return AGX_EINVAL;
    ins[0] = (uint8_t)((dest & 15u) << 4 | 0xf);
    ins[1] = (uint8_t)(pair_reg << 1);
    ins[2] = (uint8_t)(3u | (dest >> 4) << 6);
    ins[3] = 0;
    ins[4] = (uint8_t)((count + 3) << 5 | 8);
    ins[5] = count == 1 ? 4 : 0x0c;
    ins[6] = 0;
    ins[7] = 0x40;
    return AGX_OK;
}

agx_status agx_esl_rld(uint8_t ins[8], unsigned dest, unsigned pair_reg, unsigned count)
{
    return dest > 15 ? AGX_EINVAL : agx_esl_rld_ex(ins, dest, pair_reg, count);
}

/* The kernel byte data of store, iota and copy is vendor-compiled and is not part of the public tree: see agx_vendor_data.h.  addk and mulk are the project's own
 * assembly and stay. */

/* M3C-21 addk, assembled by openboot-windows-drivers/tools/agx3asm/agx3asm.py asm openboot-windows-drivers/tools/agx3asm/kernels/addk.s (tests/agx3asm checks this array against the assembler output):
 *   rld r1, sr23 | ldimm r2, 0x100 | iadd32 r0, r1, r2 | stdev.10 [u2 + r1], r0 | nop | end
 * This iadd32 form adds 16 * its second source (HW run gpu-real-m3c21-addk: ldimm 0x1000 gave out[i] = 0x10000 + i), so the immediate is K / 16. */
static const uint8_t addk_shader[40] = {0x1c, 0xa0, 0x10, 0x06, 0x2c, 0x80, 0x02, 0x00, 0x04, 0x00, 0x00, 0x00, 0x27, 0x06, 0x04, 0x1a, 0x21, 0x00, 0xa3, 0x02,
                                        0x08, 0x81, 0x00, 0x00, 0x0f, 0x04, 0x03, 0x02, 0x01, 0x06, 0x10, 0xc0, 0x00, 0x20, 0x06, 0x00, 0x0e, 0x00, 0x00, 0x00};

/* M3C-22 mulk, assembled by openboot-windows-drivers/tools/agx3asm/agx3asm.py asm openboot-windows-drivers/tools/agx3asm/kernels/mulk.s (needs the MC layer; tests/agx3asm checks this array against the assembler output):
 *   rld r1, sr23 | ldimm r2, 3 | ldimm r0, 0 | imadd32 r4, r1, r2, r0l | ldimm r3, 7 | iadd32 r0, r4, r3, lsl 0 | stdev.10 [u2 + r1], r0 | end
 * imadd32 (MC opcode 11758, 14 bytes) is INFERRED (operand roles); iadd32 with shift field 0 is the plain add. */
static const uint8_t mulk_shader[68] = {0x1c, 0xa0, 0x10, 0x06, 0x2c, 0x83, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x0c, 0x80, 0x02, 0x00,
                                      0x00, 0x00, 0x00, 0x00, 0x27, 0x06, 0x04, 0x1a, 0x21, 0x00, 0xa1, 0x12, 0x08, 0x81, 0x00, 0x00,
                                      0x00, 0x00, 0x3c, 0x87, 0x02, 0x00, 0x00, 0x00, 0x00, 0x00, 0x27, 0x04, 0x04, 0x5a, 0x21, 0x00,
                                      0xa3, 0x02, 0x88, 0x81, 0x01, 0x00, 0x0f, 0x04, 0x03, 0x02, 0x01, 0x06, 0x10, 0xc0, 0x00, 0x20,
                                      0x0e, 0x00, 0x00, 0x00};


#include "agx_ktab_data.h"

unsigned agx_ktab_count(void)
{
    return AGX_KTAB_NGEN;
}

const struct agx_ktab_ent *agx_ktab_get(unsigned idx)
{
#if AGX_KTAB_GEN_ANY
    return idx < agx_ktab_count() ? &ktab_ents[idx] : (const struct agx_ktab_ent *)0;
#else
    (void)idx; /* the window builds none of the generated kernels (agx_ktab_data.h) */
    return (const struct agx_ktab_ent *)0;
#endif
}

/* ---- Byte-exact replay of Apple's c_d1_* kernel (groups-capture-report.md) ---- */
#define RP_ON(i) KT_ON(AGX_RP_BASE + (i))
#if RP_ON(0) || RP_ON(1) || RP_ON(2) || RP_ON(3) || RP_ON(4) || RP_ON(5) || RP_ON(6)
#include "agx_replay_data.h"
/* MSVC C: rp_name[i] is not a constant initializer (C2099); the literals are spelled here in step with rp_name[] in agx_replay_data.h */
#define RP_NAME_0 "rp_d1_64"
#define RP_NAME_1 "rp_d1_64x4"
#define RP_NAME_2 "rp_d1_3x64"
#define RP_NAME_3 "rp_d1_3x1"
#define RP_NAME_4 "rp_d1_tg1"
#define RP_NAME_5 "rp_d1_768"
#define RP_NAME_6 "rp_d1_1024"
#define RP_ENT(i) {RP_NAME_##i, 0, 0, (uint16_t)sizeof rp_d1_shader, rp_d1_shader, 0, 0, &rp_cfg[i]}
#define RP_OFF {"(not built)", 0, 0, 0, 0, 0, 0, 0}
static const struct agx_ktab_ent rp_ents[AGX_RP2_BASE - AGX_RP_BASE] = { /* the c_d1 entries only: RP_GET takes 0..6 (the rp2 entries have their own table) */
#if RP_ON(0)
    RP_ENT(0),
#else
    RP_OFF,
#endif
#if RP_ON(1)
    RP_ENT(1),
#else
    RP_OFF,
#endif
#if RP_ON(2)
    RP_ENT(2),
#else
    RP_OFF,
#endif
#if RP_ON(3)
    RP_ENT(3),
#else
    RP_OFF,
#endif
#if RP_ON(4)
    RP_ENT(4),
#else
    RP_OFF,
#endif
#if RP_ON(5)
    RP_ENT(5),
#else
    RP_OFF,
#endif
#if RP_ON(6)
    RP_ENT(6),
#else
    RP_OFF,
#endif
};
#define RP_GET(i) (rp_ents[i].len ? &rp_ents[i] : (const struct agx_ktab_ent *)0)
#else
#define RP_GET(i) ((void)(i), (const struct agx_ktab_ent *)0)
#endif

#define RP2_ON(i) KT_ON(AGX_RP2_BASE + (i))
#define ARRAY_N(a) (sizeof(a) / sizeof((a)[0]))
#define RP2_ANY (AGX_KTAB_N > AGX_RP2_BASE && AGX_KTAB_LO < AGX_RP2_BASE + AGX_RP2_COUNT)
#if RP2_ANY
#include "agx_replay2_data.h"
_Static_assert(RP2_COUNT == AGX_RP2_COUNT, "gen_replay2.py ENTRIES and AGX_RP2_COUNT differ");
#define RP2_GET(i) (rp2_ents[i].len ? &rp2_ents[i] : (const struct agx_ktab_ent *)0)
#else
#define RP2_GET(i) ((void)(i), (const struct agx_ktab_ent *)0)
#endif

#include "agx_k6_data.h"
#include "agx_q4_rows.h"
static const struct agx_ktab_ent *q4_loaded[AGX_Q4_COUNT];

const struct agx_q4_row *agx_q4_row(unsigned idx) { return idx >= AGX_Q4_BASE && idx < AGX_Q4_BASE + AGX_Q4_COUNT ? &q4_rows[idx - AGX_Q4_BASE] : (const struct agx_q4_row *)0; }

void agx_q4_install(unsigned idx, const struct agx_ktab_ent *e)
{
    if (idx >= AGX_Q4_BASE && idx < AGX_Q4_BASE + AGX_Q4_COUNT)
        q4_loaded[idx - AGX_Q4_BASE] = e;
}

unsigned agx_ktab_end(unsigned first)
{
    if (first >= AGX_Q4_BASE)
        return AGX_Q4_BASE + AGX_Q4_COUNT;
    if (first >= AGX_K6_BASE)
        return AGX_K6_BASE + AGX_K6_COUNT;
    return first < agx_ktab_count() ? agx_ktab_count() : AGX_RP_BASE + AGX_RP_COUNT;
}

const struct agx_ktab_ent *agx_ktab_any(unsigned idx)
{
    if (idx < agx_ktab_count())
        return agx_ktab_get(idx);
    if (idx >= AGX_RP_BASE && idx < AGX_RP2_BASE)
        return RP_GET(idx - AGX_RP_BASE);
    if (idx >= AGX_RP2_BASE && idx < AGX_RP_BASE + AGX_RP_COUNT)
        return RP2_GET(idx - AGX_RP2_BASE);
    if (idx >= AGX_Q4_BASE && idx < AGX_Q4_BASE + AGX_Q4_COUNT)
        return q4_loaded[idx - AGX_Q4_BASE];
#if AGX_K6_ANY
    if (idx >= AGX_K6_BASE && idx < AGX_K6_BASE + AGX_K6_COUNT)
        return k6_ents[idx - AGX_K6_BASE].len ? &k6_ents[idx - AGX_K6_BASE] : (const struct agx_ktab_ent *)0;
#endif
    return (const struct agx_ktab_ent *)0;
}

uint64_t agx_rp_recip(unsigned i)
{
    const uint64_t d = (uint64_t)i + 1;
    unsigned sh = 0;

    while (d > 1 && (2ull << sh) < d) /* sh = ceil(log2 d) - 1 */
        sh++;
    return (uint64_t)sh << 32 | (((1ull << (32 + sh)) - 1) / d);
}

uint32_t agx_rp_expect(const struct agx_ktab_cfg *c, uint32_t i)
{
    const uint32_t t = i / 24, k = i % 24, l = c ? c->local[0] : 1, g = c ? c->grid[0] / l : 1, lin = t % l;

    switch (k) {
    case 0: case 21: return t;
    case 3: case 20: return lin;
    case 6: return t / l;
    case 9: return l;
    case 12: return g * l;
    case 15: return g;
    case 18: return lin % 32;
    case 19: return lin / 32;
    case 22: return 0xc0de0000u | t;
    case 10: case 11: case 13: case 14: case 16: case 17: case 23: return 1;
    default: return 0;
    }
}

agx_status agx_rp_state_block(uint8_t *out, size_t cap, size_t *len, const struct agx_ktab_rp *rp, uint64_t shader_va, uint64_t args_va, uint64_t drv_va, uint64_t helper_va)
{
    agx_status st;
    uint8_t *h;

    if (!out || !len || !rp || !rp->st || cap < rp->st_len || (shader_va & 0x3f) || shader_va >> 48 || (helper_va & 0x3f) || helper_va >> 48)
        return AGX_EINVAL;
    for (unsigned i = 0; i < rp->st_len; i++)
        out[i] = rp->st[i];
    st = agx_esl_patch_va_pair(out + rp->off_args, args_va);
    if (st == AGX_OK)
        st = agx_esl_patch_va_pair(out + rp->off_drv, drv_va);
    if (st != AGX_OK)
        return st;
    h = out + rp->off_ldshdr; /* as agx_esl_min_block, the size class byte (+2) stays Apple's */
    h[0] = (uint8_t)((shader_va & 0xffc0) | 0x07);
    h[1] = (uint8_t)((shader_va & 0xffc0) >> 8);
    for (unsigned i = 0; i < 4; i++)
        h[6 + i] = (uint8_t)(shader_va >> (16 + 8 * i));
    esl_va_half(out + rp->off_hlo, (uint32_t)helper_va);
    esl_va_half(out + rp->off_hhi, (uint32_t)(helper_va >> 32));
    *len = rp->st_len;
    return AGX_OK;
}

static _Bool rp2_map(const struct agx_rp2 *r, uint64_t src, uint64_t *off)
{
    for (uint32_t i = 0; i < r->nmap; i++)
        if (src - r->map[i].src < AGX_RP2_PAGE) {
            *off = (uint64_t)r->map[i].dst + (src - r->map[i].src);
            return 1;
        }
    return 0;
}

static agx_status rp2_ldimm_pair(uint8_t *lo, uint8_t *hi, uint64_t va)
{
    if (va >> 48 || !((uint32_t)va >> 7) || !((uint32_t)(va >> 32) >> 7))
        return AGX_EINVAL;
    esl_va_half(lo, (uint32_t)va);
    esl_va_half(hi, (uint32_t)(va >> 32));
    return AGX_OK;
}

/* op476 jump: address bit b (1..47) at instruction bit rp2_jmp_pos[b - 1] (agx_render_replay.c agx_jmp_pos, gen_replay.py JMP_POS; not linked into every agx_chan.c build) */
static const uint8_t rp2_jmp_pos[47] = {7,  12, 13, 14, 17, 19, 21, 22, 23, 8,  9,  10, 11, 28, 32, 33, 34, 35, 36, 48, 49, 50, 51, 52,
                                        53, 54, 55, 56, 57, 58, 62, 63, 64, 65, 66, 67, 68, 69, 70, 71, 72, 73, 74, 75, 76, 77, 78};

static void rp2_jmp_set(uint8_t *p, uint64_t va)
{
    for (unsigned i = 0; i < 47; i++) {
        const unsigned bit = rp2_jmp_pos[i];

        p[bit >> 3] = (uint8_t)((p[bit >> 3] & ~(1u << (bit & 7))) | (((va >> (i + 1)) & 1u) << (bit & 7)));
    }
}

agx_status agx_rp2_state_block(uint8_t *out, size_t cap, size_t *len, const struct agx_rp2 *r, uint64_t shader_va, uint64_t helper_va, uint64_t out_gpu)
{
    if (!out || !len || !r || !r->st || cap < r->st_len || (shader_va & 0x3f) || shader_va >> 48 || (helper_va & 0x3f) || helper_va >> 48)
        return AGX_EINVAL;
    for (unsigned i = 0; i < r->st_len; i++)
        out[i] = r->st[i];
    for (uint32_t i = 0; i < r->nrel; i++) {
        const struct agx_rp2_rel *l = &r->rel[i];
        uint64_t off;
        agx_status st;

        if (l->kind == AGX_RP2_PAIR || l->kind == AGX_RP2_PAIRB) {
            if (!rp2_map(r, l->src, &off))
                return AGX_EINVAL;
            st = rp2_ldimm_pair(out + l->site, out + l->site2, out_gpu + off + (l->kind == AGX_RP2_PAIRB ? AGX_RP2_PAIRB_BIAS : 0u));
            if (st != AGX_OK)
                return st;
        } else if (l->kind == AGX_RP2_JMP) {
            if (l->site + 10u > r->st_len || (l->site2 & 1u))
                return AGX_EINVAL;
            rp2_jmp_set(out + l->site, shader_va + l->site2);
        } else if (l->kind == AGX_RP2_HELPER) {
            esl_va_half(out + l->site, (uint32_t)helper_va); /* as agx_rp_state_block: no range check (the helper sits in the CS buffer) */
            esl_va_half(out + l->site2, (uint32_t)(helper_va >> 32));
        } else if (l->kind == AGX_RP2_SHADER) { /* as agx_rp_state_block: the size class byte (+2) stays Apple's; site2 = the entry's offset in the code (64-aligned) */
            uint8_t *h = out + l->site;
            const uint64_t ent = shader_va + l->site2;

            if (l->site2 & 0x3fu)
                return AGX_EINVAL;
            h[0] = (uint8_t)((ent & 0xffc0) | 0x07);
            h[1] = (uint8_t)((ent & 0xffc0) >> 8);
            for (unsigned j = 0; j < 4; j++)
                h[6 + j] = (uint8_t)(ent >> (16 + 8 * j));
        }
    }
    if (r->frame && r->tpr_off && r->tpr_off + 10u <= r->st_len) { /* specTPR 07 00 00 0d 00 00 [u16 A][u16 B] (isa-corpus2-report.md): A = B = frame words */
        out[r->tpr_off + 6] = (uint8_t)r->frame;
        out[r->tpr_off + 7] = (uint8_t)(r->frame >> 8);
        out[r->tpr_off + 8] = (uint8_t)r->frame;
        out[r->tpr_off + 9] = (uint8_t)(r->frame >> 8);
    }
    *len = r->st_len;
    return AGX_OK;
}

static uint8_t *rp2_big;

void agx_rp2_set_big(uint8_t *big)
{
    rp2_big = big;
}

agx_status agx_rp2_fill(uint8_t *area, uint64_t area_gpu, const struct agx_rp2 *r)
{
    if (!area || !r)
        return AGX_EINVAL;
    {   /* Q5: a replay with INPUT data in the big buffer (a chunk or a pointer site there; the older replays only map big pages for their sparse OUTPUT lanes and are untouched): its mapped
         * big pages start zero (the chunks only carry the non-zero runs) */
        _Bool bigdata = 0;

        for (uint32_t i = 0; i < r->nchunks; i++)
            bigdata |= r->chunks[i].dst >= AGX_KSM_BIG_OFF;
        for (uint32_t i = 0; i < r->nrel; i++)
            bigdata |= r->rel[i].kind == AGX_RP2_Q64 && r->rel[i].site >= AGX_KSM_BIG_OFF;
        if (bigdata && !rp2_big)
            return AGX_EINVAL;
        for (uint32_t i = 0; bigdata && i < r->nmap; i++)
            if (r->map[i].dst >= AGX_KSM_BIG_OFF) {
                if (r->map[i].dst - AGX_KSM_BIG_OFF > AGX_KSM_BIG_BYTES - AGX_RP2_PAGE)
                    return AGX_EINVAL;
                for (uint32_t j = 0; j < AGX_RP2_PAGE; j++)
                    rp2_big[r->map[i].dst - AGX_KSM_BIG_OFF + j] = 0;
            }
    }
    for (uint32_t i = 0; i < r->nchunks; i++) {
        uint8_t *d = area;
        uint32_t o = r->chunks[i].dst;

        if (o >= AGX_KSM_BIG_OFF) {
            if (!rp2_big || o - AGX_KSM_BIG_OFF > AGX_KSM_BIG_BYTES || r->chunks[i].len > AGX_KSM_BIG_BYTES - (o - AGX_KSM_BIG_OFF))
                return AGX_EINVAL;
            d = rp2_big;
            o -= AGX_KSM_BIG_OFF;
        }
        for (uint32_t j = 0; j < r->chunks[i].len; j++)
            d[o + j] = r->chunks[i].data[j];
    }
    for (uint32_t i = 0; i < r->nrel; i++) {
        const struct agx_rp2_rel *l = &r->rel[i];
        uint64_t off;

        if (l->kind == AGX_RP2_RECIP && l->site + 8u * 1024u <= AGX_KSM_BIG_OFF) {
            for (unsigned j = 0; j < 1024; j++)
                agx_chan_put64(area, l->site + 8 * j, agx_rp_recip(j));
            continue;
        }
        if (l->kind != AGX_RP2_Q64 && l->kind != AGX_RP2_TEXA && l->kind != AGX_RP2_TEXB)
            continue;
        if (!rp2_map(r, l->src, &off))
            return AGX_EINVAL;
        if (l->kind == AGX_RP2_Q64) {
            if (l->site >= AGX_KSM_BIG_OFF) { /* Q5: a pointer inside a carried page of the big buffer (the structure's own address at +0x90) */
                if (!rp2_big || l->site - AGX_KSM_BIG_OFF > AGX_KSM_BIG_BYTES - 8)
                    return AGX_EINVAL;
                agx_chan_put64(rp2_big, l->site - AGX_KSM_BIG_OFF, area_gpu + off);
            } else
                agx_chan_put64(area, l->site, area_gpu + off);
        } else { /* words w, w + 1: base >> 4 as 44 bits (low 32, then the low 12 bits of the next word) */
            const uint64_t v = (area_gpu + off) >> 4;
            const uint32_t w1 = (uint32_t)area[l->site + 4] | (uint32_t)area[l->site + 5] << 8 | (uint32_t)area[l->site + 6] << 16 | (uint32_t)area[l->site + 7] << 24;

            agx_chan_put32(area, l->site, (uint32_t)v);
            agx_chan_put32(area, l->site + 4, (w1 & ~0xfffu) | (uint32_t)(v >> 32 & 0xfffu));
        }
    }
    for (uint32_t i = 0; i < r->nexp; i++) {
        const uint32_t off = r->out_off + 4 * (r->lane ? r->lane[i] : i);

        if (off >= AGX_KSM_BIG_OFF) {
            if (rp2_big)
                agx_chan_put32(rp2_big, off - AGX_KSM_BIG_OFF, AGX_KERNEL_SENTINEL);
        } else
            agx_chan_put32(area, off, AGX_KERNEL_SENTINEL);
    }
    return AGX_OK;
}

uint32_t agx_sr_expect(const uint32_t grid[3], const uint32_t local[3], uint32_t i)
{
    const uint32_t t = i / 24, k = i % 24;
    uint32_t gid[3], lid[3], tg[3], tpg[3], ntg[3], lin;

    if (!grid || !local || !grid[0] || !grid[1] || !grid[2] || !local[0] || !local[1] || !local[2])
        return 0;
    gid[0] = t % grid[0];
    gid[1] = t / grid[0] % grid[1];
    gid[2] = t / (grid[0] * grid[1]);
    for (unsigned a = 0; a < 3; a++) {
        lid[a] = gid[a] % local[a];
        tg[a] = gid[a] / local[a];
        ntg[a] = (grid[a] + local[a] - 1) / local[a];
        tpg[a] = grid[a] - tg[a] * local[a] < local[a] ? grid[a] - tg[a] * local[a] : local[a]; /* a partial last group reports its own size */
    }
    lin = lid[0] + lid[1] * tpg[0] + lid[2] * tpg[0] * tpg[1];
    if (k < 3)
        return gid[k];
    if (k < 6)
        return lid[k - 3];
    if (k < 9)
        return tg[k - 6];
    if (k < 12)
        return tpg[k - 9];
    if (k < 15)
        return grid[k - 12];
    if (k < 18)
        return ntg[k - 15];
    switch (k) {
    case 18: return lin % 32;
    case 19: return lin / 32;
    case 20: return lin;
    case 21: return t;
    case 22: return 0xc0de0000u | t;
    default: return 1;
    }
}

int agx_rp2_indirect(uint8_t *cs_page, const struct agx_rp2 *r, uint64_t out_gpu, uint32_t w10x)
{
    if (!cs_page || !r)
        return 0;
    for (uint32_t i = 0; i < r->nrel; i++) {
        const struct agx_rp2_rel *l = &r->rel[i];
        uint64_t off, va;
        uint32_t w0;

        if (l->kind != AGX_RP2_IND)
            continue;
        if (!rp2_map(r, l->src, &off))
            return -1;
        va = out_gpu + off;
        w0 = (uint32_t)cs_page[0] | (uint32_t)cs_page[1] << 8 | (uint32_t)cs_page[2] << 16 | (uint32_t)cs_page[3] << 24;
        agx_chan_put32(cs_page, 0, w0 | 1u << 27);
        for (unsigned a = 0; a < 3; a++) /* words 7..9 (local size) move to 6..8 */
            agx_chan_put32(cs_page, 24 + 4 * a, (uint32_t)cs_page[28 + 4 * a] | (uint32_t)cs_page[29 + 4 * a] << 8 | (uint32_t)cs_page[30 + 4 * a] << 16 | (uint32_t)cs_page[31 + 4 * a] << 24);
        agx_chan_put32(cs_page, 16, (uint32_t)(va >> 32));
        agx_chan_put32(cs_page, 20, (uint32_t)va);
        agx_chan_put32(cs_page, 36, 0x60000160u | w10x);
        agx_chan_put32(cs_page, 40, 0x40000000u);
        agx_chan_put32(cs_page, 44, 0);
        return 1;
    }
    return 0;
}

#ifndef AGX_RT_BUF_MB
#define AGX_RT_BUF_MB 0 /* open3d: MiB of the zeroed RT buffer mapped at AGX_RT_BUF_VA; 0 = none */
#endif
#ifndef AGX_RT_BUF_ALIAS
#define AGX_RT_BUF_ALIAS 0
#endif
#ifndef AGX_RT_BUF_VA
#define AGX_RT_BUF_VA 0x16000000000ull
#endif
#ifndef AGX_RT_LOW_ALIAS
#define AGX_RT_LOW_ALIAS 0
#endif
agx_status agx_rp2_low_map(agx_dev *dev, struct agx_ksm *k, const struct agx_rp2 *r)
{
    agx_status st = AGX_OK;

    if (!dev || !k || !r || !r->nlow)
        return AGX_OK;
    if (k->low_va)
        return AGX_OK; /* mapped by an earlier job of this boot */
    k->low_va = agx_alloc_coherent(dev->os, r->low_bytes, AGX_UAT_PAGE, &k->low_pa);
    if (!k->low_va)
        return AGX_ENOMEM;
    k->low_bytes = r->low_bytes;
    st = agx_winram_dev_check(dev, k->low_pa, r->low_bytes);
    if (st != AGX_OK)
        return st;
    for (size_t i = 0; i < r->low_bytes; i++)
        ((uint8_t *)k->low_va)[i] = 0;
    for (uint32_t c = 0; c < r->nlchunks; c++)
        for (uint32_t i = 0; i < r->lchunks[c].len; i++)
            ((uint8_t *)k->low_va)[r->lchunks[c].dst + i] = r->lchunks[c].data[i];
    agx_dcache_clean(dev->os, k->low_va, r->low_bytes);
    for (uint32_t h = 0; st == AGX_OK && h < r->nlow; h++) {
        st = agx_uat_map(dev->uat, r->low[h].gpu, k->low_pa + r->low[h].off, r->low[h].bytes, AGX_UAT_CLASS_GPU_RW);
        if (st == AGX_OK && AGX_RT_LOW_ALIAS)
            st = agx_uat_map(dev->uat, r->low[h].gpu + 0x1000000000ull, k->low_pa + r->low[h].off, r->low[h].bytes, AGX_UAT_CLASS_GPU_RW);
        if (st != AGX_OK)
            agx_log(dev->os, "agx_rp2_low_map: heap %u (GPU VA 0x%llx, 0x%x bytes) not mapped: status %d\n", (unsigned)h, (unsigned long long)r->low[h].gpu, (unsigned)r->low[h].bytes, (int)st);
    }
#if AGX_RT_BUF_MB
    if (st == AGX_OK && !k->rtb_va && r->nuw) { /* open3d: a zeroed buffer at the VA of user[0x44] (kernel-allocated hypothesis), a second time at +2^36 with AGX_RT_BUF_ALIAS */
        k->rtb_bytes = (size_t)AGX_RT_BUF_MB << 20;
        k->rtb_va = agx_alloc_coherent(dev->os, k->rtb_bytes, AGX_UAT_PAGE, &k->rtb_pa);
        if (!k->rtb_va)
            return AGX_ENOMEM;
        st = agx_winram_dev_check(dev, k->rtb_pa, k->rtb_bytes);
        if (st != AGX_OK)
            return st;
        for (size_t i = 0; i < k->rtb_bytes; i++)
            ((uint8_t *)k->rtb_va)[i] = 0;
        agx_dcache_clean(dev->os, k->rtb_va, k->rtb_bytes);
        st = agx_uat_map(dev->uat, AGX_RT_BUF_VA, k->rtb_pa, k->rtb_bytes, AGX_UAT_CLASS_GPU_RW);
        if (st == AGX_OK && AGX_RT_BUF_ALIAS)
            st = agx_uat_map(dev->uat, AGX_RT_BUF_VA + 0x1000000000ull, k->rtb_pa, k->rtb_bytes, AGX_UAT_CLASS_GPU_RW);
        if (st != AGX_OK)
            agx_log(dev->os, "agx_rp2_low_map: RT buffer (GPU VA 0x%llx, %u MiB) not mapped: status %d\n", (unsigned long long)AGX_RT_BUF_VA, (unsigned)AGX_RT_BUF_MB, (int)st);
    }
#endif
    return st;
}

void agx_rp2_variant(uint8_t *st, uint8_t *pre, const struct agx_rp2 *r, unsigned v)
{
    static const uint8_t buf_tpr[10] = {0x07, 0x00, 0x00, 0x0d, 0, 0, 0, 0, 0, 0};

    if (!r)
        return;
    if (st && (v & AGX_RPV_CLS0))
        for (uint32_t i = 0; i < r->nrel; i++)
            if (r->rel[i].kind == AGX_RP2_SHADER)
                st[r->rel[i].site + 2] = 0x40; /* class 0: 0x40 | class << 3 */
    if (st && (v & AGX_RPV_NOTAIL) && r->tail_hi > r->tail_lo)
        for (unsigned o = r->tail_lo; o + 2 <= r->tail_hi; o += 2) {
            st[o] = 0x06;
            st[o + 1] = 0x00;
        }
    if (st && (v & AGX_RPV_TPR0) && r->tpr_off)
        for (unsigned i = 0; i < 10; i++)
            st[r->tpr_off + i] = buf_tpr[i];
    if ((v & AGX_RPV_NOPRE) && pre)
        for (unsigned i = 0; i < 0x40; i++)
            pre[i] = i == 0 ? 0x0e : (i < 4 || (i & 1)) ? 0x00 : 0x06;
}

unsigned agx_ktab_place(uint8_t *cs_page, unsigned idx)
{
    return agx_ktab_place_at(cs_page, idx, AGX_CS_CODE);
}

unsigned agx_ktab_place_at(uint8_t *cs_page, unsigned idx, uint32_t off)
{
    const struct agx_ktab_ent *e = agx_ktab_any(idx);
    uint8_t cp[8];
    unsigned ncp;

    if (!cs_page || !e || (e->len > AGX_KTAB_CODE_MAX && !(e->cfg && (e->cfg->rp2 || e->cfg->big) && off >= AGX_KTAB_BIG_OFF)) || ((e->len & 3) && !(e->cfg && e->cfg->rp2)))
        return 0;
    for (unsigned i = 0; i < e->len; i++)
        cs_page[off + i] = e->code[i];
    if (e->cfg && e->cfg->rp2) { /* replay: Apple's own 0x40 bytes in front of the main shader (the constant program) */
        for (unsigned i = 0; i < 0x40; i++)
            cs_page[off - 0x40 + i] = e->cfg->rp2->pre[i];
        return e->len;
    }
    ncp = agx_kernel_cprog(AGX_KERNEL_TAB, cp);
    for (unsigned i = 0; i < 0x40; i++) /* the constant-program line before the shader, as agx_kernel_place */
        cs_page[off - 0x40 + i] = (uint8_t)(i < ncp ? cp[i] : i == ncp ? 0x0e : i < ncp + 4 ? 0 : (i & 1) ? 0 : 0x06);
    return e->len;
}

unsigned agx_ktab_nout(const struct agx_ktab_ent *e)
{
    return e && e->cfg ? e->cfg->nout : 64u;
}

unsigned agx_ktab_nin(const struct agx_ktab_ent *e)
{
    return e && e->cfg ? e->cfg->nin : 64u;
}

uint64_t agx_ktab_slot_qword(const struct agx_ktab_cfg *c, unsigned k, uint64_t area_gpu)
{
    if (!c || k >= AGX_KTAB_MAXBUF)
        return 0;
    if (k == 0)
        return area_gpu + AGX_KTAB_X_IN;
    if (k == 1)
        return area_gpu;
    return c->rawmask >> k & 1u ? c->raw[k] : area_gpu + c->slot_off[k];
}

void agx_ktab_data_fill(unsigned idx, uint8_t *area, uint64_t area_gpu, uint64_t zero_va, uint8_t *slot)
{
    const struct agx_ktab_ent *e = agx_ktab_any(idx);
    const struct agx_ktab_cfg *c = e ? e->cfg : (const struct agx_ktab_cfg *)0;

    if (c && c->rp2) {
        (void)agx_rp2_fill(area, area_gpu, c->rp2);
        (void)slot;
        (void)zero_va;
        return;
    }
    if (c && c->rp) { /* replay: sentinel out words, the six dispatch words, the driver constant, the reciprocal table, argument table [ntg, tpg, recip, out] */
        const uint32_t l[3] = {c->local[0], c->local[1], c->local[2]};

        for (unsigned i = 0; i < AGX_RP_DATA / 4; i++)
            agx_chan_put32(area, 4 * i, AGX_KERNEL_SENTINEL);
        for (unsigned i = 0; i < 3; i++) {
            agx_chan_put32(area, AGX_RP_DATA + 4 * i, c->grid[i] / l[i]);
            agx_chan_put32(area, AGX_RP_DATA + 12 + 4 * i, l[i]);
        }
        agx_chan_put64(area, AGX_RP_DATA + 0x100, c->rp->drv_word);
        for (unsigned i = 0; i < 1024; i++)
            agx_chan_put64(area, AGX_RP_DATA + 0x1000 + 8 * i, agx_rp_recip(i));
        agx_chan_put64(slot, 0, area_gpu + AGX_RP_DATA);
        agx_chan_put64(slot, 8, area_gpu + AGX_RP_DATA + 12);
        agx_chan_put64(slot, 16, area_gpu + AGX_RP_DATA + 0x1000);
        agx_chan_put64(slot, 24, area_gpu);
        (void)zero_va;
        return;
    }
    if (c) { /* gate 3/5 layout: out region 16 KiB at area + 0, in at AGX_KTAB_X_IN, other buffers at slot_off[k], hedge at AGX_KTAB_X_HEDGE */
        for (unsigned i = 0; i < AGX_KTAB_X_WORDS; i++)
            agx_chan_put32(area, 4 * i, i < c->ninit && c->init ? c->init[i] : AGX_KERNEL_SENTINEL);
        for (unsigned i = 0; i < c->nin; i++)
            agx_chan_put32(area, AGX_KTAB_X_IN + 4 * i, e->in[i]);
        for (unsigned k = 2; k < c->nbuf; k++)
            if (c->xin[k])
                for (unsigned i = 0; i < (c->nxin ? c->nxin : 64u); i++)
                    agx_chan_put32(area, c->slot_off[k] + 4 * i, c->xin[k][i]);
        agx_store_desc_fill(area + AGX_KTAB_X_HEDGE, zero_va);
        agx_chan_put64(slot, 0, area_gpu + AGX_KTAB_X_IN);
        agx_chan_put64(slot, 8, area_gpu);
        for (unsigned k = 2; k < c->nbuf; k++)
            agx_chan_put64(slot, 8 * k, agx_ktab_slot_qword(c, k, area_gpu));
        if (c->tgslot)
            agx_chan_put64(slot, 8 * c->nbuf, 0);
        return;
    }
    for (unsigned i = 0; i < AGX_KERNEL_WORDS; i++)
        agx_chan_put32(area, 4 * i, AGX_KERNEL_SENTINEL);
    for (unsigned i = 0; i < AGX_KERNEL_WORDS; i++)
        agx_chan_put32(area, AGX_KERNEL_IN_OFF + 4 * i, e && i < 64 ? e->in[i] : 0xa7a70000u + i);
    agx_store_desc_fill(area + AGX_KERNEL_IN_OFF, zero_va);
    agx_chan_put64(slot, 0, area_gpu + AGX_KERNEL_IN_OFF);
    agx_chan_put64(slot, 8, area_gpu);
}

/* distance of two float bit patterns in units in the last place (+0 and -0 are 0 apart); NaNs are the caller's business */
static uint32_t ulp_dist(uint32_t a, uint32_t b)
{
    const int64_t ka = (a >> 31) ? -(int64_t)(a & 0x7fffffffu) : (int64_t)a, kb = (b >> 31) ? -(int64_t)(b & 0x7fffffffu) : (int64_t)b;
    const int64_t d = ka > kb ? ka - kb : kb - ka;

    return d > 0x7fffffff ? 0x7fffffffu : (uint32_t)d;
}

int agx_ktab_check(unsigned idx, const uint8_t *area, struct agx_ktab_res *r)
{
    const struct agx_ktab_ent *e = agx_ktab_any(idx);

    if (!r)
        return -1;
    *r = (struct agx_ktab_res){0};
    if (!e || !area)
        return -1;
    if (e->cfg && e->cfg->rp2) { /* replay of another captured kernel: nexp words at out_off against the capture's output */
        const struct agx_rp2 *p = e->cfg->rp2;

        for (uint32_t i = 0; i < p->nexp; i++) {
            uint32_t v = 0;
            const uint32_t off = p->out_off + 4 * (p->lane ? p->lane[i] : i);
            const uint8_t *src = area + off;

            if (off >= AGX_KSM_BIG_OFF) { /* the big output: not part of `area`; without it (host tests) the word is not checked */
                if (!rp2_big)
                    continue;
                src = rp2_big + (off - AGX_KSM_BIG_OFF);
            }
            for (unsigned j = 0; j < 4; j++)
                v |= (uint32_t)src[j] << (8 * j);
            const uint32_t x = p->sr ? agx_sr_expect(e->cfg->grid, e->cfg->local, i) : p->exp[i];

            if (v == x)
                continue;
            if (r->nfirst < AGX_KTAB_NFIRST) {
                r->first_i[r->nfirst] = p->lane ? p->lane[i] : i;
                r->first[r->nfirst][0] = 0;
                r->first[r->nfirst][1] = v;
                r->first[r->nfirst][2] = x;
                r->nfirst++;
            }
            r->bad++;
            r->stray += x == AGX_KERNEL_SENTINEL;
        }
        return 0;
    }
    const _Bool rp = e->cfg && e->cfg->rp;
    const uint32_t nout = agx_ktab_nout(e), nin = rp ? 0 : agx_ktab_nin(e), nall = rp ? AGX_RP_DATA / 4 : e->cfg ? AGX_KTAB_X_WORDS : AGX_KERNEL_WORDS;

    for (uint32_t i = 0; i < nall; i++) {
        uint32_t v = 0, x;

        for (unsigned j = 0; j < 4; j++)
            v |= (uint32_t)area[4 * i + j] << (8 * j);
        if (i >= nout) {
            r->stray += v != AGX_KERNEL_SENTINEL;
            continue;
        }
        x = rp ? agx_rp_expect(e->cfg, i) : e->exp[i];
        if (v == x)
            continue;
        if (r->nfirst < AGX_KTAB_NFIRST) {
            r->first_i[r->nfirst] = i;
            r->first[r->nfirst][0] = i < nin ? e->in[i] : 0;
            r->first[r->nfirst][1] = v;
            r->first[r->nfirst][2] = x;
            r->nfirst++;
        }
        r->bad++;
        if (e->fk) {
            const _Bool na = (v & 0x7f800000u) == 0x7f800000u && (v & 0x7fffffu), nb = (e->exp[i] & 0x7f800000u) == 0x7f800000u && (e->exp[i] & 0x7fffffu);

            if (na && nb)
                r->ulp1++; /* two NaNs: a payload difference only */
            else if (na || nb)
                r->nanx++;
            else {
                const uint32_t d = ulp_dist(v, e->exp[i]);

                r->ulp1 += d <= 1;
                if (d > r->maxulp)
                    r->maxulp = d;
            }
        }
    }
    return 0;
}

unsigned agx_kernel_shader(enum agx_kernel kind, uint8_t dst[AGX_KERNEL_SHADER_MAX])
{
    const uint8_t *src;
    unsigned n;

    if (!AGX_VENDOR_DATA && kind != AGX_KERNEL_ADDK && kind != AGX_KERNEL_MULK)
        return 0; /* vendor data not supplied (agx_vendor_data.h): no store / iota / copy kernel */
    if (kind == AGX_KERNEL_STORE) {
        src = store_shader;
        n = sizeof store_shader;
    } else if (kind == AGX_KERNEL_IOTA) {
        src = iota_shader;
        n = sizeof iota_shader;
    } else if (kind == AGX_KERNEL_COPY) {
        src = copy_shader;
        n = sizeof copy_shader;
    } else if (kind == AGX_KERNEL_ADDK) {
        src = addk_shader;
        n = sizeof addk_shader;
    } else if (kind == AGX_KERNEL_MULK) {
        src = mulk_shader;
        n = sizeof mulk_shader;
    } else
        return 0;
    for (unsigned i = 0; i < n; i++)
        dst[i] = src[i];
    return n;
}

unsigned agx_kernel_cprog(enum agx_kernel kind, uint8_t dst[8])
{
    if (!AGX_VENDOR_DATA || (kind != AGX_KERNEL_COPY && kind != AGX_KERNEL_ADDK && kind != AGX_KERNEL_MULK && kind != AGX_KERNEL_TAB))
        return 0;
    for (unsigned i = 0; i < 8; i++)
        dst[i] = copy_cprog[i];
    return 8;
}

unsigned agx_kernel_nbuf(enum agx_kernel kind)
{
    return kind == AGX_KERNEL_COPY || kind == AGX_KERNEL_ADDK || kind == AGX_KERNEL_MULK || kind == AGX_KERNEL_TAB ? 2u : 1u;
}

_Bool agx_kernel_uses_abi(enum agx_kernel kind)
{
    return kind != AGX_KERNEL_COPY && kind != AGX_KERNEL_ADDK && kind != AGX_KERNEL_MULK && kind != AGX_KERNEL_TAB;
}

agx_status agx_esl_kernel_block(uint8_t out[AGX_ESL_STORE_BYTES], enum agx_kernel kind, uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, uint64_t abi_va, _Bool moves)
{
    static const uint8_t mv[16] = {0x0b, 0x14, 0x09, 0x44, 0x1b, 0x16, 0x09, 0x04, 0x2b, 0x18, 0x09, 0x04, 0x3b, 0x1a, 0x09, 0x04};
    uint8_t m[AGX_ESL_MIN_BYTES], cp[8];
    const _Bool abi = kind < AGX_KERNEL_ALL && agx_kernel_uses_abi(kind);
    unsigned o = 0, ncp;
    agx_status st;

    if (!out || kind >= AGX_KERNEL_ALL || (kind != AGX_KERNEL_STORE && !moves))
        return AGX_EINVAL;
    st = agx_esl_min_block(m, shader_va, shader_bytes);
    if (st != AGX_OK)
        return st;
    for (unsigned i = 0; i < AGX_ESL_STORE_BYTES; i++)
        out[i] = 0;
    /* pair 0: register pair r2:r3 = the buffer-pointer table slot (patched); pair 1: r12:r13 = abi + 0x20 (patched), kernels that read the table only */
    out[0] = 0x2c; out[1] = 0xa0; out[2] = 0x02; out[8] = 0x3c; out[9] = 0x80; out[10] = 0x02;
    st = agx_esl_patch_va_pair(out, slot_va);
    o = 0x10;
    if (st == AGX_OK && abi) {
        out[0x10] = 0xcc; out[0x11] = 0xa0; out[0x12] = 0x02; out[0x18] = 0xdc; out[0x19] = 0x80; out[0x1a] = 0x02;
        st = agx_esl_patch_va_pair(out + 0x10, abi_va + AGX_STORE_ABI_SLOT);
        o = 0x20;
    }
    if (st != AGX_OK)
        return st;
    st = agx_esl_rld(out + o, 10, 2, 2 * agx_kernel_nbuf(kind)); /* the buffer pointers -> r10.. */
    o += 8;
    if (st == AGX_OK && abi) {
        st = agx_esl_rld(out + o, 12, 12, 2); /* 8 bytes at abi + 0x20 -> r12:r13 */
        o += 8;
    }
    if (st != AGX_OK)
        return st;
    for (unsigned i = 0; i < 0x1c; i++) /* SPECLM, LDSHDR, sizes */
        out[o + i] = m[i];
    o += 0x1c;
    if (moves)
        for (unsigned i = 0; i < 16; i++)
            out[o++] = mv[i];
    ncp = agx_kernel_cprog(kind, cp);
    for (unsigned i = 0; i < ncp; i++)
        out[o++] = cp[i];
    out[o] = 0x0e;
    return AGX_OK;
}

agx_status agx_esl_store_block(uint8_t out[AGX_ESL_STORE_BYTES], uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, uint64_t abi_va, _Bool moves)
{
    return agx_esl_kernel_block(out, AGX_KERNEL_STORE, shader_va, shader_bytes, slot_va, abi_va, moves);
}

/* The driver table the store kernel reads (AGX_STORE_ABI_BYTES): its contents are vendor data (a table copied from macOS memory) and are not in the public tree, so
 * the table is zero-filled here; the store kernel it belongs to is held back too (agx_vendor_data.h). */
void agx_store_abi_fill(uint8_t dst[AGX_STORE_ABI_BYTES])
{
    for (unsigned i = 0; i < AGX_STORE_ABI_BYTES; i++)
        dst[i] = 0;
}

/* The descriptor run the store kernel's out resource carries: the buffer descriptor of the zero buffer (w0 = 0x0b6d0019 flags, w2/w3 = VA >> 4 of the zero
 * buffer, here AGX_KSM_Z58_VA).  The null texture and sampler states the macOS encoder also writes there are vendor data and are not in the public tree (the store
 * block references none of them).  area spans at least AGX_STORE_DESC_BYTES. */
void agx_store_desc_fill(uint8_t *area, uint64_t zero_va)
{
    agx_chan_put32(area, 0x1000, 0x0b6d0019u);
    agx_chan_put32(area, 0x1008, (uint32_t)(zero_va >> 4));
    agx_chan_put32(area, 0x100c, (uint32_t)(zero_va >> 36));
}

agx_status agx_cdm_set_dims(void *page, const uint32_t groups[3], const uint32_t local[3])
{
    uint8_t *b = page;
    uint64_t cnt[3];

    if (!page || !groups || !local)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 3; i++) {
        if (groups[i] == 0 || local[i] == 0 || local[i] > 0x7ff)
            return AGX_EINVAL;
        cnt[i] = (uint64_t)groups[i] * local[i];
        if (cnt[i] >> 32)
            return AGX_EINVAL;
    }
    if (cnt[1] >= 2 || cnt[2] >= 2) /* word 0 bits 19:17: not decoded for a multi-row dispatch */
        return AGX_EINVAL;
    for (unsigned i = 0; i < 3; i++) {
        agx_chan_put32(b, 16 + 4 * i, (uint32_t)cnt[i]);
        agx_chan_put32(b, 28 + 4 * i, local[i] & 0x7ffu);
    }
    return AGX_OK;
}

uint32_t agx_speclm_word(uint32_t tgmem_bytes)
{
    uint32_t units;

    if (tgmem_bytes == 0)
        return 0x0c000007u;
    if (tgmem_bytes > 32768u)
        return 0xffffffffu;
    units = (tgmem_bytes + 63u) / 64u; /* 64 B fine units in bits 15:11, then 2 KiB coarse units from bit 19 (the carry of 32 fine units) */
    return 0x0c00000fu | (units & 31u) << 11 | (units >> 5) << 19;
}

agx_status agx_cdm_set_dims_ex(void *page, const uint32_t threads[3], const uint32_t local[3], uint32_t w0bits)
{
    uint8_t *b = page;
    uint64_t prod = 1;

    if (!page || !threads || !local || w0bits > 15)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 3; i++) {
        if (threads[i] == 0 || local[i] == 0 || local[i] > 0x7ff)
            return AGX_EINVAL;
        prod *= local[i];
    }
    if (prod > 1024)
        return AGX_EINVAL;
    for (unsigned i = 0; i < 3; i++) {
        agx_chan_put32(b, 16 + 4 * i, threads[i]);
        agx_chan_put32(b, 28 + 4 * i, local[i]);
    }
    agx_chan_put32(b, 0, AGX_CS_N15C << 3 | (w0bits & 7u) << 17 | (w0bits >> 3) << 23);
    return AGX_OK;
}

unsigned agx_ldshdr_class(size_t bytes)
{
    return bytes <= 64 ? 0u : bytes <= 176 ? 1u : bytes <= 320 ? 2u : 3u;
}

agx_status agx_esl_tab_block(uint8_t *out, size_t cap, size_t *len, uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, const struct agx_ktab_cfg *cfg)
{
    return agx_esl_tab_block_ex(out, cap, len, shader_va, shader_bytes, slot_va, cfg, 0, 0);
}

agx_status agx_esl_tab_block_ex(uint8_t *out, size_t cap, size_t *len, uint64_t shader_va, size_t shader_bytes, uint64_t slot_va, const struct agx_ktab_cfg *cfg, unsigned flags,
                                uint64_t helper_va)
{
    uint8_t m[AGX_ESL_MIN_BYTES], cp[8];
    unsigned nbuf = cfg ? cfg->nbuf : 2u, nq = nbuf + (cfg && cfg->tgslot ? 1u : 0u), g_n = (nq + 1) / 2, o;
    uint32_t speclm = cfg ? agx_speclm_word(cfg->tgmem) : 0x0c000007u;
    size_t need;
    agx_status st;

    if (!out || !len || nbuf < 2 || nbuf > AGX_KTAB_MAXBUF || speclm == 0xffffffffu)
        return AGX_EINVAL;
    if (cfg && (cfg->rawmask & ~(uint16_t)(((1u << nbuf) - 1u) & ~3u)))
        return AGX_EINVAL; /* raw slots are 2 .. nbuf - 1 (0 = in, 1 = out) */
    need = 24u * g_n + 0x1c + 8u * nq + 8 + 4 + (flags & AGX_TAB_TAIL ? 0x34u : 0u);
    if (cap < need)
        return AGX_EINVAL;
    st = agx_esl_min_block(m, shader_va, shader_bytes);
    if (st == AGX_OK && (flags & AGX_TAB_TAIL))
        st = agx_esl_set_helper(m, helper_va);
    if (st != AGX_OK)
        return st;
    if (flags & AGX_TAB_CLS)
        m[8 + 2] = (uint8_t)(0x40u | agx_ldshdr_class(shader_bytes) << 3);
    for (size_t i = 0; i < need; i++)
        out[i] = 0;
    for (unsigned g = 0; g < g_n && st == AGX_OK; g++) { /* pair g: r(2+2g):r(3+2g) = slot_va + 16 g */
        uint8_t *q = out + 16 * g;

        q[0] = (uint8_t)((2 + 2 * g) << 4 | 0xc); q[1] = 0xa0; q[2] = 0x02;
        q[8] = (uint8_t)((3 + 2 * g) << 4 | 0xc); q[9] = 0x80; q[10] = 0x02;
        st = agx_esl_patch_va_pair(q, slot_va + 16 * g);
    }
    o = 16 * g_n;
    for (unsigned g = 0; g < g_n && st == AGX_OK; g++) { /* r(10 + 4g).. = the two qwords of the group */
        st = agx_esl_rld_ex(out + o, 10 + 4 * g, 2 + 2 * g, nq - 2 * g >= 2 ? 4u : 2u);
        o += 8;
    }
    if (st != AGX_OK)
        return st;
    for (unsigned i = 0; i < 0x1c; i++)
        out[o + i] = m[i];
    for (unsigned i = 0; i < 4; i++)
        out[o + i] = (uint8_t)(speclm >> (8 * i));
    if (cfg && cfg->frame) { /* specTPR (operand id 0xa6: the 10-byte instruction of the minimal block, A = B = 0): 07 00 00 0d 00 00 [u16 A][u16 B] at +0x12, fields at +0x18 (state offset 122 of the captures) */
        for (unsigned i = 0; i < 2; i++) {
            out[o + 0x18 + 2 * i] = (uint8_t)cfg->frame;
            out[o + 0x19 + 2 * i] = (uint8_t)(cfg->frame >> 8);
        }
    }
    o += 0x1c;
    if (flags & AGX_TAB_TAIL) /* the macOS tail without its end: r1 = 0, r1l = SR_CLUSTER, r0 = helper[31:0] + 16 * r1, r1 = helper[63:32], call r0:r1 (helper: setProfileCtl #2; ret) */
        for (unsigned i = 0x1c; i < 0x50; i++)
            out[o++] = m[i];
    for (unsigned i = 0; i < 2 * nq; i++) { /* one move per loaded register: u<i> = r<10+i> (the capture of a 3-argument kernel moves every loaded register; for nbuf 2 these are the 4 bytes of mv[]) */
        out[o++] = (uint8_t)(i << 4 | 0x0b);
        out[o++] = (uint8_t)((10 + i) << 1);
        out[o++] = 0x09;
        out[o++] = i == 0 ? 0x44 : 0x04;
    }
    for (unsigned i = 0, n = agx_kernel_cprog(AGX_KERNEL_TAB, cp); i < n; i++)
        out[o++] = cp[i];
    out[o++] = 0x0e;
    *len = o;
    return AGX_OK;
}

unsigned agx_kernel_place(uint8_t *cs_page, enum agx_kernel kind)
{
    uint8_t sh[AGX_KERNEL_SHADER_MAX], cp[8];
    unsigned n = agx_kernel_shader(kind, sh), ncp;

    if (!cs_page || n == 0)
        return 0;
    for (unsigned i = 0; i < n; i++)
        cs_page[AGX_CS_CODE + i] = sh[i];
    if (kind == AGX_KERNEL_STORE)
        return n;
    ncp = agx_kernel_cprog(kind, cp);
    for (unsigned i = 0; i < 0x40; i++) {
        uint8_t v = (uint8_t)(i < ncp ? cp[i] : i == ncp ? 0x0e : i < ncp + 4 ? 0 : (i & 1) ? 0 : 0x06);

        cs_page[AGX_CS_CODE - 0x40 + i] = v;
    }
    return n;
}

void agx_kernel_data_fill(enum agx_kernel kind, uint8_t *area, uint64_t area_gpu, uint64_t zero_va, uint8_t *slot)
{
    for (unsigned i = 0; i < AGX_KERNEL_WORDS; i++)
        agx_chan_put32(area, 4 * i, AGX_KERNEL_SENTINEL);
    if (kind == AGX_KERNEL_COPY || kind == AGX_KERNEL_ADDK || kind == AGX_KERNEL_MULK) /* addk, mulk: the copy job configuration; the in words are never read, and are not 0x1000 + i so a copy cannot pass */
        for (unsigned i = 0; i < AGX_KERNEL_WORDS; i++)
            agx_chan_put32(area, AGX_KERNEL_IN_OFF + 4 * i, kind == AGX_KERNEL_COPY ? 0x1000u + i : kind == AGX_KERNEL_ADDK ? AGX_KERNEL_ADDK_IN + i : AGX_KERNEL_MULK_IN + i);
    agx_store_desc_fill(area + (kind == AGX_KERNEL_COPY || kind == AGX_KERNEL_ADDK || kind == AGX_KERNEL_MULK ? AGX_KERNEL_IN_OFF : 0), zero_va);
    if (kind == AGX_KERNEL_COPY || kind == AGX_KERNEL_ADDK || kind == AGX_KERNEL_MULK) {
        agx_chan_put64(slot, 0, area_gpu + AGX_KERNEL_IN_OFF);
        agx_chan_put64(slot, 8, area_gpu);
    } else
        agx_chan_put64(slot, 0, area_gpu);
}

uint32_t agx_kernel_check(enum agx_kernel kind, const uint8_t *area, uint32_t *stray)
{
    uint32_t bad = 0, st = 0, n = kind == AGX_KERNEL_STORE ? 1u : AGX_KERNEL_THREADS;

    if (!area || kind >= AGX_KERNEL_ALL || kind == AGX_KERNEL_TAB) { /* a table kernel is checked by agx_ktab_check */
        if (stray)
            *stray = 0;
        return 0xffffffffu;
    }
    for (uint32_t i = 0; i < AGX_KERNEL_WORDS; i++) {
        uint32_t v = 0;

        for (unsigned j = 0; j < 4; j++)
            v |= (uint32_t)area[4 * i + j] << (8 * j);
        if (i < n) {
            uint32_t want = kind == AGX_KERNEL_STORE ? 0x12345678u : kind == AGX_KERNEL_IOTA ? i : kind == AGX_KERNEL_ADDK ? i + AGX_KERNEL_ADDK_K : kind == AGX_KERNEL_MULK ? i * AGX_KERNEL_MULK_A + AGX_KERNEL_MULK_B : 0x1000u + i;

            if (kind == AGX_KERNEL_COPY) { /* out == in as read back, not the constant 0x1000 + i */
                want = 0;
                for (unsigned j = 0; j < 4; j++)
                    want |= (uint32_t)area[AGX_KERNEL_IN_OFF + 4 * i + j] << (8 * j);
            }
            bad += v != want;
        } else
            st += v != AGX_KERNEL_SENTINEL;
    }
    if (stray)
        *stray = st;
    return bad;
}

void agx_esl_helper_copy(uint8_t dst[AGX_CS_HELPER_BYTES])
{
    for (unsigned i = 0; i < AGX_CS_HELPER_BYTES; i++)
        dst[i] = esl_helper[i & 0xffu];
}

agx_status agx_esl_set_helper(uint8_t blk[AGX_ESL_MIN_BYTES], uint64_t helper_va)
{
    if (!blk || (helper_va & 0x3f) || helper_va >> 48)
        return AGX_EINVAL;
    esl_va_half(blk + 0x2c, (uint32_t)helper_va);         /* r0 = VA[31:0] */
    esl_va_half(blk + 0x40, (uint32_t)(helper_va >> 32)); /* r1 = VA[63:32] */
    return AGX_OK;
}

agx_status agx_uma_state_empty(struct agx_uma_state *st, uint64_t list_a, uint64_t list_b, uint32_t blk, uint32_t list_b_pages)
{
    if (!st || !list_a || !list_b || (list_a & 0x7f) || (list_b & 0x3f))
        return AGX_EINVAL;
    *st = (struct agx_uma_state){0};
    st->list_a = list_a;
    st->blk = blk;
    st->empty = 1; /* pages == 0 */
    st->list_b = list_b;
    st->v40 = list_b_pages;
    return AGX_OK;
}

agx_status agx_uma_state_filled(struct agx_uma_state *st, uint64_t page_list, uint64_t block_list, uint32_t blk_bytes, uint32_t nblocks)
{
    uint32_t cap = blk_bytes >> 12;

    if (!st || !page_list || !block_list || (page_list & 0x7f) || (block_list & 0x3f) || !nblocks || !cap || (blk_bytes & 0xfff))
        return AGX_EINVAL;
    *st = (struct agx_uma_state){0};
    st->list_a = page_list;
    st->blk = cap;                 /* w2 high: cap, in 4 KiB pages */
    st->pages = cap * nblocks;     /* w2 low */
    st->v24 = st->pages % cap;     /* w1 high */
    st->empty = 0;
    st->list_b = block_list;
    st->v40 = cap;                 /* w4 >> 44: blockBytes >> 12 */
    st->v3c = nblocks;             /* w5 */
    st->v38 = nblocks;             /* w7 low (block count when not empty) */
    return AGX_OK;
}

agx_status agx_uma_state_ring(struct agx_uma_state *st, uint32_t ring_entries)
{
    if (!st || st->empty || !st->pages || ring_entries < st->pages)
        return AGX_EINVAL;
    st->blk = ring_entries;              /* +0x1c: AGXUSCPrivMemFList+0x78, the capacity of the page list */
    st->v24 = st->pages % ring_entries;  /* +0x24: the tail (kext: pages - (pages / capacity) * capacity) */
    return AGX_OK;
}

agx_status agx_uma_fill_lists(void *page_list, size_t page_list_bytes, void *block_list, size_t block_list_bytes, uint64_t block_gpu, uint32_t blk_bytes, uint32_t nblocks)
{
    uint64_t pages = (uint64_t)nblocks * (blk_bytes >> 12);

    if (!page_list || !block_list || !nblocks || !blk_bytes || (blk_bytes & 0xfff) || (block_gpu & 0xfff) || pages * 8 > page_list_bytes ||
        (uint64_t)nblocks * 8 > block_list_bytes)
        return AGX_EINVAL;
    for (uint64_t i = 0; i < pages; i++)
        agx_chan_put64(page_list, i * 8, (block_gpu + (i << 12)) & 0xfffffffff000ULL);
    for (uint32_t n = 0; n < nblocks; n++)
        agx_chan_put64(block_list, n * 8ull, (block_gpu + (uint64_t)n * blk_bytes) & 0xfffffffff000ULL);
    return AGX_OK;
}

agx_status agx_uma_desc_load(void *table, uint32_t slot, const struct agx_uma_state *st)
{
    uint8_t *e;

    if (!table || !st || slot >= AGX_UMA_TABLE_BYTES / AGX_UMA_DESC_BYTES)
        return AGX_EINVAL;
    e = (uint8_t *)table + slot * AGX_UMA_DESC_BYTES;
    agx_chan_put64(e, 0x00, st->list_a >> 7 | (uint64_t)st->empty << 61);
    agx_chan_put64(e, 0x08, (uint64_t)st->v24 << 32 | st->v20);
    agx_chan_put64(e, 0x10, (uint64_t)st->blk << 32 | st->pages);
    agx_chan_put64(e, 0x18, 0);
    agx_chan_put64(e, 0x20, (uint64_t)st->v40 << 44 | st->list_b >> 6);
    agx_chan_put64(e, 0x28, (uint64_t)st->v3c | (uint64_t)st->v44 << 31);
    agx_chan_put64(e, 0x30, st->v48);
    agx_chan_put64(e, 0x38, (uint64_t)st->v4c << 32 | st->v38);
    return AGX_OK;
}

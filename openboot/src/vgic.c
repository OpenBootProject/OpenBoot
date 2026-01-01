/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */

// Virtual GICv3 register/translation model over Apple AIC v3 (T6050).
// Prototype; see vgic.h and uefi/notes/vgic.md. No MMIO in this file.

#include "vgic.h"

#include <string.h>

#define VGIC_IIDR_VALUE 0x0100043bU // implementer 0x43b, product 0, variant 1

// Internal "no pending interrupt" sentinel for best-pending selection. Must
// differ from every real INTID: 1023 (VGIC_SPURIOUS_INTID) is a valid SPI
// when spi_count = 1024, so it cannot double as the no-match marker.
#define VGIC_NO_PENDING 0xffffffffU

// GICD bitmap banks: which state a word read/write touches.
enum {
    VGIC_BANK_IGROUPR,
    VGIC_BANK_ISENABLER,
    VGIC_BANK_ICENABLER,
    VGIC_BANK_ISPENDR,
    VGIC_BANK_ICPENDR
};

static u32 vgic_spi_vector(struct vgic *g, u32 n)
{
    return g->cfg.spi_vector_base + (n - VGIC_INTID_SPI_BASE);
}

static struct vgic_cpu_state *vgic_cpu(struct vgic *g, u32 cpu)
{
    return &g->cpu[cpu];
}

static bool vgic_spi_pending(const struct vgic_spi_state *s)
{
    return s->line || s->sw_pending || s->latched;
}

// Canonical 32-bit affinity repack: Aff3 from MPIDR[39:32], Aff2:Aff1:Aff0
// from MPIDR[23:0]. MPIDR control bits (e.g. bit 31 on Apple cores) never
// leak into the affinity value, so IROUTER/SGI values stay RES1-free.
static u32 vgic_aff32(u64 mpidr)
{
    return (u32)((mpidr & 0xff00000000ULL) >> 8) | (u32)(mpidr & 0x00ffffffULL);
}

// IROUTER affinity value -> vCPU index, or 0xff when no vCPU carries it.
static u8 vgic_aff_to_cpu(struct vgic *g, u32 aff)
{
    u32 i;

    for (i = 0; i < g->cfg.num_cpus; i++) {
        if (vgic_aff32(g->cfg.cpu_mpidrs[i]) == aff)
            return (u8)i;
    }
    return 0xff;
}

// CoreLink ID register bank, offsets relative to the frame's PIDR4 (0xFFD0).
// QEMU gicv3_idreg layout; only PIDR0 differs between GICD (0x92) and GICR (0x93).
static u32 vgic_id_read(u32 off, bool gicd)
{
    switch (off) {
        case 0x00:
            return 0x44; // PIDR4: 4KB count, CoreLink-style
        case 0x04:
            return 0x00; // PIDR5
        case 0x08:
            return 0x00; // PIDR6
        case 0x0c:
            return 0x00; // PIDR7
        case 0x10:
            return gicd ? 0x92 : 0x93; // PIDR0
        case 0x14:
            return 0xb4; // PIDR1
        case 0x18:
            return 0x3b; // PIDR2: GICv3, JEP106 cont — the first Windows read (GICD+0xFFE8)
        case 0x1c:
            return 0x00; // PIDR3
        case 0x20:
            return 0x0d; // CIDR0
        case 0x24:
            return 0xf0; // CIDR1
        case 0x28:
            return 0x05; // CIDR2
        case 0x2c:
            return 0xb1; // CIDR3
        default:
            return 0; // the reserved gap reads zero
    }
}

static u64 vgic_gicr_typer(struct vgic *g, u32 cpu)
{
    u32 aff32 = vgic_aff32(g->cfg.cpu_mpidrs[cpu]);
    /* GICR_TYPER[63:32] is the canonical affinity word: Aff0 already sits in
     * aff32[7:0], so the whole word shifts up 32 (the Windows walk at ntoskrnl
     * RVA 0x4a9d78 repacks TYPER[55:32] | (TYPER[63:56]<<24) and compares it
     * against the CPU's own aff32 ). No extra shift, no
     * separate Aff0 placement. */
    u64 typer = (u64)aff32 << 32;

    if (cpu == g->cfg.num_cpus - 1)
        typer |= BIT(4); // Last
    return typer;
}

bool vgic_gicr_frame(u32 off, u32 num_cpus, u32 *cpu, u32 *frame_off)
{
    u32 frame = off / VGIC_GICR_FRAME_SIZE;

    if (frame >= num_cpus)
        return false;
    *cpu = frame;
    *frame_off = off % VGIC_GICR_FRAME_SIZE;
    return true;
}

bool vgic_init(struct vgic *g, const struct vgic_config *cfg, const struct vgic_aic_backend *backend)
{
    u32 n;

    if (!g || !cfg || !backend)
        return false;
    if (cfg->num_cpus == 0 || cfg->num_cpus > VGIC_MAX_CPUS)
        return false;
    if (cfg->spi_count < 32 || cfg->spi_count > VGIC_INTID_SPI_BASE + VGIC_MAX_SPIS)
        return false;
    if (cfg->spi_count % 32 != 0)
        return false;
    if (cfg->irqs_per_die == 0 || cfg->cpu_vectors == NULL || cfg->cpu_mpidrs == NULL)
        return false;
    if (!backend->global_enable || !backend->mask_set || !backend->mask_clear || !backend->route ||
        !backend->sgi_raise)
        return false;

    memset(g, 0, sizeof(*g));
    g->cfg = *cfg;
    g->backend = *backend;
    for (n = 0; n < VGIC_MAX_SPIS; n++) {
        g->spi[n].target = 0xff; // reset IROUTER affinity matches nothing
        g->spi[n].active_cpu = 0xff;
    }
    for (n = 0; n < cfg->num_cpus; n++)
        g->cpu[n].sgi_edge = 0xffff; // GICR_ICFGR0 reset: SGIs are edge by architecture
    return true;
}

//
// Best-pending selection shared by ICC_IAR1 and ICC_HPPIR1.
// Returns the winning INTID or VGIC_NO_PENDING; *prio_out (if non-NULL)
// receives its priority.
//

static u32 vgic_best_pending(struct vgic *g, u32 cpu, u8 *prio_out)
{
    struct vgic_cpu_state *c;
    u32 best = VGIC_NO_PENDING;
    u8 best_prio = 0xff;
    u32 id;
    u32 n;

    if (!g->gicd_enabled)
        return VGIC_NO_PENDING;
    c = vgic_cpu(g, cpu);
    if (!c->igrpen1)
        return VGIC_NO_PENDING;

    for (id = 0; id < VGIC_NR_SGI; id++) {
        if ((c->sgi_pending & (1U << id)) && c->sgi_priority[id] < best_prio &&
            c->sgi_priority[id] < c->pmr) {
            best = id;
            best_prio = c->sgi_priority[id];
        }
    }
    for (id = 0; id < VGIC_NR_PPI; id++) {
        if ((c->ppi_enabled & (1U << id)) && !(c->ppi_active & (1U << id)) &&
            ((c->ppi_line | c->ppi_latched | c->ppi_sw_pending) & (1U << id)) &&
            c->ppi_priority[id] < best_prio && c->ppi_priority[id] < c->pmr) {
            best = VGIC_NR_SGI + id;
            best_prio = c->ppi_priority[id];
        }
    }
    for (n = 0; n < g->cfg.spi_count - VGIC_INTID_SPI_BASE; n++) {
        struct vgic_spi_state *s = &g->spi[n];
        if (s->enabled && !s->active && vgic_spi_pending(s) && s->target == cpu &&
            s->priority < best_prio && s->priority < c->pmr) {
            best = VGIC_INTID_SPI_BASE + n;
            best_prio = s->priority;
        }
    }

    if (prio_out && best != VGIC_NO_PENDING)
        *prio_out = best_prio;
    return best;
}

u32 vgic_loaded_cpus(const struct vgic *g, u32 intid)
{
    u32 mask = 0, c;

    if (intid >= VGIC_LOADED_WORDS * 32)
        return 0;
    for (c = 0; c < g->cfg.num_cpus; c++)
        if (g->cpu[c].loaded[intid / 32] & (1U << (intid % 32)))
            mask |= 1U << c;
    return mask;
}

// SPI n is pended (an edge, ISPENDR) while one of its latches is already set. In no LR the two merge, as on hardware. In an LR the guest
// may take the loaded one before the next exit, and the fold would then consume this one with it (the SGI case of sgi_repend): mark it,
// so that fold keeps the latch. A merged double then fires twice, never zero times.
static bool vgic_spi_pend_again(struct vgic *g, u32 n)
{
    struct vgic_spi_state *s = &g->spi[n];

    if (!(s->latched || s->sw_pending) || !vgic_loaded_cpus(g, VGIC_INTID_SPI_BASE + n))
        return false;
    s->repend = 1;
    return true;
}

static bool vgic_active_push(struct vgic_cpu_state *c, u32 intid, u8 prio)
{
    if (c->active_count >= VGIC_MAX_ACTIVE)
        return false;
    c->active_intids[c->active_count] = (u16)intid;
    c->active_prios[c->active_count] = prio;
    c->active_count++;
    return true;
}

static bool vgic_active_drop(struct vgic_cpu_state *c, u32 intid, u8 *prio_out)
{
    u32 i;

    for (i = 0; i < c->active_count; i++) {
        if (c->active_intids[i] == (u16)intid) {
            if (prio_out)
                *prio_out = c->active_prios[i];
            c->active_count--;
            memmove(&c->active_intids[i], &c->active_intids[i + 1],
                    (c->active_count - i) * sizeof(c->active_intids[0]));
            memmove(&c->active_prios[i], &c->active_prios[i + 1],
                    (c->active_count - i) * sizeof(c->active_prios[0]));
            return true;
        }
    }
    return false;
}

//
// GICD bitmap banks (IGROUPR/ISENABLER/ICENABLER/ISPENDR/ICPENDR).
//
// Word w covers INTIDs 32w..32w+31; word 0 (private INTIDs 0..31) is RAZ/WI
// and SPI n lives in word n/32 (SPI 32 is word 1).
//

static bool vgic_gicd_bank_word(struct vgic *g, u32 offset, u32 base, u32 *word)
{
    u32 bytes = 4 * (g->cfg.spi_count / 32);

    if (offset < base || offset >= base + bytes || (offset & 3) != 0)
        return false;
    *word = (offset - base) / 4;
    return true;
}

static u32 vgic_gicd_bank_read(struct vgic *g, u32 offset, u32 base, u32 which)
{
    u32 w;
    u32 word = 0;
    u32 i;

    if (!vgic_gicd_bank_word(g, offset, base, &w))
        return 0;
    if (w == 0)
        return 0; // private INTIDs: RAZ
    for (i = 0; i < 32; i++) {
        u32 n = w * 32 + i - VGIC_INTID_SPI_BASE;

        if (n >= g->cfg.spi_count - VGIC_INTID_SPI_BASE)
            break;
        if (which == VGIC_BANK_IGROUPR && g->spi[n].group)
            word |= 1U << i;
        else if (which == VGIC_BANK_ISENABLER && g->spi[n].enabled)
            word |= 1U << i;
        else if ((which == VGIC_BANK_ISPENDR || which == VGIC_BANK_ICPENDR) &&
                 vgic_spi_pending(&g->spi[n]))
            word |= 1U << i;
    }
    return word;
}

static bool vgic_gicd_bank_write(struct vgic *g, u32 offset, u32 base, u32 which, u32 val)
{
    u32 w;
    u32 i;

    if (!vgic_gicd_bank_word(g, offset, base, &w))
        return false;
    if (w == 0)
        return true; // private INTIDs: WI
    for (i = 0; i < 32; i++) {
        u32 bit = w * 32 + i - VGIC_INTID_SPI_BASE;
        struct vgic_spi_state *s;

        if (bit >= g->cfg.spi_count - VGIC_INTID_SPI_BASE)
            break;
        s = &g->spi[bit];
        switch (which) {
            case VGIC_BANK_IGROUPR:
                s->group = (u8)((val >> i) & 1);
                break;
            case VGIC_BANK_ISENABLER:
                if ((val & (1U << i)) && !s->enabled) {
                    s->enabled = 1;
                    g->backend.mask_clear(g->backend.ctx, vgic_spi_vector(g, VGIC_INTID_SPI_BASE + bit));
                }
                break;
            case VGIC_BANK_ICENABLER:
                if ((val & (1U << i)) && s->enabled) {
                    s->enabled = 0;
                    g->backend.mask_set(g->backend.ctx, vgic_spi_vector(g, VGIC_INTID_SPI_BASE + bit));
                }
                break;
            case VGIC_BANK_ISPENDR:
                if (val & (1U << i)) {
                    vgic_spi_pend_again(g, bit);
                    s->sw_pending = 1;
                }
                break;
            case VGIC_BANK_ICPENDR:
                if (val & (1U << i)) {
                    s->sw_pending = 0; // device line unaffected, documented
                    s->latched = 0;    // an edge latch is cleared with the pending bit
                    s->repend = 0;
                }
                break;
        }
    }
    return true;
}

//
// GICD IROUTER: IROUTERn at 0x6000+8n for INTID n (0x6100 for SPI 32).
// The 64-bit register holds the target affinity in its low 32 bits.
//

static bool vgic_gicd_irouter_intid(struct vgic *g, u32 offset, u32 *intid)
{
    if (offset < VGIC_GICD_IROUTER_BASE)
        return false;
    offset -= VGIC_GICD_IROUTER_BASE;
    if (offset >= 8 * g->cfg.spi_count)
        return false;
    *intid = offset / 8;
    return true;
}

static bool vgic_gicd_irouter_write(struct vgic *g, u32 offset, u32 val)
{
    u32 n;
    struct vgic_spi_state *s;

    if (!vgic_gicd_irouter_intid(g, offset, &n))
        return false;
    if (n < VGIC_INTID_SPI_BASE)
        return true; // reserved for INTIDs 0..31: WI
    if ((offset & 7) == 4)
        return true; // high half is RES0: WI
    if ((offset & 7) != 0)
        return false;
    s = &g->spi[n - VGIC_INTID_SPI_BASE];
    {
        u8 old = s->target;
        u8 next = (val & BIT(31)) ? 0 : vgic_aff_to_cpu(g, val);

        // Moved while a vCPU holds it (active, or pending in an LR): that vCPU keeps what it holds until its EOI (vgic_irq_view,
        // vgic_lr_fold); only a new pending state goes to the new target.
        if (next != old && (s->active || vgic_loaded_cpus(g, n)))
            g->diag.retarget_busy++;
    }
    s->route_aff = val;
    if (val & BIT(31)) {
        // IRM: 1-of-N, never an affinity bit — raw bit31 must not fall through aff32
        // matching (it would look like Aff3 and match nothing). Lowest vCPU wins.
        s->target = 0;
    } else {
        s->target = vgic_aff_to_cpu(g, val);
    }
    if (s->target != 0xff)
        g->backend.route(g->backend.ctx, vgic_spi_vector(g, VGIC_INTID_SPI_BASE + (n - VGIC_INTID_SPI_BASE)),
                         s->target);
    return true;
}

// GICD ICFGR: ICFGRn at 0xC00+4n, 16 INTIDs per register (bit[2i+1] = edge for
// INTID 16n+i; bit[2i] is RES0). Words 0..1 (private INTIDs) are RAZ/WI.
static bool vgic_gicd_icfgr_word(struct vgic *g, u32 offset, u32 *word)
{
    if (offset < VGIC_GICD_ICFGR_BASE || offset >= VGIC_GICD_ICFGR_BASE + g->cfg.spi_count / 4 ||
        (offset & 3) != 0)
        return false;
    *word = (offset - VGIC_GICD_ICFGR_BASE) / 4;
    return true;
}

static u32 vgic_gicd_icfgr_read(struct vgic *g, u32 offset)
{
    u32 w, i, word = 0;

    if (!vgic_gicd_icfgr_word(g, offset, &w))
        return 0;
    for (i = 0; i < 16; i++) {
        u32 n = w * 16 + i;

        if (n >= VGIC_INTID_SPI_BASE && n < g->cfg.spi_count &&
            g->spi[n - VGIC_INTID_SPI_BASE].edge)
            word |= 2U << (2 * i);
    }
    return word;
}

static bool vgic_gicd_icfgr_write(struct vgic *g, u32 offset, u32 val)
{
    u32 w, i;

    if (!vgic_gicd_icfgr_word(g, offset, &w))
        return false;
    for (i = 0; i < 16; i++) {
        u32 n = w * 16 + i;

        if (n >= VGIC_INTID_SPI_BASE && n < g->cfg.spi_count)
            g->spi[n - VGIC_INTID_SPI_BASE].edge = (u8)((val >> (2 * i + 1)) & 1);
    }
    return true; // private-INTID words are WI, the rest store bit[2i+1]
}

//
// GICD active-state banks (ISACTIVER read-only readback, ICACTIVER write-only clear).
//

static bool vgic_gicd_isactiver_word(struct vgic *g, u32 offset, u32 *word)
{
    u32 base;

    // both banks span the same words: ISACTIVER [0x300, 0x380) reads, ICACTIVER writes
    if (offset < VGIC_GICD_ISACTIVER_BASE ||
        offset >= VGIC_GICD_ICACTIVER_BASE + g->cfg.spi_count / 8 || (offset & 3) != 0)
        return false;
    base = offset >= VGIC_GICD_ICACTIVER_BASE ? VGIC_GICD_ICACTIVER_BASE : VGIC_GICD_ISACTIVER_BASE;
    *word = (offset - base) / 4;
    return true;
}

static u32 vgic_gicd_isactiver_read(struct vgic *g, u32 offset)
{
    u32 w, i, word = 0;

    if (!vgic_gicd_isactiver_word(g, offset, &w))
        return 0;
    for (i = 0; i < 32; i++) {
        u32 n = w * 32 + i;

        if (n >= VGIC_INTID_SPI_BASE && n < g->cfg.spi_count &&
            g->spi[n - VGIC_INTID_SPI_BASE].active)
            word |= 1U << i;
    }
    return word;
}

static bool vgic_gicd_icactiver_write(struct vgic *g, u32 offset, u32 val)
{
    u32 w, i;

    if (!vgic_gicd_isactiver_word(g, offset, &w))
        return false;
    for (i = 0; i < 32; i++) {
        u32 n = w * 32 + i;
        struct vgic_spi_state *s;

        if (!(val & (1U << i)) || n < VGIC_INTID_SPI_BASE || n >= g->cfg.spi_count)
            continue;
        s = &g->spi[n - VGIC_INTID_SPI_BASE];
        s->active = 0;
        s->active_cpu = 0xff;
        // drop the matching priority-stack entry on the owning vCPU, no EOI AIC effect
        if (s->target != 0xff)
            vgic_active_drop(vgic_cpu(g, s->target), n, NULL);
    }
    return true; // private-INTID words are WI
}

//
// GICD
//

u32 vgic_gicd_read32(struct vgic *g, u32 offset)
{
    u32 n;
    u32 i;
    u32 value;

    switch (offset) {
        case VGIC_GICD_CTLR:
            // Stored control bits with RWP (bit 31) read clear; DS (bit 6) and ARE (bit 4)
            // always read 1 — single security state with ARE permanently on, the shape the
            // Windows group-enable sequence expects.
            return (g->gicd_ctlr & ~BIT(31)) | BIT(6) | BIT(4);
        case VGIC_GICD_TYPER:
            // ITLinesNumber = total INTIDs / 32 - 1 (spi_count includes 0..31).
            return g->cfg.spi_count / 32 - 1;
        case VGIC_GICD_IIDR:
            return VGIC_IIDR_VALUE;
        default:
            break;
    }

    if (offset >= VGIC_GICD_PIDR4 && offset <= VGIC_GICD_CIDR0 + 12 && (offset & 3) == 0)
        return vgic_id_read(offset - VGIC_GICD_PIDR4, true);

    if (offset >= VGIC_GICD_IGROUPR_BASE && offset < VGIC_GICD_IGROUPR_BASE + 0x80 &&
        vgic_gicd_bank_word(g, offset, VGIC_GICD_IGROUPR_BASE, &n))
        return vgic_gicd_bank_read(g, offset, VGIC_GICD_IGROUPR_BASE, VGIC_BANK_IGROUPR);
    if (offset >= VGIC_GICD_ISENABLER_BASE && offset < VGIC_GICD_ISENABLER_BASE + 0x80 &&
        vgic_gicd_bank_word(g, offset, VGIC_GICD_ISENABLER_BASE, &n))
        return vgic_gicd_bank_read(g, offset, VGIC_GICD_ISENABLER_BASE, VGIC_BANK_ISENABLER);
    if (offset >= VGIC_GICD_ICENABLER_BASE && offset < VGIC_GICD_ICENABLER_BASE + 0x80 &&
        vgic_gicd_bank_word(g, offset, VGIC_GICD_ICENABLER_BASE, &n))
        return vgic_gicd_bank_read(g, offset, VGIC_GICD_ICENABLER_BASE, VGIC_BANK_ISENABLER);
    if (offset >= VGIC_GICD_ISPENDR_BASE && offset < VGIC_GICD_ISPENDR_BASE + 0x80 &&
        vgic_gicd_bank_word(g, offset, VGIC_GICD_ISPENDR_BASE, &n))
        return vgic_gicd_bank_read(g, offset, VGIC_GICD_ISPENDR_BASE, VGIC_BANK_ISPENDR);
    if (offset >= VGIC_GICD_ICPENDR_BASE && offset < VGIC_GICD_ICPENDR_BASE + 0x80 &&
        vgic_gicd_bank_word(g, offset, VGIC_GICD_ICPENDR_BASE, &n))
        return vgic_gicd_bank_read(g, offset, VGIC_GICD_ICPENDR_BASE, VGIC_BANK_ICPENDR);
    if (offset >= VGIC_GICD_IPRIORITYR_BASE && offset < VGIC_GICD_IPRIORITYR_BASE + g->cfg.spi_count) {
        // Byte array: byte at 0x400+k holds the priority of INTID k.
        value = 0;
        for (i = 0; i < 4; i++) {
            n = (offset - VGIC_GICD_IPRIORITYR_BASE) + i; // INTID
            if (n >= VGIC_INTID_SPI_BASE && n < g->cfg.spi_count)
                value |= (u32)g->spi[n - VGIC_INTID_SPI_BASE].priority << (8 * i);
        }
        return value;
    }
    if (offset >= VGIC_GICD_ICFGR_BASE && offset < VGIC_GICD_ICFGR_BASE + g->cfg.spi_count / 4)
        return vgic_gicd_icfgr_read(g, offset);
    if (offset >= VGIC_GICD_ISACTIVER_BASE &&
        offset < VGIC_GICD_ISACTIVER_BASE + g->cfg.spi_count / 8)
        return vgic_gicd_isactiver_read(g, offset);
    if (vgic_gicd_irouter_intid(g, offset, &n)) {
        if (n < VGIC_INTID_SPI_BASE)
            return 0;
        if ((offset & 7) != 0)
            return 0; // high half and sub-word offsets are RES0/RAZ
        return g->spi[n - VGIC_INTID_SPI_BASE].route_aff;
    }
    return 0;
}

u64 vgic_gicd_read64(struct vgic *g, u32 offset)
{
    u32 n;

    if (!vgic_gicd_irouter_intid(g, offset, &n))
        return 0;
    if (n < VGIC_INTID_SPI_BASE || (offset & 7) != 0)
        return 0;
    return g->spi[n - VGIC_INTID_SPI_BASE].route_aff;
}

bool vgic_gicd_write32(struct vgic *g, u32 offset, u32 val)
{
    if (offset == VGIC_GICD_CTLR) {
        bool want = (val & 0x2) != 0; // EnableGrp1 (single security state)
        if (want && !g->gicd_enabled)
            g->backend.global_enable(g->backend.ctx);
        g->gicd_enabled = want;
        g->gicd_ctlr = val & ~BIT(31); // RWP is read-only
        return true;
    }

    if (offset >= VGIC_GICD_IGROUPR_BASE && offset < VGIC_GICD_IGROUPR_BASE + 0x80)
        return vgic_gicd_bank_write(g, offset, VGIC_GICD_IGROUPR_BASE, VGIC_BANK_IGROUPR, val);
    if (offset >= VGIC_GICD_ISENABLER_BASE && offset < VGIC_GICD_ISENABLER_BASE + 0x80)
        return vgic_gicd_bank_write(g, offset, VGIC_GICD_ISENABLER_BASE, VGIC_BANK_ISENABLER, val);
    if (offset >= VGIC_GICD_ICENABLER_BASE && offset < VGIC_GICD_ICENABLER_BASE + 0x80)
        return vgic_gicd_bank_write(g, offset, VGIC_GICD_ICENABLER_BASE, VGIC_BANK_ICENABLER, val);
    if (offset >= VGIC_GICD_ISPENDR_BASE && offset < VGIC_GICD_ISPENDR_BASE + 0x80)
        return vgic_gicd_bank_write(g, offset, VGIC_GICD_ISPENDR_BASE, VGIC_BANK_ISPENDR, val);
    if (offset >= VGIC_GICD_ICPENDR_BASE && offset < VGIC_GICD_ICPENDR_BASE + 0x80)
        return vgic_gicd_bank_write(g, offset, VGIC_GICD_ICPENDR_BASE, VGIC_BANK_ICPENDR, val);
    if (offset >= VGIC_GICD_IPRIORITYR_BASE && offset < VGIC_GICD_IPRIORITYR_BASE + g->cfg.spi_count) {
        u32 i;

        for (i = 0; i < 4; i++) {
            u32 n = (offset - VGIC_GICD_IPRIORITYR_BASE) + i; // INTID
            if (n >= VGIC_INTID_SPI_BASE && n < g->cfg.spi_count)
                g->spi[n - VGIC_INTID_SPI_BASE].priority = (u8)(val >> (8 * i));
        }
        return true;
    }
    if (offset >= VGIC_GICD_ICFGR_BASE && offset < VGIC_GICD_ICFGR_BASE + g->cfg.spi_count / 4)
        return vgic_gicd_icfgr_write(g, offset, val);
    if (offset >= VGIC_GICD_ICACTIVER_BASE &&
        offset < VGIC_GICD_ICACTIVER_BASE + g->cfg.spi_count / 8)
        return vgic_gicd_icactiver_write(g, offset, val);
    return vgic_gicd_irouter_write(g, offset, val);
}

u8 vgic_gicd_ipriority_read8(struct vgic *g, u32 offset)
{
    u32 word;

    if (offset < VGIC_GICD_IPRIORITYR_BASE || offset >= VGIC_GICD_IPRIORITYR_BASE + g->cfg.spi_count)
        return 0;
    word = vgic_gicd_read32(g, offset & ~3u); /* the aligned word through the 32-bit path */
    return (u8)(word >> ((offset & 3u) * 8));
}

bool vgic_gicd_ipriority_write8(struct vgic *g, u32 offset, u8 val)
{
    u32 word, shift;

    if (offset < VGIC_GICD_IPRIORITYR_BASE || offset >= VGIC_GICD_IPRIORITYR_BASE + g->cfg.spi_count)
        return false;
    shift = (offset & 3u) * 8;
    word = vgic_gicd_read32(g, offset & ~3u);
    word = (word & ~(0xffu << shift)) | ((u32)val << shift); /* RMW only the addressed byte */
    return vgic_gicd_write32(g, offset & ~3u, word);
}

bool vgic_gicd_write64(struct vgic *g, u32 offset, u64 val)
{
    if ((offset & 7) != 0)
        return false;
    return vgic_gicd_irouter_write(g, offset, (u32)val);
}

//
// GICR (RD frame + SGI frame, per CPU)
//

u32 vgic_gicr_read32(struct vgic *g, u32 cpu, u32 offset)
{
    struct vgic_cpu_state *c;
    u32 value = 0;
    u32 i;

    if (cpu >= g->cfg.num_cpus)
        return 0;
    c = vgic_cpu(g, cpu);

    if (offset < VGIC_GICR_SGI_FRAME) { // RD frame
        switch (offset) {
            case VGIC_GICR_RD_CTLR:
                return 0;
            case VGIC_GICR_IIDR:
                return VGIC_IIDR_VALUE;
            case VGIC_GICR_TYPER:
                return (u32)vgic_gicr_typer(g, cpu);
            case VGIC_GICR_TYPER + 4:
                return (u32)(vgic_gicr_typer(g, cpu) >> 32);
            case VGIC_GICR_WAKER:
                return 0; // model reports awake (Sleep/ProcessorSleep clear)
            default:
                break;
        }
        if (offset >= VGIC_GICR_PIDR4 && offset <= VGIC_GICR_CIDR0 + 12 && (offset & 3) == 0)
            return vgic_id_read(offset - VGIC_GICR_PIDR4, false);
        return 0;
    }

    if (offset < 2 * VGIC_GICR_SGI_FRAME) { // SGI frame
        u32 o = offset - VGIC_GICR_SGI_FRAME;

        if ((offset & 3) == 0) {
            switch (o) {
                case VGIC_GICR_CTLR - VGIC_GICR_SGI_FRAME:
                    return 0;
                case VGIC_GICR_IGROUPR0 - VGIC_GICR_SGI_FRAME:
                    return c->ppi_group << VGIC_NR_SGI;
                case VGIC_GICR_ISENABLER0 - VGIC_GICR_SGI_FRAME:
                case VGIC_GICR_ICENABLER0 - VGIC_GICR_SGI_FRAME:
                    return c->ppi_enabled << VGIC_NR_SGI;
                case VGIC_GICR_ISPENDR0 - VGIC_GICR_SGI_FRAME:
                case VGIC_GICR_ICPENDR0 - VGIC_GICR_SGI_FRAME:
                    return (c->ppi_line | c->ppi_latched | c->ppi_sw_pending) << VGIC_NR_SGI;
                case VGIC_GICR_ICFGR0 - VGIC_GICR_SGI_FRAME: {
                    u32 word = 0;

                    for (i = 0; i < VGIC_NR_SGI; i++)
                        if ((c->sgi_edge >> i) & 1)
                            word |= 2U << (2 * i);
                    return word;
                }
                case VGIC_GICR_ISACTIVER0 - VGIC_GICR_SGI_FRAME: {
                    u32 word = 0;
                    u32 id;

                    for (id = 0; id < VGIC_NR_SGI; id++) {
                        u32 k;

                        for (k = 0; k < c->active_count; k++)
                            if (c->active_intids[k] == id)
                                word |= 1U << id;
                    }
                    word |= c->sgi_active | c->ppi_active << VGIC_NR_SGI;
                    return word;
                }
                case VGIC_GICR_ICFGR1 - VGIC_GICR_SGI_FRAME: {
                    u32 word = 0;

                    for (i = 0; i < VGIC_NR_PPI; i++)
                        if ((c->ppi_edge >> i) & 1)
                            word |= 2U << (2 * i);
                    return word;
                }
                default:
                    break;
            }
        }
        if (o >= VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME &&
            o < VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME + 32) {
            for (i = 0; i < 4; i++) {
                u32 id = o - (VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME) + i;
                if (id < VGIC_NR_SGI)
                    value |= (u32)c->sgi_priority[id] << (8 * i);
                else if (id < VGIC_NR_SGI + VGIC_NR_PPI)
                    value |= (u32)c->ppi_priority[id - VGIC_NR_SGI] << (8 * i);
            }
            return value;
        }
        if (offset >= VGIC_GICR_SGI_PIDR4 && offset <= VGIC_GICR_SGI_CIDR0 + 12 && (offset & 3) == 0)
            return vgic_id_read(offset - VGIC_GICR_SGI_PIDR4, false);
        return 0;
    }

    return 0; // beyond the redistributor: fail closed
}

u64 vgic_gicr_read64(struct vgic *g, u32 cpu, u32 offset)
{
    if (cpu >= g->cfg.num_cpus)
        return 0;
    switch (offset) {
        case VGIC_GICR_TYPER:
            return vgic_gicr_typer(g, cpu);
        case VGIC_GICR_PROPBASER:
            return g->cpu[cpu].propbaser;
        case VGIC_GICR_PENDBASER:
            return g->cpu[cpu].pendbaser;
        default:
            return 0;
    }
}

bool vgic_gicr_write32(struct vgic *g, u32 cpu, u32 offset, u32 val)
{
    struct vgic_cpu_state *c;
    u32 i;
    u32 id;

    if (cpu >= g->cfg.num_cpus)
        return false;
    c = vgic_cpu(g, cpu);

    if (offset < VGIC_GICR_SGI_FRAME) { // RD frame
        switch (offset) {
            case VGIC_GICR_RD_CTLR:
            case VGIC_GICR_WAKER:
                return true; // accepted; model stays awake
            default:
                return false; // RO registers, ID banks and gaps fail closed
        }
    }

    if (offset >= 2 * VGIC_GICR_SGI_FRAME)
        return false;

    {
        u32 o = offset - VGIC_GICR_SGI_FRAME;

        if ((offset & 3) == 0) {
            switch (o) {
                case VGIC_GICR_CTLR - VGIC_GICR_SGI_FRAME:
                    return true; // redistributor always on
                case VGIC_GICR_IGROUPR0 - VGIC_GICR_SGI_FRAME:
                    c->ppi_group = val >> VGIC_NR_SGI;
                    return true;
                case VGIC_GICR_ISENABLER0 - VGIC_GICR_SGI_FRAME:
                    for (i = 0; i < VGIC_NR_PPI; i++) {
                        if ((val & (1U << (VGIC_NR_SGI + i))) && !(c->ppi_enabled & (1U << i))) {
                            c->ppi_enabled |= 1U << i;
                            g->backend.mask_clear(g->backend.ctx, g->cfg.cpu_vectors[cpu]);
                        }
                    }
                    return true;
                case VGIC_GICR_ICENABLER0 - VGIC_GICR_SGI_FRAME:
                    for (i = 0; i < VGIC_NR_PPI; i++) {
                        if ((val & (1U << (VGIC_NR_SGI + i))) && (c->ppi_enabled & (1U << i))) {
                            c->ppi_enabled &= ~(1U << i);
                            g->backend.mask_set(g->backend.ctx, g->cfg.cpu_vectors[cpu]);
                        }
                    }
                    return true;
                case VGIC_GICR_ISPENDR0 - VGIC_GICR_SGI_FRAME:
                    c->ppi_sw_pending |= val >> VGIC_NR_SGI;
                    return true;
                case VGIC_GICR_ICPENDR0 - VGIC_GICR_SGI_FRAME:
                    c->ppi_sw_pending &= ~(val >> VGIC_NR_SGI);
                    c->ppi_latched &= ~(val >> VGIC_NR_SGI); // an edge latch is cleared with the pending bit
                    return true;
                case VGIC_GICR_ICFGR0 - VGIC_GICR_SGI_FRAME:
                    return true; // SGIs are fixed edge: ICFGR0 is read-only in effect (WI)
                case VGIC_GICR_ICFGR1 - VGIC_GICR_SGI_FRAME: {
                    u32 edge = 0;

                    for (i = 0; i < 16; i++) // bit[2i+1] of the word is INTID i's polarity
                        edge |= ((val >> (2 * i + 1)) & 1) << i;
                    c->ppi_edge = edge;
                    return true;
                }
                case VGIC_GICR_ICACTIVER0 - VGIC_GICR_SGI_FRAME:
                    c->sgi_active &= ~(val & 0xffff);
                    for (i = 0; i < VGIC_NR_SGI; i++)
                        if (val & (1U << i))
                            vgic_active_drop(c, i, NULL);
                    for (i = 0; i < VGIC_NR_PPI; i++)
                        if (val & (1U << (VGIC_NR_SGI + i))) {
                            c->ppi_active &= ~(1U << i);
                            vgic_active_drop(c, VGIC_NR_SGI + i, NULL); // the stack holds the full INTID
                        }
                    return true;
                default:
                    break;
            }
        }
        if (o >= VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME &&
            o < VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME + 32) {
            for (i = 0; i < 4; i++) {
                id = o - (VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME) + i;
                if (id < VGIC_NR_SGI)
                    c->sgi_priority[id] = (u8)(val >> (8 * i));
                else if (id < VGIC_NR_SGI + VGIC_NR_PPI)
                    c->ppi_priority[id - VGIC_NR_SGI] = (u8)(val >> (8 * i));
            }
            return true;
        }
        return false;
    }
}

u8 vgic_gicr_ipriority_read8(struct vgic *g, u32 cpu, u32 offset)
{
    u32 o, word;

    if (offset < VGIC_GICR_SGI_FRAME)
        return 0;
    o = offset - VGIC_GICR_SGI_FRAME;
    if (o < VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME ||
        o >= VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME + 32)
        return 0;
    word = vgic_gicr_read32(g, cpu, offset & ~3u);
    return (u8)(word >> ((offset & 3u) * 8));
}

bool vgic_gicr_ipriority_write8(struct vgic *g, u32 cpu, u32 offset, u8 val)
{
    u32 o, word, shift;

    if (offset < VGIC_GICR_SGI_FRAME)
        return false;
    o = offset - VGIC_GICR_SGI_FRAME;
    if (o < VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME ||
        o >= VGIC_GICR_IPRIORITYR0 - VGIC_GICR_SGI_FRAME + 32)
        return false;
    shift = (offset & 3u) * 8;
    word = vgic_gicr_read32(g, cpu, offset & ~3u);
    word = (word & ~(0xffu << shift)) | ((u32)val << shift);
    return vgic_gicr_write32(g, cpu, offset & ~3u, word);
}

bool vgic_gicr_write64(struct vgic *g, u32 cpu, u32 offset, u64 val)
{
    if (cpu >= g->cfg.num_cpus)
        return false;
    switch (offset) {
        case VGIC_GICR_PROPBASER:
            g->cpu[cpu].propbaser = val;
            return true;
        case VGIC_GICR_PENDBASER:
            g->cpu[cpu].pendbaser = val;
            return true;
        default:
            return false;
    }
}

//
// CPU interface (software fallback; never called from the production EL2
// path, which services local ICC accesses with the hardware ICH).
//

u32 vgic_icc_iar1(struct vgic *g, u32 cpu)
{
    struct vgic_cpu_state *c;
    u8 prio = 0;
    u32 intid;

    if (cpu >= g->cfg.num_cpus)
        return VGIC_SPURIOUS_INTID;
    c = vgic_cpu(g, cpu);
    intid = vgic_best_pending(g, cpu, &prio);

    if (intid == VGIC_NO_PENDING)
        return VGIC_SPURIOUS_INTID;
    if (!vgic_active_push(c, intid, prio))
        return VGIC_SPURIOUS_INTID;

    if (intid < VGIC_NR_SGI) {
        c->sgi_pending &= ~(1U << intid);
        c->sgi_repend &= ~(1U << intid);
    } else if (intid < VGIC_INTID_SPI_BASE) {
        u32 ppi = intid - VGIC_NR_SGI;

        c->ppi_active |= 1U << ppi;
        c->ppi_sw_pending &= ~(1U << ppi);
        c->ppi_latched &= ~(1U << ppi);
    } else {
        struct vgic_spi_state *s = &g->spi[intid - VGIC_INTID_SPI_BASE];

        s->active = 1;
        s->active_cpu = (u8)cpu;
        s->sw_pending = 0; // level line stays asserted; re-pends after EOI
        s->latched = 0;    // edge pending is consumed by the acknowledge
        s->repend = 0;
        s->n_taken++;
    }
    return intid;
}

void vgic_icc_eoir1(struct vgic *g, u32 cpu, u32 intid)
{
    struct vgic_cpu_state *c;
    u8 prio = 0;

    if (cpu >= g->cfg.num_cpus || intid > VGIC_SPURIOUS_INTID)
        return; // INTID 1023 is a valid SPI when spi_count = 1024
    c = vgic_cpu(g, cpu);
    if (!vgic_active_drop(c, intid, &prio))
        return; // EOIR without a matching active: ignored (documented)

    if (intid < VGIC_NR_SGI) {
        // SGI: no AIC effect; pending bit was already cleared at ack.
        return;
    }
    if (intid < VGIC_INTID_SPI_BASE) {
        c->ppi_active &= ~(1U << (intid - VGIC_NR_SGI));
        g->backend.mask_clear(g->backend.ctx, g->cfg.cpu_vectors[cpu]);
        return;
    }
    // SPI: EOI == MaskClr on AIC (vendor driver interrupt path, observation).
    g->spi[intid - VGIC_INTID_SPI_BASE].active = 0;
    g->spi[intid - VGIC_INTID_SPI_BASE].active_cpu = 0xff;
    g->backend.mask_clear(g->backend.ctx, vgic_spi_vector(g, intid));
}

u32 vgic_icc_hppir1(struct vgic *g, u32 cpu)
{
    u32 intid;

    if (cpu >= g->cfg.num_cpus)
        return VGIC_SPURIOUS_INTID;
    intid = vgic_best_pending(g, cpu, NULL);
    return intid == VGIC_NO_PENDING ? VGIC_SPURIOUS_INTID : intid;
}

u32 vgic_icc_rpr(struct vgic *g, u32 cpu)
{
    struct vgic_cpu_state *c;
    u8 best = 0xff; // idle priority
    u32 i;

    if (cpu >= g->cfg.num_cpus)
        return 0xff;
    c = vgic_cpu(g, cpu);
    for (i = 0; i < c->active_count; i++) {
        if (c->active_prios[i] < best)
            best = c->active_prios[i];
    }
    return best;
}

void vgic_icc_pmr_write(struct vgic *g, u32 cpu, u32 val)
{
    if (cpu >= g->cfg.num_cpus)
        return;
    vgic_cpu(g, cpu)->pmr = val & 0xff;
}

void vgic_icc_igrpen1_write(struct vgic *g, u32 cpu, bool enable)
{
    if (cpu >= g->cfg.num_cpus)
        return;
    vgic_cpu(g, cpu)->igrpen1 = enable;
}

static u64 vgic_now(const struct vgic *g)
{
    return g->backend.now ? g->backend.now(g->backend.ctx) : 0;
}

u32 vgic_icc_sgi1r_write(struct vgic *g, u32 cpu, u64 val)
{
    u32 intid = (u32)(val >> 24) & 0xf;   // INTID[27:24]
    u32 list = (u32)val & 0xffff;         // TargetList[15:0], one bit per Aff0
    u32 aff1 = (u32)(val >> 16) & 0xff;   // Aff1[23:16]
    u32 aff2 = (u32)(val >> 32) & 0xff;   // Aff2[39:32]
    u32 aff3 = (u32)(val >> 48) & 0xff;   // Aff3[55:48]
    bool irm = (val & BIT(40)) != 0;      // IRM[40]
    u32 aff = (aff3 << 16) | (aff2 << 8) | aff1;
    u32 reached = 0, matched = 0; // matched: the TargetList bits some vCPU carries
    u32 t;

    if (cpu >= g->cfg.num_cpus)
        return 0;
    if (cpu < VGIC_MAX_CPUS) {
        struct vgic_sgi_rec *r = &g->sgi_tx[cpu][g->sgi_tx_n[cpu]++ % VGIC_SGI_RING];

        r->meta = vgic_sgi_tx_meta(intid, irm, list);
        r->time = vgic_now(g);
    }
    if (aff3 != 0)
        return VGIC_SGI_UNMATCHED; // ICH_VTR.A3V=0 on T6050: Aff3 must be zero
    for (t = 0; t < g->cfg.num_cpus; t++) {
        u32 aff32 = vgic_aff32(g->cfg.cpu_mpidrs[t]);
        bool match;

        if (irm) {
            match = t != cpu; // IRM=1 signals all PEs except the sender (KVM/ARM)
        } else {
            u32 a0 = aff32 & 0xff;
            match = (aff32 >> 8) == aff && a0 < 16 && (list & (1U << a0)) != 0;
            if (match)
                matched |= 1U << a0;
        }
        if (!match)
            continue;
        // Sent again while the bit is set and already in an LR: the guest may take the loaded one before the next exit, and the
        // fold would then consume this one too. Mark it so the fold keeps it pending (a merged double fires twice, never zero times).
        if (intid < VGIC_NR_SGI && (g->cpu[t].sgi_pending & g->cpu[t].loaded[0] & (1U << intid)))
            g->cpu[t].sgi_repend |= 1U << intid;
        g->cpu[t].sgi_pending |= 1U << intid;
        if (t == cpu)
            reached |= VGIC_SGI_SELF; // completed on this core by the next LR fill, no doorbell
        else
            g->backend.sgi_raise(g->backend.ctx, t, intid);
    }
    if (irm ? g->cfg.num_cpus == 1 : matched != list)
        reached |= VGIC_SGI_UNMATCHED;
    return reached;
}

//
// Device side
//

void vgic_spi_set_line(struct vgic *g, u32 spi, bool level)
{
    struct vgic_spi_state *s;

    if (spi < VGIC_INTID_SPI_BASE || spi >= g->cfg.spi_count)
        return;
    s = &g->spi[spi - VGIC_INTID_SPI_BASE];
    if (level && !s->line) {
        s->n_raise++;
        if (!g->gicd_enabled || !s->enabled || s->target == 0xff)
            g->diag.unrouted++;
        if (s->edge) {
            g->diag.edges++;
            if (vgic_spi_pend_again(g, spi - VGIC_INTID_SPI_BASE))
                g->diag.repend++;
            else if (s->latched)
                g->diag.merged++;
            s->latched = 1; // rising edge of an edge-triggered line latches pending
        }
    }
    s->line = level ? 1 : 0;
}

void vgic_spi_pulse(struct vgic *g, u32 spi)
{
    if (spi < VGIC_INTID_SPI_BASE || spi >= g->cfg.spi_count)
        return;
    if (!g->spi[spi - VGIC_INTID_SPI_BASE].edge)
        g->diag.level_pulse++;
    vgic_spi_set_line(g, spi, true);
    vgic_spi_set_line(g, spi, false);
}

bool vgic_spi_target_cpu(const struct vgic *g, u32 spi, u32 *cpu)
{
    const struct vgic_spi_state *s;

    if (spi < VGIC_INTID_SPI_BASE || spi >= g->cfg.spi_count)
        return false;
    s = &g->spi[spi - VGIC_INTID_SPI_BASE];
    if (!g->gicd_enabled || !s->enabled || s->target == 0xff)
        return false;
    *cpu = s->target;
    return true;
}

void vgic_ppi_set_line(struct vgic *g, u32 cpu, u32 ppi, bool level)
{
    struct vgic_cpu_state *c;

    if (cpu >= g->cfg.num_cpus || ppi >= VGIC_NR_PPI)
        return;
    c = vgic_cpu(g, cpu);
    if (level) {
        if (!((c->ppi_line >> ppi) & 1) && ((c->ppi_edge >> ppi) & 1))
            c->ppi_latched |= 1U << ppi; // rising edge of an edge-triggered PPI latches
        c->ppi_line |= 1U << ppi;
    } else {
        c->ppi_line &= ~(1U << ppi);
    }
}

//
// Hardware List Register backend (see vgic.h): per-interrupt state only, no
// software ICC field (pmr, igrpen1, the active stack) is read or written.
//

// One interrupt as an LR carries it.
struct vgic_irq_view {
    u8 prio;
    bool enabled, active, level;
    bool pending; // the latches always, a level line only while the interrupt is inactive
};

static void vgic_bit(u32 *word, u32 bit, bool on)
{
    if (on)
        *word |= bit;
    else
        *word &= ~bit;
}

// False for an INTID this vCPU cannot hold: out of range, or an SPI that is another vCPU's. An inactive SPI is the vCPU's it is routed
// to. An active one is the vCPU's that acknowledged it, wherever IROUTER points now: only that vCPU's LR can take the guest's EOI, and
// until then the new target gets nothing of it (an SPI's active state is one, GICv3 4.1). `held`: the caller has the INTID in one of this
// vCPU's LRs (the fold), so the routing is not asked.
static bool vgic_irq_view_of(struct vgic *g, u32 cpu, u32 intid, struct vgic_irq_view *v, bool held)
{
    struct vgic_cpu_state *c;

    if (cpu >= g->cfg.num_cpus)
        return false;
    c = vgic_cpu(g, cpu);
    if (intid < VGIC_NR_SGI) {
        u32 bit = 1U << intid;

        v->prio = c->sgi_priority[intid];
        v->enabled = true; // the model stores no SGI enable (ISENABLER0 SGI bits are not kept)
        v->active = (c->sgi_active & bit) != 0;
        v->level = false; // SGIs are edge by architecture
        v->pending = (c->sgi_pending & bit) != 0;
    } else if (intid < VGIC_INTID_SPI_BASE) {
        u32 bit = 1U << (intid - VGIC_NR_SGI);

        v->prio = c->ppi_priority[intid - VGIC_NR_SGI];
        v->enabled = (c->ppi_enabled & bit) != 0;
        v->active = (c->ppi_active & bit) != 0;
        v->level = (c->ppi_edge & bit) == 0;
        v->pending = ((c->ppi_latched | c->ppi_sw_pending) & bit) != 0 ||
                     (v->level && (c->ppi_line & bit) != 0 && !v->active);
    } else if (intid < g->cfg.spi_count) {
        struct vgic_spi_state *s = &g->spi[intid - VGIC_INTID_SPI_BASE];

        if (!held && (s->active ? s->active_cpu != cpu : s->target != cpu))
            return false;
        v->prio = s->priority;
        v->enabled = s->enabled != 0;
        v->active = s->active != 0;
        v->level = !s->edge;
        v->pending = s->latched || s->sw_pending || (v->level && s->line && !s->active);
    } else {
        return false;
    }
    return true;
}

static bool vgic_irq_view(struct vgic *g, u32 cpu, u32 intid, struct vgic_irq_view *v)
{
    return vgic_irq_view_of(g, cpu, intid, v, false);
}

void vgic_irq_set_active(struct vgic *g, u32 cpu, u32 intid, bool active)
{
    struct vgic_cpu_state *c;

    if (cpu >= g->cfg.num_cpus)
        return;
    c = vgic_cpu(g, cpu);
    if (intid < VGIC_NR_SGI)
        vgic_bit(&c->sgi_active, 1U << intid, active);
    else if (intid < VGIC_INTID_SPI_BASE)
        vgic_bit(&c->ppi_active, 1U << (intid - VGIC_NR_SGI), active);
    else if (intid < g->cfg.spi_count) {
        struct vgic_spi_state *s = &g->spi[intid - VGIC_INTID_SPI_BASE];

        if (active) {
            s->active = 1;
            s->active_cpu = (u8)cpu;
        } else if (!s->active || s->active_cpu == cpu) { // another vCPU's acknowledge is not this one's to end
            s->active = 0;
            s->active_cpu = 0xff;
        }
    }
}

void vgic_irq_set_pending(struct vgic *g, u32 cpu, u32 intid, bool pending)
{
    struct vgic_cpu_state *c;

    if (cpu >= g->cfg.num_cpus)
        return;
    c = vgic_cpu(g, cpu);
    if (intid < VGIC_NR_SGI) {
        vgic_bit(&c->sgi_pending, 1U << intid, pending);
        if (!pending)
            c->sgi_repend &= ~(1U << intid);
    } else if (intid < VGIC_INTID_SPI_BASE) {
        u32 bit = 1U << (intid - VGIC_NR_SGI);

        vgic_bit(&c->ppi_sw_pending, bit, pending);
        if (!pending)
            c->ppi_latched &= ~bit;
    } else if (intid < g->cfg.spi_count) {
        struct vgic_spi_state *s = &g->spi[intid - VGIC_INTID_SPI_BASE];

        s->sw_pending = pending;
        if (!pending) {
            s->latched = 0;
            s->repend = 0;
        }
    }
}

// The one definition of "can be delivered": the LR fill loads such an
// interrupt as pending, and eligibility (with it the WFI wake test) asks it
// of an inactive one.
static bool vgic_irq_deliverable(const struct vgic *g, const struct vgic_irq_view *v)
{
    return g->gicd_enabled && v->enabled && v->pending;
}

bool vgic_irq_eligible(struct vgic *g, u32 cpu, u32 intid, u8 priority)
{
    struct vgic_irq_view v;

    return vgic_irq_view(g, cpu, intid, &v) && vgic_irq_deliverable(g, &v) && !v.active && v.prio < priority;
}

bool vgic_wfi_pending(struct vgic *g, u32 cpu)
{
    u32 intid;

    for (intid = 0; intid < g->cfg.spi_count; intid++)
        if (vgic_irq_eligible(g, cpu, intid, 0xff)) // 0xff: no mask, only the idle priority is never signalled
            return true;
    return false;
}

void vgic_cpu_reset(struct vgic *g, u32 cpu)
{
    if (cpu >= g->cfg.num_cpus)
        return;
    memset(&g->cpu[cpu], 0, sizeof(g->cpu[cpu]));
    g->cpu[cpu].sgi_edge = 0xffff; // GICR_ICFGR0 reset, as vgic_init has it
    // an SPI the stopped vCPU had acknowledged and not completed: nobody is left to EOI it
    for (u32 n = 0; n < g->cfg.spi_count - VGIC_INTID_SPI_BASE; n++)
        if (g->spi[n].active && g->spi[n].active_cpu == cpu) {
            g->spi[n].active = 0;
            g->spi[n].active_cpu = 0xff;
        }
}

static void vgic_sgi_fold_note(struct vgic *g, u32 cpu, u64 meta)
{
    struct vgic_sgi_rec *r = &g->sgi_fold[cpu][g->sgi_fold_n[cpu]++ % VGIC_SGI_RING];

    r->meta = meta;
    r->time = vgic_now(g);
}

u32 vgic_lr_fold(struct vgic *g, u32 cpu, const u64 lr[VGIC_NR_LR], u64 elrsr)
{
    u32 changed = 0;
    u32 n;

    for (n = 0; n < VGIC_NR_LR; n++) {
        u32 intid = (u32)lr[n]; // vINTID, LR[31:0]
        u64 state = (elrsr & BIT(n)) ? 0 : lr[n] & ICH_LR_STATE;
        struct vgic_irq_view before, after;

        struct vgic_spi_state *spi = intid >= VGIC_INTID_SPI_BASE && intid < g->cfg.spi_count ? &g->spi[intid - VGIC_INTID_SPI_BASE] : NULL;

        // held: the LR is this vCPU's whatever IROUTER says by now. Skipping an SPI that was moved away left it active for ever.
        if (!lr[n] || !vgic_irq_view_of(g, cpu, intid, &before, true))
            continue;
        if (spi && spi->target != cpu)
            g->diag.fold_foreign++;
        vgic_irq_set_active(g, cpu, intid, (state & ICH_LR_STATE_ACTIVE) != 0);
        if (!(state & ICH_LR_STATE_PENDING)) {
            u32 *word = &vgic_cpu(g, cpu)->loaded[intid / 32];
            u32 bit = 1U << (intid % 32);

            if (!(*word & bit)) {
                // loaded active only (or not at all): a latch raised since is not in any LR; it waits for the next fill
                if (intid < VGIC_NR_SGI && before.pending && cpu < VGIC_MAX_CPUS) {
                    g->sgi_kept[cpu]++;
                    vgic_sgi_fold_note(g, cpu, vgic_sgi_fold_meta(intid, state, false, true));
                }
            } else {
                if (intid < VGIC_NR_SGI && cpu < VGIC_MAX_CPUS)
                    vgic_sgi_fold_note(g, cpu, vgic_sgi_fold_meta(intid, state, true, before.pending));
                *word &= ~bit;
                if (intid < VGIC_NR_SGI && before.pending && cpu < VGIC_MAX_CPUS)
                    g->sgi_taken[cpu]++;
                if (spi)
                    spi->n_taken++;
                if (intid < VGIC_NR_SGI && (vgic_cpu(g, cpu)->sgi_repend & (1U << intid))) {
                    vgic_cpu(g, cpu)->sgi_repend &= ~(1U << intid); // sent again after the take: stays pending for the next fill
                } else if (spi && spi->repend) {
                    spi->repend = 0; // an edge after the take (or merged before it: then it fires twice): stays pending for the next fill
                    g->diag.kept++;
                } else {
                    vgic_irq_set_pending(g, cpu, intid, false); // acknowledged: the latches are consumed
                }
            }
        } else if (intid < VGIC_NR_SGI) {
            vgic_cpu(g, cpu)->sgi_repend &= ~(1U << intid); // never taken: the second send merged into the pending LR
        } else if (spi) {
            spi->repend = 0; // never taken: the second edge merged into the pending LR
        }
        vgic_irq_view_of(g, cpu, intid, &after, true);
        if (before.active != after.active || before.pending != after.pending)
            changed++;
    }
    return changed;
}

struct vgic_lr_cand {
    u32 intid;
    struct vgic_irq_view v;
    bool deliver; // loaded as pending
};

// Refill order: active before pending, then the lower priority value; the scan
// runs in INTID order, so equal candidates keep it.
static bool vgic_lr_before(const struct vgic_lr_cand *a, const struct vgic_lr_cand *b)
{
    if (a->v.active != b->v.active)
        return a->v.active;
    return a->v.prio < b->v.prio;
}

u32 vgic_lr_fill(struct vgic *g, u32 cpu, u64 lr[VGIC_NR_LR])
{
    struct vgic_lr_cand best[VGIC_NR_LR];
    u32 count = 0;
    u32 intid, n;

    if (cpu < g->cfg.num_cpus)
        memset(vgic_cpu(g, cpu)->loaded, 0, sizeof(vgic_cpu(g, cpu)->loaded));
    for (intid = 0; intid < g->cfg.spi_count; intid++) {
        struct vgic_lr_cand c = { .intid = intid };
        u32 k;

        if (!vgic_irq_view(g, cpu, intid, &c.v))
            continue;
        c.deliver = vgic_irq_deliverable(g, &c.v);
        if (!c.v.active && !c.deliver)
            continue;
        for (k = count; k > 0 && vgic_lr_before(&c, &best[k - 1]); k--)
            ;
        if (k == VGIC_NR_LR) {
            g->diag.lr_overflow++;
            continue; // capacity: stays pending in the model for a later refill
        }
        if (count < VGIC_NR_LR)
            count++;
        else
            g->diag.lr_overflow++; // the last one falls out
        memmove(&best[k + 1], &best[k], (count - 1 - k) * sizeof(best[0]));
        best[k] = c;
    }
    for (n = 0; n < VGIC_NR_LR; n++) {
        const struct vgic_lr_cand *c = &best[n];

        if (n >= count) {
            lr[n] = 0;
            continue;
        }
        if (c->intid < VGIC_NR_SGI && c->deliver && cpu < VGIC_MAX_CPUS)
            g->sgi_lr[cpu]++;
        if (c->deliver && cpu < g->cfg.num_cpus)
            vgic_cpu(g, cpu)->loaded[c->intid / 32] |= 1U << (c->intid % 32);
        if (c->intid >= VGIC_INTID_SPI_BASE && g->spi[c->intid - VGIC_INTID_SPI_BASE].target != cpu)
            g->diag.active_foreign++;
        lr[n] = (c->v.active ? ICH_LR_STATE_ACTIVE : 0) | (c->deliver ? ICH_LR_STATE_PENDING : 0) |
                ICH_LR_GROUP | (c->v.level ? ICH_LR_EOI : 0) | ((u64)c->v.prio << ICH_LR_PRIORITY_SHIFT) |
                c->intid;
    }
    return count;
}

void vgic_ich_enter_writes(const struct vgic_ich_shadow *s, struct vgic_ich_write w[VGIC_ICH_ENTER_WRITES])
{
    u32 n;

    w[VGIC_ICH_AP0R0] = (struct vgic_ich_write){ VGIC_ICH_AP0R0, s->ap0r0 };
    w[VGIC_ICH_AP1R0] = (struct vgic_ich_write){ VGIC_ICH_AP1R0, s->ap1r0 };
    for (n = 0; n < VGIC_NR_LR; n++)
        w[VGIC_ICH_LR0 + n] = (struct vgic_ich_write){ VGIC_ICH_LR0 + n, s->lr[n] };
    w[VGIC_ICH_VMCR] = (struct vgic_ich_write){ VGIC_ICH_VMCR, s->vmcr };
    w[VGIC_ICH_HCR] = (struct vgic_ich_write){ VGIC_ICH_HCR, s->hcr };
}

static bool vgic_lr_holds(const u64 lr[VGIC_NR_LR], u32 intid)
{
    u32 n;

    for (n = 0; n < VGIC_NR_LR; n++)
        if (lr[n] && (u32)lr[n] == intid)
            return true;
    return false;
}

u32 vgic_eoicount_fold(struct vgic *g, u32 cpu, const u64 lr[VGIC_NR_LR], u32 count)
{
    u32 done;

    for (done = 0; done < count; done++) {
        u32 best = VGIC_NO_PENDING, intid;
        u8 best_prio = 0;

        for (intid = 0; intid < g->cfg.spi_count; intid++) {
            struct vgic_irq_view v;

            if (!vgic_irq_view(g, cpu, intid, &v) || !v.active || vgic_lr_holds(lr, intid))
                continue;
            if (best == VGIC_NO_PENDING || v.prio < best_prio) {
                best = intid;
                best_prio = v.prio;
            }
        }
        if (best == VGIC_NO_PENDING) {
            g->diag.eoicount_miss += count - done;
            break;
        }
        vgic_irq_set_active(g, cpu, best, false);
    }
    return done;
}

struct vgic_maint_cnt vgic_maint_decode(u64 misr)
{
    return (struct vgic_maint_cnt){
        .eoi = !!(misr & ICH_MISR_EOI),
        .uie = !!(misr & ICH_MISR_U),
        .lrenpie = !!(misr & ICH_MISR_LRENP),
        .npie = !!(misr & ICH_MISR_NP),
    };
}

enum vgic_irq_kind vgic_irq_classify(bool ich_on, u64 misr, u64 entry_misr)
{
    if (!ich_on)
        return VGIC_IRQ_OTHER;
    if (entry_misr)
        return VGIC_IRQ_UNCLEARED;
    if (!misr)
        return VGIC_IRQ_OTHER;
    return (misr & ~(u64)VGIC_MAINT_CAUSES) ? VGIC_IRQ_MAINT_UNKNOWN : VGIC_IRQ_MAINT;
}

bool vgic_irq_streak(u32 *streak, enum vgic_irq_kind kind)
{
    *streak = kind == VGIC_IRQ_MAINT ? 0 : *streak + 1;
    return *streak >= VGIC_IRQ_STREAK_BOUND;
}

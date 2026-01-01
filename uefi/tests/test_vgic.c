// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host prototype test for the virtual GICv3 model (openboot/src/vgic.c).
// The mock backend records the AIC effects the real EL2 layer would produce
// and verifies the documented address arithmetic (MaskSet/MaskClr/ExtIntrCfg,
// die stride 0x4a00, IACK +0x40000 documented in uefi/notes/vgic.md).
//
// Architectural fixtures: total-INTID spi_count (1024 and the minimum 32),
// TYPER ITLinesNumber, GICD private word0 RAZ/WI vs SPI word1, bitmap and
// ICPENDR readback, IROUTER at 0x6100 (32/64-bit), CIDR/PIDR ID banks,
// RD frame CTLR/IIDR/TYPER/WAKER/PROPBASER/PENDBASER, real-MPIDR affinity
// and Last, full SGI1R decode, active-drop memmove compaction, and running
// priority idle/minimum semantics.

#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <vgic.h>

#define TEST_IRQS_PER_DIE 2048 // P hypothesis (CAP0[15:0]); conflict open
#define TEST_SPI_BASE     1024 // first AIC flat vector allocated to SPIs
#define TEST_NUM_CPUS     4

static const u32 cpu_vectors[TEST_NUM_CPUS] = { 69, 72, 75, 78 };
// Real-MPIDR shape (M5 Pro boot core reads 0x80040000, Aff2 = 4): Apple
// control bit 31 set, cluster in Aff2, cores distinguished by Aff0. The
// canonical repack must drop the control bits, never inventing Aff3.
static const u64 cpu_mpidrs[TEST_NUM_CPUS] = {
    0x80040000, 0x80040001, 0x80040002, 0x80040003
};

// Canonical 32-bit affinity repack (as the spec requires): Aff3 from MPIDR[39:32],
// Aff2:Aff1:Aff0 from MPIDR[23:0]. Control bits (e.g. Apple bit 31) never
// leak. Boot MPIDR 0x80040000 -> aff32 0x00040000, affinity 0x400, Aff0 0.
#define MPIDR_AFF32(m) ((((m) & 0xff00000000ULL) >> 8) | ((m) & 0x00ffffffULL))
#define MPIDR_AFF(m)  (MPIDR_AFF32(m) >> 8) // Aff3:Aff2:Aff1, 24 bits
#define MPIDR_AFF0(m) (MPIDR_AFF32(m) & 0xff)
#define ROUTER_VAL(m) ((u32)MPIDR_AFF32(m)) // architectural IROUTER value

enum {
    OP_GLOBAL_ENABLE,
    OP_MASK_SET,
    OP_MASK_CLEAR,
    OP_ROUTE,
    OP_SGI_RAISE
};

struct event {
    int op;
    u64 a; // address (mask/route ops) or target cpu (sgi)
    u32 b; // bit (mask ops) or vector/sgi (route/sgi)
};

static struct event events[256];
static int nevents;
static int cursor;

static u64 mask_word_addr(u64 base, u32 vector)
{
    u32 die = vector / TEST_IRQS_PER_DIE;
    u32 in_die = vector % TEST_IRQS_PER_DIE;
    return base + die * 0x4a00 + (in_die >> 5) * 4; // observation
}

static void mock_global_enable(void *ctx)
{
    (void)ctx;
    events[nevents++] = (struct event){ OP_GLOBAL_ENABLE, 0, 0 };
}
static void mock_mask_set(void *ctx, u32 vector)
{
    (void)ctx;
    events[nevents++] = (struct event){ OP_MASK_SET, mask_word_addr(0x280414400, vector),
                                      vector % 32 };
}
static void mock_mask_clear(void *ctx, u32 vector)
{
    (void)ctx;
    events[nevents++] = (struct event){ OP_MASK_CLEAR, mask_word_addr(0x280414600, vector),
                                      vector % 32 };
}
static void mock_route(void *ctx, u32 vector, u8 target)
{
    u32 die = vector / TEST_IRQS_PER_DIE;
    u32 in_die = vector % TEST_IRQS_PER_DIE;
    (void)ctx;
    events[nevents++] = (struct event){ OP_ROUTE, 0x280410000 + die * 0x4a00 + in_die * 4,
                                      target };
}
static void mock_sgi_raise(void *ctx, u32 target_cpu, u32 sgi)
{
    (void)ctx;
    events[nevents++] = (struct event){ OP_SGI_RAISE, target_cpu, sgi };
}

static const struct vgic_aic_backend backend = {
    .ctx = NULL,
    .global_enable = mock_global_enable,
    .mask_set = mock_mask_set,
    .mask_clear = mock_mask_clear,
    .route = mock_route,
    .sgi_raise = mock_sgi_raise,
};

static struct vgic g;

static u64 clock_now;
static u64 test_now(void *ctx)
{
    (void)ctx;
    return ++clock_now;
}

static struct event *next_event(int op)
{
    assert(cursor < nevents);
    assert(events[cursor].op == op);
    return &events[cursor++];
}

static void expect_mask(int op, u64 base, u32 vector, u32 bit)
{
    struct event *e = next_event(op);
    assert(e->a == mask_word_addr(base, vector));
    assert(e->b == bit);
}

static void events_reset(void)
{
    nevents = 0;
    cursor = 0;
}

static void events_consumed(void)
{
    assert(cursor == nevents);
}

static void boot_cpu(struct vgic *vg, u32 cpu)
{
    vgic_icc_pmr_write(vg, cpu, 0xff);
    vgic_icc_igrpen1_write(vg, cpu, true);
}

// IROUTER offset for INTID n: 0x6000 + 8n, SPIs only (0x6100 for INTID 32).
#define IROUTER_OFF(n) (VGIC_GICD_IROUTER_BASE + 8U * (n))
// Word-register offset of INTID n inside a GICD bitmap bank: INTID n lives in
// word n/32 (word 0 is the private RAZ/WI range, so INTID 32 is word 1).
#define BANK_WORD(base, n) ((base) + 4U * ((n) / 32))
#define BANK_BIT(n) (1U << ((n) % 32))

// List Register values as the hardware backend writes them: virtual only
// (no HW bit), Group 1, the priority byte and the INTID.
#define LR_VAL(state, intid, prio) \
    ((state) | ICH_LR_GROUP | ((u64)(prio) << ICH_LR_PRIORITY_SHIFT) | (u64)(intid))
#define LR_GUEST(lr, state) (((lr) & ~ICH_LR_STATE) | (state)) // what the guest made of an LR

// SPI `intid` enabled, routed to vCPU 0 and given `prio`, through the MMIO model.
static void hw_spi(struct vgic *vg, u32 intid, u8 prio)
{
    assert(vgic_gicd_write32(vg, BANK_WORD(VGIC_GICD_ISENABLER_BASE, intid), BANK_BIT(intid)));
    assert(vgic_gicd_write64(vg, IROUTER_OFF(intid), ROUTER_VAL(cpu_mpidrs[0])));
    assert(vgic_gicd_ipriority_write8(vg, VGIC_GICD_IPRIORITYR_BASE + intid, prio));
}

int main(void)
{
    struct vgic_config cfg = {
        .num_cpus = TEST_NUM_CPUS,
        .irqs_per_die = TEST_IRQS_PER_DIE,
        .spi_count = 1024,
        .spi_vector_base = TEST_SPI_BASE,
        .cpu_vectors = cpu_vectors,
        .cpu_mpidrs = cpu_mpidrs,
    };
    u32 i;

    assert(vgic_init(&g, &cfg, &backend) == true);

    // ---- Validation rejects bad configs, including missing MPIDRs. ----
    {
        struct vgic bad;
        struct vgic_config bad_cfg = cfg;
        bad_cfg.spi_count = 40; // not a multiple of 32
        assert(vgic_init(&bad, &bad_cfg, &backend) == false);
        bad_cfg = cfg;
        bad_cfg.irqs_per_die = 0;
        assert(vgic_init(&bad, &bad_cfg, &backend) == false);
        bad_cfg = cfg;
        bad_cfg.cpu_vectors = NULL;
        assert(vgic_init(&bad, &bad_cfg, &backend) == false);
        bad_cfg = cfg;
        bad_cfg.cpu_mpidrs = NULL;
        assert(vgic_init(&bad, &bad_cfg, &backend) == false);
    }

    // ---- TYPER.ITLinesNumber from the total INTID count. ----
    assert(vgic_gicd_read32(&g, VGIC_GICD_TYPER) == 1024 / 32 - 1);
    {
        struct vgic min_g;
        struct vgic_config min_cfg = cfg;
        min_cfg.num_cpus = 1;
        min_cfg.spi_count = 32; // minimum: zero SPIs
        min_cfg.cpu_vectors = cpu_vectors;
        min_cfg.cpu_mpidrs = cpu_mpidrs;
        assert(vgic_init(&min_g, &min_cfg, &backend) == true);
        assert(vgic_gicd_read32(&min_g, VGIC_GICD_TYPER) == 0);
        // No SPIs: word 1 of the bitmap banks and IROUTER 0x6100 are out of
        // range and fail closed; word 0 stays RAZ/WI.
        assert(vgic_gicd_read32(&min_g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32)) == 0);
        assert(vgic_gicd_write32(&min_g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32), 1) == false);
        assert(vgic_gicd_write32(&min_g, IROUTER_OFF(32), 0) == false);
        assert(vgic_gicd_read64(&min_g, IROUTER_OFF(32)) == 0);
        // ID banks and GICR frames are still present.
        assert(vgic_gicd_read32(&min_g, VGIC_GICD_PIDR0 + 8) == 0x3b);
        // The Windows walk (ntoskrnl RVA 0x4a9d78) extracts
        // TYPER[55:32] | (TYPER[63:56]<<24) = aff32<<32 exactly: Aff0 rides at
        // TYPER[39:32]. Boot cpu mpidr 0x80040000 -> aff32 0x40000.
        assert(vgic_gicr_read64(&min_g, 0, VGIC_GICR_TYPER) ==
               (((u64)MPIDR_AFF32(cpu_mpidrs[0]) << 32) | BIT(4)));
    }

    // ---- GICR TYPER affinity packing: aff32 << 32 (disassembly-pinned). ----
    // Boot 0x80040000 -> aff32 0x00040000 -> 0x0004000000000010 with Last;
    // a nonzero Aff0 (0x80040001 -> 0x00040001) -> 0x0004000100000010. The
    // consumer at ntoskrnl RVA 0x4a9d78 repacks TYPER[55:32]|(TYPER[63:56]<<24)
    // and compares against the CPU's own aff32.
    {
        struct vgic typer_g;
        struct vgic_config typer_cfg = cfg;
        static const u64 boot_mpidr[] = { 0x80040000 };
        static const u64 aff0_mpidr[] = { 0x80040001 };
        typer_cfg.num_cpus = 1;
        typer_cfg.cpu_mpidrs = boot_mpidr;
        assert(vgic_init(&typer_g, &typer_cfg, &backend));
        assert(vgic_gicr_read64(&typer_g, 0, VGIC_GICR_TYPER) == 0x4000000000010ULL);
        typer_cfg.cpu_mpidrs = aff0_mpidr;
        assert(vgic_init(&typer_g, &typer_cfg, &backend));
        assert(vgic_gicr_read64(&typer_g, 0, VGIC_GICR_TYPER) == 0x4000100000010ULL);
    }

    // ---- GICD_CTLR: Group-1 enable, DS/ARE reported, RWP reads clear. ----
    // DS (bit 6) and ARE (bit 4) always read 1 (single security state, ARE
    // always on); RWP (bit 31) reads 0. The Windows sequence writes
    // ARE|EnableGrp1 and polls RWP.
#define CTLR_FIXED (BIT(6) | BIT(4))
    events_reset();
    assert(vgic_gicd_read32(&g, VGIC_GICD_CTLR) == CTLR_FIXED);
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0x12) == true); // ARE | EnableGrp1
    assert(vgic_gicd_read32(&g, VGIC_GICD_CTLR) == (0x12 | CTLR_FIXED));
    next_event(OP_GLOBAL_ENABLE); // exactly one AIC global enable
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0x12) == true); // already on
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, BIT(31)) == true); // RWP: WI
    assert((vgic_gicd_read32(&g, VGIC_GICD_CTLR) & BIT(31)) == 0);
    assert(vgic_gicd_read32(&g, VGIC_GICD_CTLR) == CTLR_FIXED); // Grp0/RWP leave no bits
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0) == true); // off again
    assert(vgic_gicd_read32(&g, VGIC_GICD_CTLR) == CTLR_FIXED); // DS/ARE stay
    events_consumed();

    // ---- Private word0 is RAZ/WI; SPI 32 lives in word1. ----
    events_reset();
    assert(vgic_gicd_write32(&g, VGIC_GICD_IGROUPR_BASE, 0xffffffff) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IGROUPR_BASE) == 0);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ISENABLER_BASE, 0xffffffff) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_ISENABLER_BASE) == 0);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ICENABLER_BASE, 0xffffffff) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_ICENABLER_BASE) == 0);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ISPENDR_BASE, 0xffffffff) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_ISPENDR_BASE) == 0);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ICPENDR_BASE, 0xffffffff) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_ICPENDR_BASE) == 0);
    assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE, 0xffffffff) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IPRIORITYR_BASE) == 0);
    events_consumed(); // no AIC traffic, no aliased SPI state

    // INTID 32 -> word 1 (ISENABLER 0x104, bit 0) -> vector 1024, word 32, bit 0.
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32), 0x1) == true);
    expect_mask(OP_MASK_CLEAR, 0x280414600, 1024, 0);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32)) == 0x1);
    assert(vgic_gicd_read32(&g, VGIC_GICD_ISENABLER_BASE) == 0);
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_IGROUPR_BASE, 32), 0x1) == true);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_IGROUPR_BASE, 32)) == 0x1);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IGROUPR_BASE) == 0);
    // Unaligned word-register accesses do not alias a neighbor word.
    assert(vgic_gicd_read32(&g, VGIC_GICD_ISENABLER_BASE + 1) == 0);
    assert(vgic_gicd_write32(&g, VGIC_GICD_ISENABLER_BASE + 1, 0xffffffff) == false);
    events_consumed();

    // ---- Enable/disable translate to MaskClr/MaskSet with observation address math. ----
    events_reset();
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ICENABLER_BASE, 32), 0x1) == true);
    expect_mask(OP_MASK_SET, 0x280414400, 1024, 0);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32)) == 0);

    // ---- IROUTER at 0x6100, architectural affinity, 32/64-bit access. ----
    // Route INTID 32 to CPU 0 by its canonical affinity (control bits
    // stripped; the register never carries the MPIDR's RES1 bit 31).
    assert(vgic_gicd_write64(&g, IROUTER_OFF(32), ROUTER_VAL(cpu_mpidrs[0])) == true);
    {
        struct event *e = next_event(OP_ROUTE);
        assert(e->a == 0x280410000 + 1024 * 4);
        assert(e->b == 0);
    }
    assert(vgic_gicd_read64(&g, IROUTER_OFF(32)) == ROUTER_VAL(cpu_mpidrs[0]));
    assert(vgic_gicd_read32(&g, IROUTER_OFF(32)) == ROUTER_VAL(cpu_mpidrs[0]));
    assert(vgic_gicd_read32(&g, IROUTER_OFF(32) + 4) == 0); // high half RES0
    // 32-bit write of the low half routes the same way.
    assert(vgic_gicd_write32(&g, IROUTER_OFF(32), ROUTER_VAL(cpu_mpidrs[1])) == true);
    {
        struct event *e = next_event(OP_ROUTE);
        assert(e->b == 1);
    }
    assert(vgic_gicd_read32(&g, IROUTER_OFF(32)) == ROUTER_VAL(cpu_mpidrs[1]));
    // 32-bit write of the high half is RES0: accepted, no effect, no event.
    assert(vgic_gicd_write32(&g, IROUTER_OFF(32) + 4, 0xdeadbeef) == true);
    assert(vgic_gicd_read32(&g, IROUTER_OFF(32)) == ROUTER_VAL(cpu_mpidrs[1]));
    // IROUTER for INTIDs 0..31 is reserved: RAZ/WI.
    assert(vgic_gicd_write32(&g, VGIC_GICD_IROUTER_BASE, 0x5) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IROUTER_BASE) == 0);
    assert(vgic_gicd_read64(&g, VGIC_GICD_IROUTER_BASE) == 0);
    // Bit31 is IRM, not an affinity bit: 1-of-N routes to the lowest vCPU, and
    // an affinity (no IRM) that no vCPU carries targets nothing.
    assert(vgic_gicd_write64(&g, IROUTER_OFF(32), 0x80049900) == true);
    {
        struct event *e = next_event(OP_ROUTE);
        assert(e->b == 0); // IRM: vCPU 0, not an unmatched "affinity" 0x80049900
    }
    assert(vgic_gicd_read64(&g, IROUTER_OFF(32)) == 0x80049900);
    assert(vgic_gicd_write64(&g, IROUTER_OFF(32), 0x00049900) == true);
    events_consumed(); // no route event: affinity unmatched
    assert(vgic_gicd_read64(&g, IROUTER_OFF(32)) == 0x00049900);
    // Unaligned and out-of-range IROUTER accesses fail closed.
    assert(vgic_gicd_write64(&g, IROUTER_OFF(32) + 4, 1) == false);
    assert(vgic_gicd_read64(&g, IROUTER_OFF(32) + 4) == 0);
    assert(vgic_gicd_write64(&g, IROUTER_OFF(1024), 0) == false);

    // ---- Pending readback and ICPENDR. ----
    events_reset();
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32), 0x1) == true);
    next_event(OP_MASK_CLEAR); // re-enable INTID 32
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ICENABLER_BASE, 32), 0x1) == true);
    next_event(OP_MASK_SET);   // keep it disabled for the raw pending checks
    // Software pending: ISPENDR and ICPENDR both read the pending status.
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 32), 0x1) == true);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 32)) == 0x1);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 32)) == 0x1);
    // ICPENDR write clears the software pending bit (no line: stays clear).
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 32), 0x1) == true);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 32)) == 0);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 32)) == 0);
    // Level line alone sets the pending status on both registers...
    vgic_spi_set_line(&g, 32, true);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 32)) == 0x1);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 32)) == 0x1);
    // ...and ICPENDR cannot clear a level pending (documented).
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 32), 0x1) == true);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 32)) == 0x1);
    vgic_spi_set_line(&g, 32, false);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 32)) == 0);
    events_consumed();

    // ---- Priority write/readback. ----
    events_reset();
    assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 32, 0x2010) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IPRIORITYR_BASE + 32) == 0x2010);
    // Private INTID bytes are RAZ/WI.
    assert(vgic_gicd_read32(&g, VGIC_GICD_IPRIORITYR_BASE + 28) == 0);
    // Beyond spi_count: RAZ, write ignored but in-range words still work.
    assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 1024, 0xffffffff) == false);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IPRIORITYR_BASE + 1024) == 0);

    // ---- Byte accesses to GICD IPRIORITYR (the finish blocker was a
    // 1-byte write here): aligned-word extract on read, RMW of one byte on write. ----
    assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 32, 0xaabbccdd) == true);
    /* byte 0 (low) and byte 3 (high) of the aligned word */
    assert(vgic_gicd_ipriority_read8(&g, VGIC_GICD_IPRIORITYR_BASE + 32) == 0xdd);
    assert(vgic_gicd_ipriority_read8(&g, VGIC_GICD_IPRIORITYR_BASE + 35) == 0xaa);
    /* RMW only the addressed byte: byte 0 then byte 3 */
    assert(vgic_gicd_ipriority_write8(&g, VGIC_GICD_IPRIORITYR_BASE + 32, 0x11) == true);
    assert(vgic_gicd_ipriority_write8(&g, VGIC_GICD_IPRIORITYR_BASE + 35, 0x99) == true);
    assert(vgic_gicd_read32(&g, VGIC_GICD_IPRIORITYR_BASE + 32) == 0x99bbcc11);
    /* the neighbouring bytes came along for neither ride */
    assert(vgic_gicd_ipriority_read8(&g, VGIC_GICD_IPRIORITYR_BASE + 33) == 0xcc);
    assert(vgic_gicd_ipriority_read8(&g, VGIC_GICD_IPRIORITYR_BASE + 34) == 0xbb);
    /* word 0 (private INTIDs) stays RAZ through the byte view too; out of range fails closed */
    assert(vgic_gicd_ipriority_read8(&g, VGIC_GICD_IPRIORITYR_BASE) == 0);
    assert(vgic_gicd_ipriority_write8(&g, VGIC_GICD_IPRIORITYR_BASE, 0xff) == true); /* RAZ/WI: accepted, no-op */
    assert(vgic_gicd_ipriority_write8(&g, VGIC_GICD_IPRIORITYR_BASE + 1024, 0xff) == false);
    assert(vgic_gicd_ipriority_read8(&g, VGIC_GICD_IPRIORITYR_BASE + 1024) == 0);
    /* restore the INTID 32/33 priorities the delivery section below expects */
    assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 32, 0x2010) == true);
    events_consumed();

    // ---- GICD ID banks (QEMU gicv3_idreg layout; the first Windows read is a
    // 32-bit load at GICD+0xFFE8 = PIDR2). ----
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR4) == 0x44);
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR4 + 4) == 0);  // PIDR5
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR4 + 8) == 0);  // PIDR6
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR4 + 12) == 0); // PIDR7
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR0) == 0x92);
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR0 + 4) == 0xb4);
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR0 + 8) == 0x3b); // PIDR2: GICv3, JEP106
    assert(vgic_gicd_read32(&g, VGIC_GICD_PIDR0 + 12) == 0);
    assert(vgic_gicd_read32(&g, VGIC_GICD_CIDR0) == 0x0d);
    assert(vgic_gicd_read32(&g, VGIC_GICD_CIDR0 + 4) == 0xf0);
    assert(vgic_gicd_read32(&g, VGIC_GICD_CIDR0 + 8) == 0x05);
    assert(vgic_gicd_read32(&g, VGIC_GICD_CIDR0 + 12) == 0xb1);
    assert(vgic_gicd_write32(&g, VGIC_GICD_PIDR0 + 8, 0) == false); // RO
    assert(vgic_gicd_read32(&g, 0xFEC) == 0); // gap below the bank (0xFEC < 0xFFD0)
    // GICR RD and SGI frames share the layout; only PIDR0 differs (0x93).
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_PIDR4) == 0x44);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_PIDR0) == 0x93);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_PIDR0 + 8) == 0x3b);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_CIDR0 + 12) == 0xb1);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_PIDR0) == 0x93);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_PIDR0 + 8) == 0x3b);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_CIDR0) == 0x0d);

    // ---- GICR RD frame: IIDR, TYPER affinity (aff32<<32)/Last, WAKER, PROPBASER. ----
    for (i = 0; i < TEST_NUM_CPUS; i++) {
        u64 typer = ((u64)MPIDR_AFF32(cpu_mpidrs[i]) << 32) |
                    (i == TEST_NUM_CPUS - 1 ? BIT(4) : 0);
        assert(vgic_gicr_read32(&g, i, VGIC_GICR_IIDR) == 0x0100043b);
        assert(vgic_gicr_read64(&g, i, VGIC_GICR_TYPER) == typer);
        assert(vgic_gicr_read32(&g, i, VGIC_GICR_TYPER) == (u32)typer);
        assert(vgic_gicr_read32(&g, i, VGIC_GICR_TYPER + 4) == (u32)(typer >> 32));
        // Aff0 rides at TYPER bits 39:32: word+4 byte 0 is the core index.
        assert((vgic_gicr_read32(&g, i, VGIC_GICR_TYPER + 4) & 0xff) == MPIDR_AFF0(cpu_mpidrs[i]));
        assert(vgic_gicr_read32(&g, i, VGIC_GICR_WAKER) == 0); // read-as-awake
        assert(vgic_gicr_write32(&g, i, VGIC_GICR_WAKER, BIT(2)) == true);
        assert(vgic_gicr_read32(&g, i, VGIC_GICR_WAKER) == 0);
        assert(vgic_gicr_read32(&g, i, VGIC_GICR_RD_CTLR) == 0);
        assert(vgic_gicr_write32(&g, i, VGIC_GICR_RD_CTLR, 1) == true);
    }
    {
        u64 pb = 0x123456789abcdef0ULL;
        u64 eb = 0x0fedcba987654321ULL;
        assert(vgic_gicr_write64(&g, 1, VGIC_GICR_PROPBASER, pb) == true);
        assert(vgic_gicr_read64(&g, 1, VGIC_GICR_PROPBASER) == pb);
        assert(vgic_gicr_write64(&g, 1, VGIC_GICR_PENDBASER, eb) == true);
        assert(vgic_gicr_read64(&g, 1, VGIC_GICR_PENDBASER) == eb);
        assert(vgic_gicr_write64(&g, 1, 0x68, 0) == false);
        assert(vgic_gicr_read64(&g, 1, 0x68) == 0);
        // 32-bit forms are not implemented for the 64-bit registers.
        assert(vgic_gicr_write32(&g, 1, VGIC_GICR_PROPBASER, 0) == false);
        assert(vgic_gicr_read32(&g, 1, VGIC_GICR_PROPBASER) == 0);
    }
    // GICR ID banks in both frames (PIDR0 0x93, the rest shared with GICD).
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_PIDR0) == 0x93);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_PIDR0 + 8) == 0x3b);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_CIDR0 + 12) == 0xb1);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_PIDR0) == 0x93);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_PIDR0 + 4) == 0xb4);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_PIDR0 + 8) == 0x3b);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_CIDR0) == 0x0d);
    assert(vgic_gicr_read32(&g, 0, VGIC_GICR_SGI_CIDR0 + 8) == 0x05);
    // Bounds: cpu index, frame gaps and beyond the SGI frame fail closed.
    assert(vgic_gicr_read32(&g, TEST_NUM_CPUS, VGIC_GICR_CTLR) == 0);
    assert(vgic_gicr_write32(&g, TEST_NUM_CPUS, VGIC_GICR_CTLR, 0) == false);
    assert(vgic_gicr_read64(&g, TEST_NUM_CPUS, VGIC_GICR_TYPER) == 0);
    assert(vgic_gicr_read32(&g, 0, 0x80) == 0); // RD frame gap
    assert(vgic_gicr_write32(&g, 0, 0x80, 0) == false);
    assert(vgic_gicr_read32(&g, 0, 0x20000) == 0);
    assert(vgic_gicr_write32(&g, 0, 0x20000, 0) == false);

    // ---- GICR SGI frame: enable/pending readback and PPI delivery. ----
    events_reset();
    boot_cpu(&g, 0);
    boot_cpu(&g, 1);
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0x2) == true); // EnableGrp1
    next_event(OP_GLOBAL_ENABLE);
    // SGI-range bits (15:0) of the word registers are RAZ/WI.
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_ISENABLER0, 0xffff) == true);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ISENABLER0) == 0);
    // IGROUPR0/ISENABLER0/ICENABLER0 carry the PPI state in bits 31:16.
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_IGROUPR0, 1U << 19) == true);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_IGROUPR0) == 1U << 19);
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_ISENABLER0, 1U << 19) == true);
    expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[1], cpu_vectors[1] % 32);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ISENABLER0) == 1U << 19);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ICENABLER0) == 1U << 19);
    // PPI line alone reads pending on ISPENDR0 and ICPENDR0.
    vgic_ppi_set_line(&g, 1, 3, true);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ISPENDR0) == 1U << 19);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ICPENDR0) == 1U << 19);
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_ICPENDR0, 1U << 19) == true);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ICPENDR0) == 1U << 19); // line unaffected
    assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID);
    assert(vgic_icc_iar1(&g, 1) == 19);
    // Acknowledged+line still reads pending (active-and-pending).
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_ISPENDR0) == 1U << 19);
    vgic_icc_eoir1(&g, 1, 19);
    expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[1], cpu_vectors[1] % 32);
    assert(vgic_icc_iar1(&g, 1) == 19); // level re-pends
    vgic_icc_eoir1(&g, 1, 19);
    expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[1], cpu_vectors[1] % 32);
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_ICENABLER0, 1U << 19) == true);
    expect_mask(OP_MASK_SET, 0x280414400, cpu_vectors[1], cpu_vectors[1] % 32);
    vgic_ppi_set_line(&g, 1, 3, false);
    // GICR priority write/readback and unimplemented offset behaviour.
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_IPRIORITYR0 + 16, 0xa0) == true);
    assert((vgic_gicr_read32(&g, 1, VGIC_GICR_IPRIORITYR0 + 16) & 0xff) == 0xa0);

    // Byte accesses to the GICR SGI-frame IPRIORITYR: bytes 0..3 are SGI 0..3,
    // bytes 16..19 are PPI 0..3 (the blocker wrote byte 0 = SGI 0).
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_IPRIORITYR0 + 16, 0xaabbccdd) == true);
    assert(vgic_gicr_ipriority_read8(&g, 1, VGIC_GICR_IPRIORITYR0 + 16) == 0xdd);
    assert(vgic_gicr_ipriority_read8(&g, 1, VGIC_GICR_IPRIORITYR0 + 19) == 0xaa);
    assert(vgic_gicr_ipriority_write8(&g, 1, VGIC_GICR_IPRIORITYR0 + 16, 0x11) == true);
    assert(vgic_gicr_ipriority_write8(&g, 1, VGIC_GICR_IPRIORITYR0 + 19, 0x99) == true);
    assert(vgic_gicr_read32(&g, 1, VGIC_GICR_IPRIORITYR0 + 16) == 0x99bbcc11);
    /* SGI byte 0 and PPI byte 0 both reachable; outside the 32-byte range fails closed */
    assert(vgic_gicr_ipriority_write8(&g, 1, VGIC_GICR_IPRIORITYR0, 0x55) == true);
    assert(vgic_gicr_ipriority_read8(&g, 1, VGIC_GICR_IPRIORITYR0) == 0x55);
    assert(vgic_gicr_ipriority_write8(&g, 1, VGIC_GICR_IPRIORITYR0 + 32, 0xff) == false);
    assert(vgic_gicr_ipriority_read8(&g, 1, VGIC_GICR_IPRIORITYR0 + 32) == 0);
    /* restore cpu 1's state for the delivery/RPR section below */
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_IPRIORITYR0, 0) == true);
    assert(vgic_gicr_write32(&g, 1, VGIC_GICR_IPRIORITYR0 + 16, 0xa0) == true);
    assert(vgic_gicr_write32(&g, 1, 0x1dead, 0) == false);
    assert(vgic_gicr_read32(&g, 1, 0x1dead) == 0);
    assert(vgic_gicd_write32(&g, 0x1dead, 0) == false);
    assert(vgic_gicd_read32(&g, 0x1dead) == 0);
    events_consumed();

    // ---- SPI delivery, routing, priority ordering and PMR masking. ----
    events_reset();
    // INTID 32: prio 0x10, INTID 33: prio 0x20, both routed to CPU 1.
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 32), 0x3) == true);
    next_event(OP_MASK_CLEAR); // INTID 32 re-enable
    next_event(OP_MASK_CLEAR); // INTID 33 first enable
    assert(vgic_gicd_write64(&g, IROUTER_OFF(32), ROUTER_VAL(cpu_mpidrs[1])) == true);
    next_event(OP_ROUTE);
    assert(vgic_gicd_write64(&g, IROUTER_OFF(33), ROUTER_VAL(cpu_mpidrs[1])) == true);
    next_event(OP_ROUTE);
    vgic_spi_set_line(&g, 32, true);
    vgic_spi_set_line(&g, 33, true);
    assert(vgic_icc_iar1(&g, 1) == 32);
    assert(vgic_icc_hppir1(&g, 1) == 33);
    assert(vgic_icc_rpr(&g, 1) == 0x10);
    vgic_icc_eoir1(&g, 1, 32);
    next_event(OP_MASK_CLEAR);
    vgic_spi_set_line(&g, 32, false);
    assert(vgic_icc_iar1(&g, 1) == 33);
    assert(vgic_icc_rpr(&g, 1) == 0x20);
    vgic_icc_eoir1(&g, 1, 33);
    next_event(OP_MASK_CLEAR);
    // PMR 0x18 blocks prio 0x20 but allows 0x10.
    vgic_icc_pmr_write(&g, 1, 0x18);
    vgic_spi_set_line(&g, 32, true);
    vgic_spi_set_line(&g, 33, true);
    assert(vgic_icc_hppir1(&g, 1) == 32);
    assert(vgic_icc_iar1(&g, 1) == 32);
    vgic_icc_eoir1(&g, 1, 32);
    next_event(OP_MASK_CLEAR);
    vgic_spi_set_line(&g, 32, false);
    assert(vgic_icc_iar1(&g, 1) == VGIC_SPURIOUS_INTID); // 33 masked by PMR
    vgic_spi_set_line(&g, 32, false);
    vgic_spi_set_line(&g, 33, false);
    vgic_icc_pmr_write(&g, 1, 0xff);

    // Software pending (ISPENDR) without a device line: ack clears it.
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 40), BANK_BIT(40)) == true);
    next_event(OP_MASK_CLEAR);
    assert(vgic_gicd_write64(&g, IROUTER_OFF(40), ROUTER_VAL(cpu_mpidrs[1])) == true);
    next_event(OP_ROUTE);
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 40), BANK_BIT(40)) == true);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 40)) == BANK_BIT(40));
    assert(vgic_icc_iar1(&g, 1) == 40);
    vgic_icc_eoir1(&g, 1, 40);
    next_event(OP_MASK_CLEAR);
    assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ICPENDR_BASE, 40)) == 0);

    // Disabled SPI with an asserted line stays spurious.
    assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ICENABLER_BASE, 33), BANK_BIT(33)) == true);
    next_event(OP_MASK_SET);
    vgic_spi_set_line(&g, 33, true);
    assert(vgic_icc_iar1(&g, 1) == VGIC_SPURIOUS_INTID);
    vgic_spi_set_line(&g, 33, false);

    // GICD disable masks delivery; re-enable re-asserts the AIC global line.
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0) == true);
    vgic_spi_set_line(&g, 32, true);
    assert(vgic_icc_iar1(&g, 1) == VGIC_SPURIOUS_INTID);
    vgic_spi_set_line(&g, 32, false);
    assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0x2) == true);
    next_event(OP_GLOBAL_ENABLE); // 0->1 transition re-emits the idempotent |= 1
    events_consumed();

    // ---- SGI between CPUs: full architectural SGI1R decode. ----
    // The canonical repack keeps the MPIDR control bits out of the
    // affinity, so real-MPIDR vCPUs are reachable by Aff2/Aff1 + Aff0 list.
    events_reset();
    {
        // IRM=1 signals every vCPU except the sender (KVM/ARM semantics).
        boot_cpu(&g, 2);
        boot_cpu(&g, 3);
        assert(vgic_icc_sgi1r_write(&g, 0, (1ULL << 40) | (5ULL << 24)) == 0);
        for (i = 1; i < TEST_NUM_CPUS; i++) {
            struct event *e = next_event(OP_SGI_RAISE);
            assert(e->a == i && e->b == 5);
            assert(vgic_icc_iar1(&g, i) == 5);
            vgic_icc_eoir1(&g, i, 5); // no AIC effect
        }
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID); // the sender is excluded
        // TargetList Aff0 bits {1,2}, Aff1=0, Aff2=4, SGI 3.
        assert(vgic_icc_sgi1r_write(&g, 0, (3ULL << 24) | 0x6 | ((u64)4 << 32)) == 0);
        {
            struct event *e = next_event(OP_SGI_RAISE);
            assert(e->a == 1 && e->b == 3);
            e = next_event(OP_SGI_RAISE);
            assert(e->a == 2 && e->b == 3);
            assert(vgic_icc_iar1(&g, 1) == 3);
            assert(vgic_icc_iar1(&g, 2) == 3);
            vgic_icc_eoir1(&g, 1, 3);
            vgic_icc_eoir1(&g, 2, 3);
        }
        // Aff2 mismatch reaches nobody: the named PEs are no vCPU.
        assert(vgic_icc_sgi1r_write(&g, 0, (3ULL << 24) | 0x6 | ((u64)5 << 32)) == VGIC_SGI_UNMATCHED);
        // Aff3 is rejected on T6050 (ICH_VTR.A3V=0) even when Aff2/Aff1 and
        // the target list all match.
        assert(vgic_icc_sgi1r_write(&g, 0, (3ULL << 24) | 0x6 | ((u64)4 << 32) | ((u64)1 << 48)) ==
               VGIC_SGI_UNMATCHED);
        // The INTID field is bits 27:24; bit 28 is RES0 and must not leak
        // into the INTID: this write decodes as SGI 0 to Aff0 bit 0, the
        // sender itself.
        assert(vgic_icc_sgi1r_write(&g, 0, (16ULL << 24) | 0x1 | ((u64)4 << 32)) == VGIC_SGI_SELF);
        assert(vgic_icc_iar1(&g, 0) == 0);
        vgic_icc_eoir1(&g, 0, 0);
        // Self-target via Aff0 bit 0: pending on the sender, no doorbell (spec 6.4).
        assert(vgic_icc_sgi1r_write(&g, 0, (7ULL << 24) | 0x1 | ((u64)4 << 32)) == VGIC_SGI_SELF);
        assert(vgic_icc_iar1(&g, 0) == 7);
        vgic_icc_eoir1(&g, 0, 7);
        events_consumed();
    }

    // ---- Active-stack compaction (memmove) and running priority. ----
    events_reset();
    {
        // Three actives above the 255 INTID boundary: INTIDs 300, 301, 600
        // with priorities 0x10, 0x20, 0x30 on CPU 0.
        const u32 ids[3] = { 300, 301, 600 };
        assert(vgic_icc_rpr(&g, 0) == 0xff); // idle
        assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 300),
                                 BANK_BIT(300) | BANK_BIT(301)) == true);
        next_event(OP_MASK_CLEAR);
        next_event(OP_MASK_CLEAR);
        assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 600), BANK_BIT(600)) == true);
        next_event(OP_MASK_CLEAR);
        assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 300, 0x00002010) == true);
        assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 600, 0x30) == true);
        for (i = 0; i < 3; i++) {
            assert(vgic_gicd_write64(&g, IROUTER_OFF(ids[i]), ROUTER_VAL(cpu_mpidrs[0])) == true);
            next_event(OP_ROUTE);
            vgic_spi_set_line(&g, ids[i], true);
        }
        // Priority word at INTID 300 sets 300=0x10, 301=0x20; 600=0x30.
        assert(vgic_gicd_read32(&g, VGIC_GICD_IPRIORITYR_BASE + 300) == 0x00002010);
        assert(vgic_icc_iar1(&g, 0) == 300);
        assert(vgic_icc_iar1(&g, 0) == 301);
        assert(vgic_icc_iar1(&g, 0) == 600);
        assert(vgic_icc_rpr(&g, 0) == 0x10); // minimum of the actives
        vgic_icc_eoir1(&g, 0, 301);          // middle drop compacts the stack
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + (301 - 32), (1024 + (301 - 32)) % 32);
        assert(vgic_icc_rpr(&g, 0) == 0x10);
        vgic_icc_eoir1(&g, 0, 600);          // last element must still match
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + (600 - 32), (1024 + (600 - 32)) % 32);
        assert(vgic_icc_rpr(&g, 0) == 0x10); // 600 fully retired
        vgic_icc_eoir1(&g, 0, 300);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + (300 - 32), (1024 + (300 - 32)) % 32);
        assert(vgic_icc_rpr(&g, 0) == 0xff); // idle again
        // 600's level line re-pends after its EOI (300/301 lines are off).
        vgic_spi_set_line(&g, 300, false);
        vgic_spi_set_line(&g, 301, false);
        assert(vgic_icc_iar1(&g, 0) == 600);
        assert(vgic_icc_rpr(&g, 0) == 0x30);
        vgic_icc_eoir1(&g, 0, 600);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + (600 - 32), (1024 + (600 - 32)) % 32);
        vgic_spi_set_line(&g, 600, false);
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID);
        events_consumed();
    }

    // ---- INTID 1023 is a real SPI when spi_count=1024: EOIR must accept it. ----
    events_reset();
    {
        assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 1023), BANK_BIT(1023)) == true);
        next_event(OP_MASK_CLEAR);
        assert(vgic_gicd_write64(&g, IROUTER_OFF(1023), ROUTER_VAL(cpu_mpidrs[0])) == true);
        next_event(OP_ROUTE);
        // Priority word at INTID 1020 sets 1023 = 0x70 (top byte).
        assert(vgic_gicd_write32(&g, VGIC_GICD_IPRIORITYR_BASE + 1020, 0x70000000) == true);
        vgic_spi_set_line(&g, 1023, true);
        assert(vgic_icc_iar1(&g, 0) == 1023);
        assert(vgic_icc_rpr(&g, 0) == 0x70);
        vgic_icc_eoir1(&g, 0, 1023); // the spurious boundary INTID is valid here
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + (1023 - 32), (1024 + (1023 - 32)) % 32);
        assert(vgic_icc_rpr(&g, 0) == 0xff);
        vgic_spi_set_line(&g, 1023, false);
        // EOIR of 1023 with nothing active is a no-op with no AIC effect.
        vgic_icc_eoir1(&g, 0, 1023);
        events_consumed();
    }

    // ---- ICFGR trigger configuration: GICD words, GICR SGI/PPI frames, readback. ----
    events_reset();
    {
        u32 w2 = VGIC_GICD_ICFGR_BASE + 0x8; // word 2: INTIDs 32..47

        assert(vgic_gicd_read32(&g, w2) == 0); // reset: level
        // Private words 0/1 (INTIDs 0..31) are RAZ/WI.
        assert(vgic_gicd_write32(&g, VGIC_GICD_ICFGR_BASE, 0xffffffff) == true);
        assert(vgic_gicd_read32(&g, VGIC_GICD_ICFGR_BASE) == 0);
        // INTID 32 -> word 2 bit 1, INTID 47 -> word 2 bit 31; even (RES0) bits drop.
        assert(vgic_gicd_write32(&g, w2, 0x80000003) == true);
        assert(vgic_gicd_read32(&g, w2) == 0x80000002);
        // spi_count = 1024: words cover 0xC00..0xCFF, then fail closed; 64-bit forms reject.
        assert(vgic_gicd_write32(&g, VGIC_GICD_ICFGR_BASE + 0x100, 0) == false);
        assert(vgic_gicd_read64(&g, VGIC_GICD_ICFGR_BASE) == 0);
        assert(vgic_gicd_write64(&g, VGIC_GICD_ICFGR_BASE, 0) == false);
        // GICR: SGIs are fixed edge by architecture — ICFGR0 reads 0xAAAAAAAA
        // and writes are ignored; PPIs reset level (0) and store polarity.
        assert(vgic_gicr_read32(&g, 0, VGIC_GICR_ICFGR0) == 0xaaaaaaaa);
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ICFGR0, 0) == true); // WI
        assert(vgic_gicr_read32(&g, 0, VGIC_GICR_ICFGR0) == 0xaaaaaaaa);
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ICFGR1, 1 << 19) == true); // PPI 9 edge
        assert(vgic_gicr_read32(&g, 0, VGIC_GICR_ICFGR1) == 1 << 19);
        events_consumed();
    }

    // ---- PPI line semantics: level follows the line (the PPI27/30 default), edge latches. ----
    events_reset();
    {
        // GICD is still enabled by the disable/re-enable section above; PPI 9 (INTID 25) on cpu 0.
        assert(vgic_gicd_write32(&g, VGIC_GICD_CTLR, 0x2) == true); // already on: no AIC traffic
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ISENABLER0, 1U << (VGIC_NR_SGI + 9)) == true);
        expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[0], cpu_vectors[0] % 32);
        boot_cpu(&g, 0);

        // Level by default: pending follows the line and re-pends after EOI while asserted.
        vgic_ppi_set_line(&g, 0, 9, true);
        assert(vgic_icc_iar1(&g, 0) == VGIC_NR_SGI + 9);
        vgic_icc_eoir1(&g, 0, VGIC_NR_SGI + 9);
        expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[0], cpu_vectors[0] % 32);
        assert(vgic_icc_iar1(&g, 0) == VGIC_NR_SGI + 9); // still asserted: level re-pends
        vgic_icc_eoir1(&g, 0, VGIC_NR_SGI + 9);
        expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[0], cpu_vectors[0] % 32);
        vgic_ppi_set_line(&g, 0, 9, false);
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID);

        // Edge-triggered: a pulse latches until the ack; ICPENDR clears the latch.
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ICFGR1, 1 << 19) == true);
        vgic_ppi_set_line(&g, 0, 9, true);
        vgic_ppi_set_line(&g, 0, 9, false);
        assert(vgic_icc_iar1(&g, 0) == VGIC_NR_SGI + 9); // latched by the rising edge
        vgic_icc_eoir1(&g, 0, VGIC_NR_SGI + 9);
        expect_mask(OP_MASK_CLEAR, 0x280414600, cpu_vectors[0], cpu_vectors[0] % 32);
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID); // line low: no re-pend
        vgic_ppi_set_line(&g, 0, 9, true);
        vgic_ppi_set_line(&g, 0, 9, false);
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ICPENDR0, 1U << (VGIC_NR_SGI + 9)) == true);
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID);
        events_consumed();
    }

    // ---- SPI edge-triggered: a pulse latches pending until IAR; level re-pends after EOI. ----
    events_reset();
    {
        // SPI 33: enabled, routed to cpu 0, edge-triggered (word 2, bit 2*1+1).
        assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 33), BANK_BIT(33)) == true);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 1, (1024 + 1) % 32);
        assert(vgic_gicd_write64(&g, IROUTER_OFF(33), ROUTER_VAL(cpu_mpidrs[0])) == true);
        next_event(OP_ROUTE);
        assert(vgic_gicd_write32(&g, VGIC_GICD_ICFGR_BASE + 0x8, 1 << 3) == true);

        vgic_spi_set_line(&g, 33, true);
        vgic_spi_set_line(&g, 33, false);
        assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISPENDR_BASE, 33)) & BANK_BIT(33));
        assert(vgic_icc_iar1(&g, 0) == 33); // latched by the edge, the line already low
        vgic_icc_eoir1(&g, 0, 33);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 1, (1024 + 1) % 32);
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID); // no re-pend: the line is low

        // Back to level: pending follows the line and re-pends while asserted.
        assert(vgic_gicd_write32(&g, VGIC_GICD_ICFGR_BASE + 0x8, 0) == true);
        vgic_spi_set_line(&g, 33, true);
        assert(vgic_icc_iar1(&g, 0) == 33);
        vgic_icc_eoir1(&g, 0, 33);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 1, (1024 + 1) % 32);
        assert(vgic_icc_iar1(&g, 0) == 33);
        vgic_icc_eoir1(&g, 0, 33);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 1, (1024 + 1) % 32);
        vgic_spi_set_line(&g, 33, false);
        assert(vgic_icc_iar1(&g, 0) == VGIC_SPURIOUS_INTID);
        events_consumed();
    }

    // ---- IROUTER IRM (bit31) is 1-of-N, never an affinity bit: raw bit31 routes
    // to the lowest vCPU and must not fall through aff32 matching to 0xff. ----
    events_reset();
    {
        // SPI 40 was enabled and routed to cpu 1 by the software-pending section;
        // raw bit31 alone (no affinity field) re-routes it 1-of-N.
        assert(vgic_gicd_write64(&g, IROUTER_OFF(40), BIT(31)) == true);
        {
            struct event *e = next_event(OP_ROUTE);
            assert(e->b == 0); // 1-of-N: vCPU 0, not an unmatched "affinity" 0x80000000
        }
        assert(vgic_gicd_read64(&g, IROUTER_OFF(40)) == BIT(31)); // stored as written
        vgic_spi_set_line(&g, 40, true);
        assert(vgic_icc_iar1(&g, 0) == 40); // delivered to vCPU 0
        vgic_icc_eoir1(&g, 0, 40);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 8, (1024 + 8) % 32);
        vgic_spi_set_line(&g, 40, false);
        events_consumed();
    }

    // ---- GICD ISACTIVER readback / ICACTIVER clear, alongside the active state. ----
    events_reset();
    {
        // SPI 41: enabled, routed to cpu 0. Word 0 (private INTIDs) is RAZ/WI like
        // the other banks; ISACTIVER is read-only, ICACTIVER write-only (RAZ on read).
        assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 41), BANK_BIT(41)) == true);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 9, (1024 + 9) % 32);
        assert(vgic_gicd_write64(&g, IROUTER_OFF(41), ROUTER_VAL(cpu_mpidrs[0])) == true);
        next_event(OP_ROUTE);
        assert(vgic_gicd_write32(&g, VGIC_GICD_ISACTIVER_BASE, 0xffffffff) == false);
        assert(vgic_gicd_read32(&g, VGIC_GICD_ISACTIVER_BASE) == 0);
        assert(vgic_gicd_read32(&g, VGIC_GICD_ICACTIVER_BASE) == 0); // ICACTIVER reads RAZ
        vgic_spi_set_line(&g, 41, true);
        assert(vgic_icc_iar1(&g, 0) == 41);
        assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 41)) == BANK_BIT(41));
        vgic_icc_eoir1(&g, 0, 41);
        expect_mask(OP_MASK_CLEAR, 0x280414600, 1024 + 9, (1024 + 9) % 32);
        assert(vgic_icc_iar1(&g, 0) == 41); // level line still asserted: active again
        // ICACTIVER clears the distributor active state and the vCPU priority stack
        // entry, with no EOI AIC effect.
        assert(vgic_gicd_write32(&g, BANK_WORD(VGIC_GICD_ICACTIVER_BASE, 41), BANK_BIT(41)) == true);
        assert(vgic_gicd_read32(&g, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 41)) == 0);
        assert(vgic_icc_rpr(&g, 0) == 0xff);
        vgic_spi_set_line(&g, 41, false);
        events_consumed();
    }

    // ---- GICR ISACTIVER0/ICACTIVER0 across the SGI stack and the PPI bitmap. ----
    events_reset();
    {
        // PPI 9 (cpu 0, edge from above): ack shows the active bit, ICACTIVER0 clears it.
        vgic_ppi_set_line(&g, 0, 9, true);
        vgic_ppi_set_line(&g, 0, 9, false);
        assert(vgic_icc_iar1(&g, 0) == VGIC_NR_SGI + 9);
        assert(vgic_gicr_read32(&g, 0, VGIC_GICR_ISACTIVER0) == (1U << (VGIC_NR_SGI + 9)));
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ISACTIVER0, 0xffffffff) == false); // RO
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ICACTIVER0, 1U << (VGIC_NR_SGI + 9)) == true);
        assert(vgic_gicr_read32(&g, 0, VGIC_GICR_ISACTIVER0) == 0);
        assert(vgic_icc_rpr(&g, 0) == 0xff);
        // SGI 2 self-targeted: the SGI stack entry is the active state here.
        assert(vgic_icc_sgi1r_write(&g, 0, (2ULL << 24) | 0x1 | ((u64)4 << 32)) == VGIC_SGI_SELF);
        assert(vgic_icc_iar1(&g, 0) == 2);
        assert(vgic_gicr_read32(&g, 0, VGIC_GICR_ISACTIVER0) & (1U << 2));
        assert(vgic_gicr_write32(&g, 0, VGIC_GICR_ICACTIVER0, 1U << 2) == true);
        assert(!(vgic_gicr_read32(&g, 0, VGIC_GICR_ISACTIVER0) & (1U << 2)));
        assert(vgic_icc_rpr(&g, 0) == 0xff);
        vgic_icc_eoir1(&g, 0, 2); // already deactivated: ignored, no AIC effect
        events_consumed();
    }

    // ---- Hardware List Register backend (spec 6.3): fill, fold, refill. ----
    // The G3 diagnostics: an SGI loaded into an LR counts in sgi_lr[target], one the guest acknowledged (LR pending -> active) in
    // sgi_taken[target]; neither is cleared by vgic_cpu_reset (CPU_OFF) and neither moves for another vCPU or for a PPI/SPI.
    {
        static struct vgic sg;
        u64 lr[VGIC_NR_LR];

        assert(vgic_init(&sg, &cfg, &backend));
        assert(vgic_gicd_write32(&sg, VGIC_GICD_CTLR, 0x12)); // ARE | EnableGrp1
        assert(vgic_icc_sgi1r_write(&sg, 0, (1ULL << 40) | (5ULL << 24)) == 0); // SGI 5 to every vCPU but 0
        memset(lr, 0, sizeof(lr));
        assert(vgic_lr_fill(&sg, 1, lr) == 1);
        assert((u32)lr[0] == 5 && (lr[0] & ICH_LR_STATE_PENDING));
        assert(sg.sgi_lr[1] == 1 && sg.sgi_taken[1] == 0);
        assert(sg.sgi_lr[0] == 0 && sg.sgi_lr[2] == 0);
        // an LR the guest left pending is no take; the refill loads it again (a second load, still no take)
        assert(vgic_lr_fold(&sg, 1, lr, 0xfe) == 0);
        assert(sg.sgi_taken[1] == 0);
        assert(vgic_lr_fill(&sg, 1, lr) == 1);
        assert(sg.sgi_lr[1] == 2);
        // the guest acknowledges it: pending -> active is one take, and the active refill is no new load
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&sg, 1, lr, 0xfe) == 1);
        assert(sg.sgi_taken[1] == 1);
        assert(vgic_lr_fill(&sg, 1, lr) == 1);
        assert(sg.sgi_lr[1] == 2);
        assert(vgic_lr_fold(&sg, 1, lr, 0xfe) == 0); // still active: not a second take
        assert(sg.sgi_taken[1] == 1);
        // the counters survive a CPU_OFF reset of the vCPU, the model state does not
        vgic_cpu_reset(&sg, 1);
        assert(sg.sgi_lr[1] == 2 && sg.sgi_taken[1] == 1);
        assert(vgic_lr_fill(&sg, 1, lr) == 0);
        // a vCPU the SGI did not reach sees none, and an SPI is no SGI
        assert(vgic_lr_fill(&sg, 0, lr) == 0);
        assert(sg.sgi_lr[0] == 0 && sg.sgi_taken[0] == 0);
    }

    // I1: an SGI sent again after the guest took the first (bit still set, LR loaded) is not lost by the fold.
    {
        static struct vgic sr;
        u64 lr[VGIC_NR_LR];

        assert(vgic_init(&sr, &cfg, &backend));
        assert(vgic_gicd_write32(&sr, VGIC_GICD_CTLR, 0x12));
        assert(vgic_icc_sgi1r_write(&sr, 0, (1ULL << 40) | (5ULL << 24)) == 0);
        memset(lr, 0, sizeof(lr));
        assert(vgic_lr_fill(&sr, 1, lr) == 1);
        assert(vgic_icc_sgi1r_write(&sr, 0, (1ULL << 40) | (5ULL << 24)) == 0); // second send, first still unacknowledged
        assert(vgic_lr_fold(&sr, 1, lr, 0xfe) == 0); // LR still pending: merged, no repend left
        assert(vgic_lr_fill(&sr, 1, lr) == 1);
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE); // the guest takes it
        assert(vgic_lr_fold(&sr, 1, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&sr, 1, lr) == 1 && !(lr[0] & ICH_LR_STATE_PENDING)); // active only: the merged double is consumed once
        assert(vgic_icc_sgi1r_write(&sr, 0, (1ULL << 40) | (5ULL << 24)) == 0);
        assert(vgic_lr_fill(&sr, 1, lr) == 1);
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE); // taken without an exit ...
        assert(vgic_icc_sgi1r_write(&sr, 0, (1ULL << 40) | (5ULL << 24)) == 0); // ... then sent again
        assert(vgic_lr_fold(&sr, 1, lr, 0xfe) == 0);
        assert(vgic_lr_fill(&sr, 1, lr) == 1); // still pending: loaded again, active and pending
        assert((u32)lr[0] == 5 && (lr[0] & ICH_LR_STATE_PENDING) && (lr[0] & ICH_LR_STATE_ACTIVE));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE); // taken again (active only)
        assert(vgic_lr_fold(&sr, 1, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&sr, 1, lr) == 1 && !(lr[0] & ICH_LR_STATE_PENDING)); // now consumed
    }

    // G3 root cause 2: an edge latch raised while the guest holds the previous one active is not consumed by the fold of the LR that was
    // loaded active only: the second send was never in an LR. It stays pending, loads active+pending, and the guest takes it once more.
    {
        static struct vgic ra;
        u64 lr[VGIC_NR_LR];

        // SGI: sent to vCPU 1, taken, then sent again while the handler runs (LR active, loaded active only).
        struct vgic_aic_backend timed = backend;

        timed.now = test_now;
        assert(vgic_init(&ra, &cfg, &timed));
        assert(vgic_gicd_write32(&ra, VGIC_GICD_CTLR, 0x12));
        assert(vgic_icc_sgi1r_write(&ra, 0, (1ULL << 40) | (5ULL << 24)) == 0);
        memset(lr, 0, sizeof(lr));
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE); // the guest takes it
        assert(vgic_lr_fold(&ra, 1, lr, 0xfe) == 1);
        assert(ra.sgi_taken[1] == 1);
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && !(lr[0] & ICH_LR_STATE_PENDING)); // active only
        assert(vgic_icc_sgi1r_write(&ra, 0, (1ULL << 40) | (5ULL << 24)) == 0);   // the second send, handler still running
        vgic_lr_fold(&ra, 1, lr, 0xfe);                                           // LR still active
        assert(ra.sgi_taken[1] == 1);                                             // it was never in an LR: no take
        assert(vgic_lr_fill(&ra, 1, lr) == 1);
        assert((u32)lr[0] == 5 && (lr[0] & ICH_LR_STATE_PENDING) && (lr[0] & ICH_LR_STATE_ACTIVE)); // kept: active and pending
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_PENDING); // the guest's EOI of the first: deactivated, the second stays pending
        vgic_lr_fold(&ra, 1, lr, 0xfe);
        assert(ra.sgi_taken[1] == 1);
        assert(vgic_wfi_pending(&ra, 1)); // the second one is still owed
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING) && !(lr[0] & ICH_LR_STATE_ACTIVE));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE); // the guest takes the second one
        assert(vgic_lr_fold(&ra, 1, lr, 0xfe) == 1);
        assert(ra.sgi_taken[1] == 2); // exactly twice in all
        assert(!vgic_wfi_pending(&ra, 1));
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && !(lr[0] & ICH_LR_STATE_PENDING));
        assert(ra.sgi_taken[1] <= ra.sgi_lr[1]);
        // the rings: two sends by vCPU 0 (IRM, SGI 5); vCPU 1's folds: the take (loaded pending, LR active, model pending), the kept
        // latch twice (not loaded, LR active), the second take
        assert(ra.sgi_tx_n[0] == 2 && ra.sgi_tx[0][0].meta == vgic_sgi_tx_meta(5, true, 0) && ra.sgi_tx[0][1].meta == ra.sgi_tx[0][0].meta);
        assert(ra.sgi_tx[0][1].time > ra.sgi_tx[0][0].time && ra.sgi_tx[0][0].time != 0 && ra.sgi_tx_n[1] == 0);
        assert(ra.sgi_fold_n[1] == 3);
        assert(ra.sgi_fold[1][0].meta == vgic_sgi_fold_meta(5, ICH_LR_STATE_ACTIVE, true, true));
        assert(ra.sgi_fold[1][1].meta == vgic_sgi_fold_meta(5, ICH_LR_STATE_ACTIVE, false, true));
        assert(ra.sgi_fold[1][2].meta == vgic_sgi_fold_meta(5, ICH_LR_STATE_ACTIVE, true, true));
        assert(ra.sgi_kept[1] == 1 && ra.sgi_fold[1][2].time > ra.sgi_fold[1][1].time);

        // The same without a fill between: the LR is still the active-only one when the guest EOIs it (invalid), the latch stays.
        assert(vgic_init(&ra, &cfg, &backend));
        assert(vgic_gicd_write32(&ra, VGIC_GICD_CTLR, 0x12));
        assert(vgic_icc_sgi1r_write(&ra, 0, (1ULL << 40) | (5ULL << 24)) == 0);
        assert(vgic_lr_fill(&ra, 1, lr) == 1);
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&ra, 1, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&ra, 1, lr) == 1);
        assert(vgic_icc_sgi1r_write(&ra, 0, (1ULL << 40) | (5ULL << 24)) == 0);
        vgic_lr_fold(&ra, 1, lr, 0xfe);
        lr[0] = LR_GUEST(lr[0], 0); // EOI, invalid
        vgic_lr_fold(&ra, 1, lr, 0xfe);
        assert(ra.sgi_taken[1] == 1 && ra.sgi_kept[1] == 2);
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING) && !(lr[0] & ICH_LR_STATE_ACTIVE));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&ra, 1, lr, 0xfe) == 1 && ra.sgi_taken[1] == 2);

        // Edge PPI 27 on vCPU 1, the same sequence.
        assert(vgic_init(&ra, &cfg, &backend));
        assert(vgic_gicd_write32(&ra, VGIC_GICD_CTLR, 0x12));
        assert(vgic_gicr_write32(&ra, 1, VGIC_GICR_ISENABLER0, BIT(27)));
        assert(vgic_gicr_write32(&ra, 1, VGIC_GICR_ICFGR1, BIT(2 * (27 - 16) + 1)));
        vgic_ppi_set_line(&ra, 1, 27 - VGIC_NR_SGI, true);
        memset(lr, 0, sizeof(lr));
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        vgic_ppi_set_line(&ra, 1, 27 - VGIC_NR_SGI, false);
        assert(vgic_lr_fold(&ra, 1, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && !(lr[0] & ICH_LR_STATE_PENDING));
        vgic_ppi_set_line(&ra, 1, 27 - VGIC_NR_SGI, true); // rises again, handler still running
        vgic_lr_fold(&ra, 1, lr, 0xfe);
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING) && (lr[0] & ICH_LR_STATE_ACTIVE));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_PENDING);
        vgic_lr_fold(&ra, 1, lr, 0xfe);
        assert(vgic_wfi_pending(&ra, 1));
        assert(vgic_lr_fill(&ra, 1, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&ra, 1, lr, 0xfe) == 1);
        assert(!vgic_wfi_pending(&ra, 1));

        // Edge SPI 40 routed to vCPU 0, the same sequence.
        assert(vgic_init(&ra, &cfg, &backend));
        assert(vgic_gicd_write32(&ra, VGIC_GICD_CTLR, 0x12));
        hw_spi(&ra, 40, 0x80);
        assert(vgic_gicd_write32(&ra, VGIC_GICD_ICFGR_BASE + 4U * (40 / 16), BIT(2 * (40 % 16) + 1)));
        vgic_spi_set_line(&ra, 40, true);
        memset(lr, 0, sizeof(lr));
        assert(vgic_lr_fill(&ra, 0, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        vgic_spi_set_line(&ra, 40, false);
        assert(vgic_lr_fold(&ra, 0, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&ra, 0, lr) == 1 && !(lr[0] & ICH_LR_STATE_PENDING));
        vgic_spi_set_line(&ra, 40, true);
        vgic_lr_fold(&ra, 0, lr, 0xfe);
        assert(vgic_lr_fill(&ra, 0, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING) && (lr[0] & ICH_LR_STATE_ACTIVE));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_PENDING);
        vgic_lr_fold(&ra, 0, lr, 0xfe);
        assert(vgic_wfi_pending(&ra, 0));
        assert(vgic_lr_fill(&ra, 0, lr) == 1 && (lr[0] & ICH_LR_STATE_PENDING));
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&ra, 0, lr, 0xfe) == 1);
        assert(!vgic_wfi_pending(&ra, 0));
    }

    // A fresh one-vCPU model whose software ICC is never touched: PMR 0 and
    // IGRPEN1 off would make vgic_icc_* deliver nothing, the LR path ignores
    // them because the hardware VMCR owns that state.
    {
        static struct vgic hw;
        struct vgic_config hw_cfg = cfg;
        struct vgic_ich_shadow s;
        struct vgic_ich_write w[VGIC_ICH_ENTER_WRITES];
        u64 lr[VGIC_NR_LR];
        u64 lr_spi40;

        hw_cfg.num_cpus = 1;
        assert(vgic_init(&hw, &hw_cfg, &backend));
        assert(vgic_gicd_write32(&hw, VGIC_GICD_CTLR, 0x12)); // ARE | EnableGrp1
        hw_spi(&hw, 40, 0x80);

        // Fill: a pending level SPI becomes one pending Group-1 LR with EOI
        // maintenance; the other LRs are empty.
        vgic_spi_set_line(&hw, 40, true);
        memset(lr, 0, sizeof(lr));
        assert(vgic_lr_fill(&hw, 0, lr) == 1);
        lr_spi40 = LR_VAL(ICH_LR_STATE_PENDING, 40, 0x80) | ICH_LR_EOI;
        assert(lr[0] == lr_spi40);
        for (i = 1; i < VGIC_NR_LR; i++)
            assert(lr[i] == 0);
        assert(vgic_icc_hppir1(&hw, 0) == VGIC_SPURIOUS_INTID); // software ICC sees nothing

        // Pending -> active fold: the guest acknowledged LR0. The model goes
        // active, the software active stack stays empty, and the refill keeps it
        // active only: the asserted level waits for the EOI maintenance.
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&hw, 0, lr, 0xfe) == 1);
        assert(vgic_gicd_read32(&hw, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 40)) == BANK_BIT(40));
        assert(vgic_icc_rpr(&hw, 0) == 0xff);
        assert(!vgic_irq_eligible(&hw, 0, 40, 0xff));
        assert(vgic_lr_fill(&hw, 0, lr) == 1);
        assert(lr[0] == (LR_VAL(ICH_LR_STATE_ACTIVE, 40, 0x80) | ICH_LR_EOI));

        // Active -> inactive EOI fold: the LR is invalid with EOI set (an EISR
        // entry, not ELRSR-free). The level line is still high: it pends again.
        lr[0] = LR_GUEST(lr[0], 0);
        assert(vgic_lr_fold(&hw, 0, lr, 0xfe) == 1);
        assert(vgic_gicd_read32(&hw, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 40)) == 0);
        assert(vgic_lr_fill(&hw, 0, lr) == 1);
        assert(lr[0] == lr_spi40);
        // An LR the guest left pending folds to no change; with the line low
        // the refill empties every LR.
        vgic_spi_set_line(&hw, 40, false);
        assert(vgic_lr_fold(&hw, 0, lr, 0xfe) == 0);
        assert(vgic_lr_fill(&hw, 0, lr) == 0);
        for (i = 0; i < VGIC_NR_LR; i++)
            assert(lr[i] == 0);

        // ELRSR-free entry: SGI 3 (edge, no EOI bit). The exit does not reread
        // an LR the ELRSR marks free, so the copy still says pending: ELRSR wins.
        vgic_irq_set_pending(&hw, 0, 3, true);
        assert(vgic_irq_eligible(&hw, 0, 3, 0xff));
        assert(vgic_lr_fill(&hw, 0, lr) == 1);
        assert(lr[0] == LR_VAL(ICH_LR_STATE_PENDING, 3, 0));
        assert(vgic_lr_fold(&hw, 0, lr, 0xff) == 1);
        assert(!vgic_irq_eligible(&hw, 0, 3, 0xff));
        assert(vgic_gicr_read32(&hw, 0, VGIC_GICR_ISACTIVER0) == 0);
        assert(vgic_lr_fill(&hw, 0, lr) == 0);

        // SGI active state is the per-interrupt bit, read back and cleared by
        // the GICR active banks, never the software priority stack.
        vgic_irq_set_active(&hw, 0, 3, true);
        assert(vgic_gicr_read32(&hw, 0, VGIC_GICR_ISACTIVER0) == BIT(3));
        assert(vgic_icc_rpr(&hw, 0) == 0xff);
        assert(vgic_gicr_write32(&hw, 0, VGIC_GICR_ICACTIVER0, BIT(3)));
        assert(vgic_gicr_read32(&hw, 0, VGIC_GICR_ISACTIVER0) == 0);

        // Priority/PMR eligibility: priority must be strictly below the mask;
        // a disabled interrupt or a distributor with Group 1 off is never eligible.
        hw_spi(&hw, 41, 0xa0);
        vgic_irq_set_pending(&hw, 0, 41, true);
        assert(!vgic_irq_eligible(&hw, 0, 41, 0xa0));
        assert(vgic_irq_eligible(&hw, 0, 41, 0xa1));
        assert(vgic_gicd_write32(&hw, VGIC_GICD_CTLR, 0x10)); // Group 1 off
        assert(!vgic_irq_eligible(&hw, 0, 41, 0xff));
        assert(vgic_gicd_write32(&hw, VGIC_GICD_CTLR, 0x12));
        assert(vgic_gicd_write32(&hw, BANK_WORD(VGIC_GICD_ICENABLER_BASE, 41), BANK_BIT(41)));
        assert(!vgic_irq_eligible(&hw, 0, 41, 0xff));
        assert(vgic_gicd_write32(&hw, BANK_WORD(VGIC_GICD_ISENABLER_BASE, 41), BANK_BIT(41)));

        // Group-1 selection: with the distributor's Group 1 off only the
        // active interrupt (SPI 40) keeps its LR, so the guest can still EOI it.
        vgic_irq_set_active(&hw, 0, 40, true);
        assert(vgic_gicd_write32(&hw, VGIC_GICD_CTLR, 0x10));
        assert(vgic_lr_fill(&hw, 0, lr) == 1);
        assert(lr[0] == (LR_VAL(ICH_LR_STATE_ACTIVE, 40, 0x80) | ICH_LR_EOI));
        assert(vgic_gicd_write32(&hw, VGIC_GICD_CTLR, 0x12));
        assert(vgic_lr_fill(&hw, 0, lr) == 2);
        assert(lr[1] == (LR_VAL(ICH_LR_STATE_PENDING, 41, 0xa0) | ICH_LR_EOI)); // level by ICFGR
        vgic_irq_set_active(&hw, 0, 40, false);
        vgic_irq_set_pending(&hw, 0, 41, false);
        assert(vgic_lr_fill(&hw, 0, lr) == 0);

        // 8-LR capacity and refill order: active first, then by priority, ties
        // by INTID. SPI 60 is active at the lowest priority, SPIs 50..58 pend;
        // all are edge (ICFGR word 3 covers INTIDs 48..63), so no EOI bit.
        {
            static const u8 prio[9] = { 0x90, 0x70, 0x90, 0x70, 0xb0, 0x50, 0xb0, 0x90, 0x70 };
            static const u32 order[8] = { 60, 55, 51, 53, 58, 50, 52, 57 };

            assert(vgic_gicd_write32(&hw, VGIC_GICD_ICFGR_BASE + 4 * 3, 0xaaaaaaaa));
            for (i = 0; i < 9; i++) {
                hw_spi(&hw, 50 + i, prio[i]);
                vgic_irq_set_pending(&hw, 0, 50 + i, true);
            }
            hw_spi(&hw, 60, 0xf0);
            vgic_irq_set_active(&hw, 0, 60, true);
            assert(vgic_lr_fill(&hw, 0, lr) == VGIC_NR_LR);
            for (i = 0; i < VGIC_NR_LR; i++)
                assert((u32)lr[i] == order[i]);
            assert(lr[0] == LR_VAL(ICH_LR_STATE_ACTIVE, 60, 0xf0));
            // The guest EOIs SPI 60 and takes SPI 55 to EOI: both LRs ELRSR-free.
            // The refill loads the two left over (54, 56 at 0xb0) behind the rest.
            assert(vgic_lr_fold(&hw, 0, lr, BIT(0) | BIT(1)) == 2);
            assert(vgic_lr_fill(&hw, 0, lr) == VGIC_NR_LR);
            {
                static const u32 refill[8] = { 51, 53, 58, 50, 52, 57, 54, 56 };

                for (i = 0; i < VGIC_NR_LR; i++)
                    assert((u32)lr[i] == refill[i]);
            }
        }

        // Entry write order (spec 6.3): AP0R0, AP1R0, LR0..7, VMCR, then
        // ICH_HCR from the shadow, En last.
        memset(&s, 0, sizeof(s));
        s.hcr = ICH_HCR_EN | ICH_HCR_TC | ICH_HCR_TALL1;
        s.vmcr = ICH_VMCR_VENG1 | (0xf0ULL << ICH_VMCR_VPMR_SHIFT);
        s.ap0r0 = 0x11;
        s.ap1r0 = 0x22;
        for (i = 0; i < VGIC_NR_LR; i++)
            s.lr[i] = 0x100 + i;
        vgic_ich_enter_writes(&s, w);
        assert(w[0].reg == VGIC_ICH_AP0R0 && w[0].val == 0x11);
        assert(w[1].reg == VGIC_ICH_AP1R0 && w[1].val == 0x22);
        for (i = 0; i < VGIC_NR_LR; i++)
            assert(w[2 + i].reg == VGIC_ICH_LR0 + i && w[2 + i].val == 0x100 + i);
        assert(w[10].reg == VGIC_ICH_VMCR && w[10].val == s.vmcr);
        assert(w[11].reg == VGIC_ICH_HCR && w[11].val == s.hcr);
        assert(VGIC_ICH_ENTER_WRITES == 12);
        events_reset(); // the AIC effects of this setup are pinned by the sections above
    }

    // ---- Maintenance service (spec 6.3; a physical EL2 IRQ on the M5). ----
    {
        static struct vgic mt;
        struct vgic_config mt_cfg = cfg;
        u64 lr[VGIC_NR_LR];
        u32 streak = 0;

        // Each cause the M2 service knows, alone or combined, is expected
        // maintenance. A cause outside them, a MISR the previous entry's refill
        // left set, an IRQ with the ICH off or with MISR clear is not.
        assert(vgic_irq_classify(true, ICH_MISR_EOI, 0) == VGIC_IRQ_MAINT);
        assert(vgic_irq_classify(true, ICH_MISR_U, 0) == VGIC_IRQ_MAINT);
        assert(vgic_irq_classify(true, ICH_MISR_LRENP, 0) == VGIC_IRQ_MAINT);
        assert(vgic_irq_classify(true, ICH_MISR_NP, 0) == VGIC_IRQ_MAINT);
        assert(vgic_irq_classify(true, ICH_MISR_EOI | ICH_MISR_U | ICH_MISR_LRENP | ICH_MISR_NP, 0) ==
               VGIC_IRQ_MAINT);
        assert(vgic_irq_classify(true, ICH_MISR_EOI | BIT(6), 0) == VGIC_IRQ_MAINT_UNKNOWN); // VGrp1E
        assert(vgic_irq_classify(true, ICH_MISR_EOI, ICH_MISR_EOI) == VGIC_IRQ_UNCLEARED);
        assert(vgic_irq_classify(true, 0, 0) == VGIC_IRQ_OTHER);
        assert(vgic_irq_classify(false, ICH_MISR_EOI, 0) == VGIC_IRQ_OTHER);

        // Each cause bit of the exit-time MISR counts on its own counter; a combined MISR
        // counts every cause it carries; an unknown bit counts none (the service reports it).
        {
            struct vgic_maint_cnt c = vgic_maint_decode(ICH_MISR_EOI);

            assert(c.eoi == 1 && c.uie == 0 && c.lrenpie == 0 && c.npie == 0);
            c = vgic_maint_decode(ICH_MISR_U);
            assert(c.eoi == 0 && c.uie == 1 && c.lrenpie == 0 && c.npie == 0);
            c = vgic_maint_decode(ICH_MISR_LRENP);
            assert(c.eoi == 0 && c.uie == 0 && c.lrenpie == 1 && c.npie == 0);
            c = vgic_maint_decode(ICH_MISR_NP);
            assert(c.eoi == 0 && c.uie == 0 && c.lrenpie == 0 && c.npie == 1);
            c = vgic_maint_decode(ICH_MISR_EOI | ICH_MISR_LRENP | ICH_MISR_NP);
            assert(c.eoi == 1 && c.uie == 0 && c.lrenpie == 1 && c.npie == 1);
            c = vgic_maint_decode(BIT(6)); // VGrp1E: not a cause the service counts
            assert(c.eoi == 0 && c.uie == 0 && c.lrenpie == 0 && c.npie == 0);
            c = vgic_maint_decode(0);
            assert(c.eoi == 0 && c.uie == 0 && c.lrenpie == 0 && c.npie == 0);
        }

        // The bound: physical IRQs that are not expected maintenance, back to
        // back, reach it on the 64th; expected maintenance ends the run.
        for (i = 0; i < VGIC_IRQ_STREAK_BOUND - 1; i++)
            assert(!vgic_irq_streak(&streak, (i & 1) ? VGIC_IRQ_OTHER : VGIC_IRQ_UNCLEARED));
        assert(vgic_irq_streak(&streak, VGIC_IRQ_MAINT_UNKNOWN));
        assert(streak == VGIC_IRQ_STREAK_BOUND);
        assert(!vgic_irq_streak(&streak, VGIC_IRQ_MAINT));
        assert(streak == 0);

        mt_cfg.num_cpus = 1;
        assert(vgic_init(&mt, &mt_cfg, &backend));
        assert(vgic_gicd_write32(&mt, VGIC_GICD_CTLR, 0x12)); // ARE | EnableGrp1
        hw_spi(&mt, 40, 0x80);

        // EOI maintenance: the guest completed level SPI 40 while its line is
        // still high. The fold deactivates it, the resampled level pends it, the
        // refill loads it exactly once and leaves no invalid LR with the EOI bit
        // (no EISR entry): the next entry does not raise maintenance again.
        vgic_spi_set_line(&mt, 40, true);
        vgic_irq_set_active(&mt, 0, 40, true);
        assert(vgic_lr_fill(&mt, 0, lr) == 1);
        lr[0] = LR_GUEST(lr[0], 0);
        assert(vgic_lr_fold(&mt, 0, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&mt, 0, lr) == 1);
        assert(lr[0] == (LR_VAL(ICH_LR_STATE_PENDING, 40, 0x80) | ICH_LR_EOI));
        for (i = 0; i < VGIC_NR_LR; i++)
            assert(!(lr[i] & ICH_LR_EOI) || (lr[i] & ICH_LR_STATE));
        // The same EOI with the line low: nothing to load.
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&mt, 0, lr, 0xfe) == 1);
        vgic_spi_set_line(&mt, 40, false);
        lr[0] = LR_GUEST(lr[0], 0);
        assert(vgic_lr_fold(&mt, 0, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&mt, 0, lr) == 0);

        // EOIcount: ten active SPIs, eight LRs. The fill holds SPIs 50..57 (the
        // highest priorities); an EOI of an interrupt with no LR completes the
        // highest-priority active one outside the LRs (EOImode 0 nests): SPI 58,
        // not 59. A count beyond the interrupts outside the LRs completes no
        // more, and an LR-resident interrupt is never touched.
        for (i = 0; i < 10; i++) {
            hw_spi(&mt, 50 + i, 0x10 * (i + 1));
            vgic_irq_set_active(&mt, 0, 50 + i, true);
        }
        assert(vgic_lr_fill(&mt, 0, lr) == VGIC_NR_LR);
        assert((u32)lr[0] == 50 && (u32)lr[7] == 57);
        assert(vgic_eoicount_fold(&mt, 0, lr, 1) == 1);
        assert(vgic_gicd_read32(&mt, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 50)) ==
               (0xffU << 18 | BANK_BIT(59)));
        assert(vgic_eoicount_fold(&mt, 0, lr, 5) == 1);
        assert(vgic_gicd_read32(&mt, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 50)) == 0xffU << 18);
        assert(vgic_eoicount_fold(&mt, 0, lr, 1) == 0);
        // INTID 1023 is a real SPI at spi_count 1024: as the only active
        // interrupt outside the LRs, an EOIcount completes it.
        hw_spi(&mt, 1023, 0x80);
        vgic_irq_set_active(&mt, 0, 1023, true);
        assert(vgic_eoicount_fold(&mt, 0, lr, 1) == 1);
        assert(!(vgic_gicd_read32(&mt, BANK_WORD(VGIC_GICD_ISACTIVER_BASE, 1023)) & BANK_BIT(1023)));
        events_reset(); // the AIC effects of this setup are pinned by the sections above
    }

    // ---- Guest timers as level PPIs (spec 6.5): CNTP is PPI 30, CNTV PPI 27. ----
    // EL2 drives each line from its timer's ISTATUS at every resample (the exit
    // fold, the maintenance service). The EOI maintenance of the level LR is
    // where a line still high pends again exactly once and a dropped one retires.
    {
        static struct vgic tm;
        struct vgic_config tm_cfg = cfg;
        u64 lr[VGIC_NR_LR];
        const u64 lr_cntp = LR_VAL(ICH_LR_STATE_PENDING, 30, 0x80) | ICH_LR_EOI;

        tm_cfg.num_cpus = 1;
        assert(vgic_init(&tm, &tm_cfg, &backend));
        assert(vgic_gicd_write32(&tm, VGIC_GICD_CTLR, 0x12)); // ARE | EnableGrp1
        assert(vgic_gicr_write32(&tm, 0, VGIC_GICR_ISENABLER0, BIT(30) | BIT(27)));
        assert(vgic_gicr_ipriority_write8(&tm, 0, VGIC_GICR_IPRIORITYR0 + 30, 0x80));
        assert(vgic_gicr_ipriority_write8(&tm, 0, VGIC_GICR_IPRIORITYR0 + 27, 0xa0));

        // CNTP fired: its line goes high and the fill loads one pending
        // Group-1 LR with EOI maintenance (ICFGR1 resets level).
        vgic_ppi_set_line(&tm, 0, 30 - VGIC_NR_SGI, true);
        assert(vgic_lr_fill(&tm, 0, lr) == 1);
        assert(lr[0] == lr_cntp);

        // Acknowledged: active in ISACTIVER0, reloaded active-only while the
        // high level waits for the EOI.
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&tm, 0, lr, 0xfe) == 1);
        assert(vgic_gicr_read32(&tm, 0, VGIC_GICR_ISACTIVER0) == BIT(30));
        assert(vgic_lr_fill(&tm, 0, lr) == 1);
        assert(lr[0] == (LR_VAL(ICH_LR_STATE_ACTIVE, 30, 0x80) | ICH_LR_EOI));

        // EOI while the level is still high (CVAL not moved yet): the refill
        // asserts it again, in one LR.
        lr[0] = LR_GUEST(lr[0], 0);
        assert(vgic_lr_fold(&tm, 0, lr, 0xfe) == 1);
        assert(vgic_gicr_read32(&tm, 0, VGIC_GICR_ISACTIVER0) == 0);
        assert(vgic_lr_fill(&tm, 0, lr) == 1);
        assert(lr[0] == lr_cntp);

        // EOI after CVAL moved into the future: the resample dropped the line,
        // nothing is left to load.
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&tm, 0, lr, 0xfe) == 1);
        vgic_ppi_set_line(&tm, 0, 30 - VGIC_NR_SGI, false);
        lr[0] = LR_GUEST(lr[0], 0);
        assert(vgic_lr_fold(&tm, 0, lr, 0xfe) == 1);
        assert(vgic_lr_fill(&tm, 0, lr) == 0);

        // Both timers high: one LR each, CNTP's higher priority first.
        vgic_ppi_set_line(&tm, 0, 30 - VGIC_NR_SGI, true);
        vgic_ppi_set_line(&tm, 0, 27 - VGIC_NR_SGI, true);
        assert(vgic_lr_fill(&tm, 0, lr) == 2);
        assert(lr[0] == lr_cntp);
        assert(lr[1] == (LR_VAL(ICH_LR_STATE_PENDING, 27, 0xa0) | ICH_LR_EOI));

        // A PPI the guest disabled is not delivered while its line stays high.
        assert(vgic_gicr_write32(&tm, 0, VGIC_GICR_ICENABLER0, BIT(27)));
        assert(vgic_lr_fill(&tm, 0, lr) == 1);
        assert(lr[0] == lr_cntp);

        // The PPI pending latch: set with the line low it pends, cleared it
        // goes; a high level line stays pending through the clear.
        vgic_ppi_set_line(&tm, 0, 30 - VGIC_NR_SGI, false);
        vgic_irq_set_pending(&tm, 0, 30, true);
        assert(vgic_irq_eligible(&tm, 0, 30, 0xff));
        vgic_irq_set_pending(&tm, 0, 30, false);
        assert(!vgic_irq_eligible(&tm, 0, 30, 0xff));
        vgic_ppi_set_line(&tm, 0, 30 - VGIC_NR_SGI, true);
        vgic_irq_set_pending(&tm, 0, 30, false);
        assert(vgic_irq_eligible(&tm, 0, 30, 0xff));
        events_reset(); // the AIC effects of this setup are pinned by the sections above
    }

    // ---- Trapped SGI1R and the WFI wake test of one vCPU (spec 6.4, 12.1). ----
    // A self-SGI pends on the sender and reaches the guest through the next LR
    // fill, with no doorbell. A write naming any other PE names no vCPU here and
    // is reported. The WFI wake test asks the model whether the next fill would
    // deliver something; a masked or active interrupt does not end the wait.
    {
        static struct vgic wk;
        struct vgic_config wk_cfg = cfg;
        u64 lr[VGIC_NR_LR];
        const u64 self = (u64)4 << 32; // Aff2 4, Aff1 0 of the boot MPIDR 0x80040000

        wk_cfg.num_cpus = 1;
        assert(vgic_init(&wk, &wk_cfg, &backend));
        assert(vgic_gicd_write32(&wk, VGIC_GICD_CTLR, 0x12)); // ARE | EnableGrp1
        assert(vgic_gicr_write32(&wk, 0, VGIC_GICR_ISENABLER0, BIT(27)));
        assert(vgic_gicr_ipriority_write8(&wk, 0, VGIC_GICR_IPRIORITYR0 + 27, 0xa0));
        assert(vgic_gicr_ipriority_write8(&wk, 0, VGIC_GICR_IPRIORITYR0 + 5, 0x90));
        events_reset();
        assert(!vgic_wfi_pending(&wk, 0));

        // Remote targets in the one-vCPU VM: another Aff0, IRM (every other PE)
        // and Aff3 reach nobody and are reported.
        assert(vgic_icc_sgi1r_write(&wk, 0, (5ULL << 24) | 0x2 | self) == VGIC_SGI_UNMATCHED);
        assert(vgic_icc_sgi1r_write(&wk, 0, (5ULL << 24) | BIT(40)) == VGIC_SGI_UNMATCHED);
        assert(vgic_icc_sgi1r_write(&wk, 0, (5ULL << 24) | 0x1 | self | ((u64)1 << 48)) ==
               VGIC_SGI_UNMATCHED);
        assert(!vgic_wfi_pending(&wk, 0));
        assert(vgic_lr_fill(&wk, 0, lr) == 0);

        // Self-SGI wake: pending on vCPU 0, no doorbell, one pending edge LR.
        assert(vgic_icc_sgi1r_write(&wk, 0, (5ULL << 24) | 0x1 | self) == VGIC_SGI_SELF);
        assert(nevents == 0);
        assert(vgic_wfi_pending(&wk, 0));
        assert(vgic_lr_fill(&wk, 0, lr) == 1);
        assert(lr[0] == LR_VAL(ICH_LR_STATE_PENDING, 5, 0x90));
        // Acknowledged and completed (ELRSR-free): nothing left to wake for.
        assert(vgic_lr_fold(&wk, 0, lr, 0xff) == 1);
        assert(!vgic_wfi_pending(&wk, 0));
        // Self plus another Aff0 in one write: delivered here, the rest reported.
        assert(vgic_icc_sgi1r_write(&wk, 0, (5ULL << 24) | 0x3 | self) == (VGIC_SGI_SELF | VGIC_SGI_UNMATCHED));
        assert(vgic_wfi_pending(&wk, 0));
        vgic_irq_set_pending(&wk, 0, 5, false);

        // Timer wake: the resample raises CNTV's PPI 27 while the vCPU waits.
        vgic_ppi_set_line(&wk, 0, 27 - VGIC_NR_SGI, true);
        assert(vgic_wfi_pending(&wk, 0));
        // Pending before the WFI: the guest has not taken the loaded LR, the
        // exit fold keeps it pending, so the wait ends at once.
        assert(vgic_lr_fill(&wk, 0, lr) == 1);
        assert(vgic_lr_fold(&wk, 0, lr, 0xfe) == 0);
        assert(vgic_wfi_pending(&wk, 0));
        // Acknowledged (active): the high level waits for the EOI, no wake.
        lr[0] = LR_GUEST(lr[0], ICH_LR_STATE_ACTIVE);
        assert(vgic_lr_fold(&wk, 0, lr, 0xfe) == 1);
        assert(!vgic_wfi_pending(&wk, 0));
        vgic_irq_set_active(&wk, 0, 27, false);
        // The fill's definition of deliverable is the wake test's: with the
        // distributor's Group 1 off or the PPI disabled, neither loads nor wakes.
        assert(vgic_gicd_write32(&wk, VGIC_GICD_CTLR, 0x10));
        assert(!vgic_wfi_pending(&wk, 0));
        assert(vgic_lr_fill(&wk, 0, lr) == 0);
        assert(vgic_gicd_write32(&wk, VGIC_GICD_CTLR, 0x12));
        next_event(OP_GLOBAL_ENABLE);
        assert(vgic_gicr_write32(&wk, 0, VGIC_GICR_ICENABLER0, BIT(27)));
        next_event(OP_MASK_SET); // a PPI disable masks the vCPU's AIC vector
        assert(!vgic_wfi_pending(&wk, 0));
        assert(vgic_lr_fill(&wk, 0, lr) == 0);
        events_consumed();
    }

    // ---- three vCPUs on real MPIDRs, per-vCPU GICR frames, SGIs to other vCPUs. ----
    {
        static const u64 mp3[3] = { 0x80040000, 0x80040001, 0x80040100 };
        static const u32 vec3[3] = { 69, 72, 75 };
        struct vgic_config c3 = cfg;
        static struct vgic v3;
        u32 c, o;

        c3.num_cpus = 3;
        c3.cpu_vectors = vec3;
        c3.cpu_mpidrs = mp3;
        assert(vgic_init(&v3, &c3, &backend) == true);

        // vgic_sgi_to_other_vcpu_raises_once: INTID 1, Aff2 4, Aff1 0, TargetList bit 1 -> vCPU 1 only.
        events_reset();
        assert(vgic_icc_sgi1r_write(&v3, 0, (4ULL << 32) | (1ULL << 24) | 0x2) == 0);
        {
            struct event *e = next_event(OP_SGI_RAISE);
            assert(e->a == 1 && e->b == 1);
        }
        events_consumed();
        assert(v3.cpu[1].sgi_pending & 2);
        assert(!(v3.cpu[0].sgi_pending & 2) && !(v3.cpu[2].sgi_pending & 2));

        // vgic_sgi_irm_broadcast_skips_sender: IRM from vCPU 2 raises vCPU 0 and 1 once each, not 2.
        events_reset();
        assert(vgic_icc_sgi1r_write(&v3, 2, BIT(40) | (4ULL << 24)) == 0);
        {
            struct event *e = next_event(OP_SGI_RAISE);
            assert(e->a == 0 && e->b == 4);
            e = next_event(OP_SGI_RAISE);
            assert(e->a == 1 && e->b == 4);
        }
        events_consumed();
        assert((v3.cpu[0].sgi_pending & 0x10) && (v3.cpu[1].sgi_pending & 0x10));
        assert(!(v3.cpu[2].sgi_pending & 0x10));

        // vgic_cpu_reset_drops_a_stale_sgi: CPU_OFF / start resets one vCPU's bank (pended SGI, enables, PMR), not the others'.
        assert(vgic_icc_sgi1r_write(&v3, 0, (4ULL << 32) | (3ULL << 24) | 0x2) == 0); // INTID 3 to vCPU 1
        assert(vgic_icc_sgi1r_write(&v3, 0, (4ULL << 32) | (3ULL << 24) | (1ULL << 16) | 0x1) == 0); // and to vCPU 2 (Aff1 1)
        events_reset(); // the two doorbells are not what this checks
        v3.cpu[1].igrpen1 = true;
        v3.cpu[1].pmr = 0xf0;
        v3.cpu[1].ppi_enabled = 0x8000000;
        assert((v3.cpu[1].sgi_pending & 8) && (v3.cpu[2].sgi_pending & 8));
        vgic_cpu_reset(&v3, 1);
        assert(v3.cpu[1].sgi_pending == 0 && !v3.cpu[1].igrpen1 && v3.cpu[1].pmr == 0 && v3.cpu[1].ppi_enabled == 0);
        assert(v3.cpu[1].sgi_edge == 0xffff);
        assert(v3.cpu[2].sgi_pending & 8);
        vgic_cpu_reset(&v3, 7); // out of range: ignored
        v3.cpu[2].sgi_pending = 0;

        // vgic_gicr_typer_last_on_final_frame: Last only on frame 2; its affinity word is Aff2 4, Aff1 1, Aff0 0.
        assert(vgic_gicr_read64(&v3, 2, VGIC_GICR_TYPER) & BIT(4));
        assert(!(vgic_gicr_read64(&v3, 1, VGIC_GICR_TYPER) & BIT(4)));
        assert(!(vgic_gicr_read64(&v3, 0, VGIC_GICR_TYPER) & BIT(4)));
        assert((vgic_gicr_read64(&v3, 2, VGIC_GICR_TYPER) >> 32) == 0x00040100);

        // gicr_frame_split: the window offset names a vCPU and an offset inside its 0x20000 frame.
        assert(vgic_gicr_frame(0x40008, 3, &c, &o) && c == 2 && o == 8);
        assert(vgic_gicr_frame(0x0, 3, &c, &o) && c == 0 && o == 0);
        assert(vgic_gicr_frame(0x3ffff, 3, &c, &o) && c == 1 && o == 0x1ffff);
        assert(vgic_gicr_frame(0x5ffff, 3, &c, &o) && c == 2 && o == 0x1ffff);
        assert(!vgic_gicr_frame(0x60000, 3, &c, &o));
        assert(!vgic_gicr_frame(0x20000, 1, &c, &o));
        assert(!vgic_gicr_frame(0x0, 0, &c, &o));
        assert(!vgic_gicr_frame(0xffffffffu, 3, &c, &o));
    }

    // Every recorded effect was consumed by an assertion above.
    events_consumed();

    puts("virtual GICv3 host prototype tests OK");
    return 0;
}

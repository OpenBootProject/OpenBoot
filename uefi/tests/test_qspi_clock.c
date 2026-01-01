// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <PiDxe.h>
#include <Library/OpenBootQspiLib.h>
#include "../../openboot/src/edk2_handoff.h"
#include "qspi_mock.h"

int boot_cpu_idx;
UINT32 read32(UINT64 address) { (void)address; assert(0); return 0; }
u64 smp_get_release_addr(int cpu) { (void)cpu; assert(0); return 0; }
u64 smp_get_mpidr(int cpu) { (void)cpu; assert(0); return 0; }

VOID *EFIAPI ZeroMem(VOID *Buffer, UINTN Length) { return memset(Buffer, 0, Length); }
VOID *EFIAPI CopyMem(VOID *Dest, CONST VOID *Src, UINTN Length) { return memmove(Dest, Src, Length); }
UINTN EFIAPI MicroSecondDelay(UINTN MicroSeconds) { return MicroSeconds; }

// ---------------------------------------------------------------------------
// Synthetic ADT builder (little-endian, matching edk2_handoff.c parser).
// ---------------------------------------------------------------------------

typedef struct {
    UINT8  *Data;
    UINTN  Size;
    UINTN  Capacity;
    UINTN  OpenChildren[8];
    UINTN  Depth;
} ADT_BUILDER;

static void builder_put(ADT_BUILDER *b, CONST VOID *data, UINTN size)
{
    assert(b->Size + size <= b->Capacity);
    memcpy(b->Data + b->Size, data, size);
    b->Size += size;
}

static void builder_u32(ADT_BUILDER *b, UINT32 value)
{
    builder_put(b, &value, sizeof(value));
}

static void builder_prop(ADT_BUILDER *b, CONST char *name, CONST void *value, UINT32 length)
{
    char padded[32];
    UINT32 aligned = (length + 3) & ~3U;
    UINT32 zero = 0;
    memset(padded, 0, sizeof(padded));
    memcpy(padded, name, strlen(name));
    builder_put(b, padded, sizeof(padded));
    builder_u32(b, length);
    builder_put(b, value, length);
    if (aligned != length)
        builder_put(b, &zero, aligned - length);
}

static void builder_begin_node(ADT_BUILDER *b, CONST char *name)
{
    assert(b->Depth < 8);
    // Reserve the property/child count words; the counts are patched below.
    b->OpenChildren[b->Depth++] = b->Size;
    builder_u32(b, 0);
    builder_u32(b, 0);
    builder_prop(b, "name", name, (UINT32)strlen(name) + 1);
}

static void builder_prop_count(ADT_BUILDER *b, UINTN count)
{
    UINT32 at = (UINT32)b->OpenChildren[b->Depth - 1];
    assert(count <= 0xFFFFFFFFU);
    memcpy(b->Data + at, &count, sizeof(UINT32));
}

static void builder_end_node(ADT_BUILDER *b, UINTN children)
{
    UINT32 at = (UINT32)(b->OpenChildren[--b->Depth] + 4);
    assert(children <= 0xFFFFFFFFU);
    memcpy(b->Data + at, &children, sizeof(UINT32));
}

#define ADT_FREQ_COUNT 267
#define ADT_QSPI_CLOCK_ID 0x1b8
#define ADT_UART_CLOCK_ID 0x1c9

static UINT8 adt_blob[8192];
static UINT32 adt_freqs[ADT_FREQ_COUNT];
static UINT32 adt_markers[ADT_FREQ_COUNT];

typedef struct {
    UINT32 clock_id;
    UINT32 freq_hz;
    UINT8  reg_period_ns;
    UINTN  reg_length;
    BOOLEAN with_freqs;
    BOOLEAN with_markers;
    BOOLEAN with_clock_ids;
    BOOLEAN with_reg;
} CLOCK_ADT_LAYOUT;

static void build_clock_adt(const CLOCK_ADT_LAYOUT *layout)
{
    ADT_BUILDER builder = { adt_blob, 0, sizeof(adt_blob), {0}, 0 };
    ADT_BUILDER *b = &builder;
    UINT8 reg[32];

    memset(adt_freqs, 0, sizeof(adt_freqs));
    memset(adt_markers, 0, sizeof(adt_markers));
    memset(reg, 0, sizeof(reg));
    adt_freqs[ADT_QSPI_CLOCK_ID - 0x100] = layout->freq_hz;
    adt_markers[ADT_QSPI_CLOCK_ID - 0x100] = 2;     // nclk
    adt_markers[ADT_UART_CLOCK_ID - 0x100] = 1;     // pclk
    reg[4] = layout->reg_period_ns;

    builder_begin_node(b, "device-tree");
    builder_prop_count(b, 1); // "name"
    {
        builder_begin_node(b, "arm-io");
        builder_prop_count(b, 1 + (UINTN)layout->with_freqs + (UINTN)layout->with_markers);
        if (layout->with_freqs)
            builder_prop(b, "clock-frequencies", adt_freqs, sizeof(adt_freqs));
        if (layout->with_markers)
            builder_prop(b, "clock-frequencies-nclk", adt_markers, sizeof(adt_markers));
        {
            builder_begin_node(b, "qspi");
            builder_prop_count(b, 1 + (UINTN)layout->with_clock_ids);
            if (layout->with_clock_ids)
                builder_prop(b, "clock-ids", &layout->clock_id, sizeof(layout->clock_id));
            {
                builder_begin_node(b, "spinor");
                builder_prop_count(b, 1 + (UINTN)layout->with_reg);
                if (layout->with_reg)
                    builder_prop(b, "reg", reg, (UINT32)layout->reg_length);
                builder_end_node(b, 0);
            }
            builder_end_node(b, 1);
        }
        builder_end_node(b, 1);
    }
    builder_end_node(b, 1);
}

static void expect_clocks(const CLOCK_ADT_LAYOUT *layout, BOOLEAN valid,
                          UINT32 nclk_hz, UINT32 period_ns, UINT32 spi_hz)
{
    UINT32 hz = 1, period = 1, clock = 1;
    BOOLEAN ok;

    build_clock_adt(layout);
    ok = edk2_nvstore_clocks_from_adt(adt_blob, sizeof(adt_blob), &hz, &period, &clock);
    assert(ok == valid);
    if (valid) {
        assert(hz == nclk_hz && period == period_ns && clock == spi_hz);
    } else {
        assert(hz == 0 && period == 0 && clock == 0);
    }
}

static void test_adt_derivation(void)
{
    static const CLOCK_ADT_LAYOUT golden = {
        ADT_QSPI_CLOCK_ID, 405000000, 25, 32, TRUE, TRUE, TRUE, TRUE
    };
    CLOCK_ADT_LAYOUT layout;

    // Golden values from the M5 reference notes (uefi/notes/qspi-clocks.md):
    // clock-id 0x1b8 - base 0x100 = 184, marker nclk (2), 405 MHz; spinor
    // reg word0 byte 4 = 25 ns -> 40 MHz requested SCLK.
    expect_clocks(&golden, TRUE, 405000000, 25, 40000000);

    // Absent clock-frequencies / markers / clock-ids / reg: fail closed.
    layout = golden; layout.with_freqs = FALSE;
    expect_clocks(&layout, FALSE, 0, 0, 0);
    layout = golden; layout.with_markers = FALSE;
    expect_clocks(&layout, FALSE, 0, 0, 0);
    layout = golden; layout.with_clock_ids = FALSE;
    expect_clocks(&layout, FALSE, 0, 0, 0);
    layout = golden; layout.with_reg = FALSE;
    expect_clocks(&layout, FALSE, 0, 0, 0);

    // reg shorter than the driver's 0x20-byte "reg too short" bound.
    layout = golden; layout.reg_length = 16;
    expect_clocks(&layout, FALSE, 0, 0, 0);

    // Zero period (reg byte 4 == 0) is not a usable SCLK target.
    layout = golden; layout.reg_period_ns = 0;
    expect_clocks(&layout, FALSE, 0, 0, 0);

    // uart's clock-id 0x1c9 maps to a pclk (marker 1) entry, not nclk.
    layout = golden; layout.clock_id = ADT_UART_CLOCK_ID;
    expect_clocks(&layout, FALSE, 0, 0, 0);

    // A clock-id with no named entry at all.
    layout = golden; layout.clock_id = 0x1bf; // sep
    expect_clocks(&layout, FALSE, 0, 0, 0);

    // validSPIConfig range: a 25 ns target against a 24 MHz nclk (period
    // 42 ns) is below 2 * nclkPeriod and must be rejected.
    layout = golden; layout.freq_hz = 24000000;
    expect_clocks(&layout, FALSE, 0, 0, 0);
}

// ---------------------------------------------------------------------------
// Consumer side: OpenBootQspiLib divider programming on the mock controller.
// ---------------------------------------------------------------------------

static OPENBOOT_NVSTORE_EXTENSION extension;

static void mock_initialize(UINT32 flags, UINT32 nclk_hz, UINT32 period_ns, UINT32 spi_hz)
{
    QspiMockReset();
    memset(&extension, 0, sizeof(extension));
    extension.ControllerPBase = QspiMockPBase();
    extension.ControllerCBase = QspiMockCBase();
    extension.VariableBase = 0x2000;
    extension.VariableSize = 0x10000;
    extension.FtwWorkingBase = 0x12000;
    extension.FtwWorkingSize = 0x1000;
    extension.FtwSpareBase = 0x13000;
    extension.FtwSpareSize = 0x10000;
    extension.EraseSize = 0x1000;
    extension.Flags = flags;
    extension.JedecId = 0xC88317;
    extension.SectorCount = 2048;
    extension.PageSize = 256;
    extension.BlockEraseSize = 0x10000;
    extension.NclkHz = nclk_hz;
    extension.SpiClockPeriodNs = period_ns;
    extension.SpiClockHz = spi_hz;
}

static void test_consumer_clocks(void)
{
    UINT8 data[4] = {1, 2, 3, 4};
    UINT32 transactions;

    // observation primary hypothesis: nclk 405 MHz (clock-frequencies[184]) with a
    // 25 ns target period. nclkPeriod = ceil(1e9/405e6) = 3, divider =
    // ceil(25/3) - 1 = 8, SCLK = 405 MHz / 9 = 45 MHz.
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    405000000, 25, 40000000);
    assert(OpenBootQspiInitialize(&extension) == EFI_SUCCESS);
    assert(QspiMockClockDivider() == 8);

    // observation runner-up hypothesis (base 0x184): nclk 288 MHz, divider 6.
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    288000000, 25, 40000000);
    assert(OpenBootQspiInitialize(&extension) == EFI_SUCCESS);
    assert(QspiMockClockDivider() == 6);

    // Fail closed: CLOCK_CONFIGURED with missing or inconsistent fields must
    // refuse to initialize, so no write path opens.
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    0, 25, 40000000);
    assert(OpenBootQspiInitialize(&extension) == EFI_INVALID_PARAMETER);
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    405000000, 0, 0);
    assert(OpenBootQspiInitialize(&extension) == EFI_INVALID_PARAMETER);
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    405000000, 25, 39000000);
    assert(OpenBootQspiInitialize(&extension) == EFI_INVALID_PARAMETER);
    // 5 ns period against a 3 ns nclk period breaks 2 * nclkPeriod <= period.
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    405000000, 5, 200000000);
    assert(OpenBootQspiInitialize(&extension) == EFI_INVALID_PARAMETER);
    // 2000 ns exceeds 256 * nclkPeriod (768).
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE | OPENBOOT_NVSTORE_CLOCK_CONFIGURED,
                    405000000, 2000, 500000);
    assert(OpenBootQspiInitialize(&extension) == EFI_INVALID_PARAMETER);

    // Without CLOCK_CONFIGURED the divider is never touched and writes stay
    // EFI_WRITE_PROTECTED even with WRITE_ENABLE set.
    mock_initialize(OPENBOOT_NVSTORE_WRITE_ENABLE, 0, 0, 0);
    assert(OpenBootQspiInitialize(&extension) == EFI_SUCCESS);
    assert(QspiMockClockDivider() == 0);
    transactions = QspiMockTransactionCount();
    assert(OpenBootQspiWrite(&extension, 0x3000, data, sizeof(data)) == EFI_WRITE_PROTECTED);
    assert(OpenBootQspiErase(&extension, 0x3000) == EFI_WRITE_PROTECTED);
    assert(QspiMockTransactionCount() == transactions);
}

int main(void)
{
    test_adt_derivation();
    test_consumer_clocks();
    puts("OpenBoot QSPI clock tests OK");
    return 0;
}

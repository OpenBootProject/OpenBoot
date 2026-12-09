// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <Library/OpenBootHandoffLib.h>
#include <Protocol/GraphicsOutput.h>
#include "agx_ext.h"

/* nothing here links the stage-1 producer; edk2_handoff.h only supplies the header */

static unsigned crc32_openboot(unsigned crc, const unsigned char *data, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static void agx_ext_layout_is_200_bytes_with_fixed_offsets(void)
{
    assert(sizeof(OPENBOOT_AGX_EXTENSION) == 200);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, Version) == 16);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, Flags) == 20);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, GpuBase) == 24);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, GpuSize) == 32);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, IntidOutbox) == 40);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, IntidDrain) == 52);
    assert(OFFSET_OF(OPENBOOT_AGX_EXTENSION, Region) == 56);
    assert(OPENBOOT_EXT_AGX == 18U && OPENBOOT_AGX_REGIONS == 9U);
}

static void fixture(u64 base[9], u64 size[9])
{
    memset(base, 0, 9 * sizeof(u64));
    memset(size, 0, 9 * sizeof(u64));
    base[0] = 0x10bfff20000ULL; size[0] = 0x4000;   /* handoff */
    base[1] = 0x10bfff28000ULL; size[1] = 0x80000;  /* shared */
    base[2] = 0x10bfff24000ULL; size[2] = 0x4000;   /* shared-l2 */
    base[3] = 0x10bfffa8000ULL; size[3] = 0x4000;   /* gpu-region */
    base[4] = 0x100024f4000ULL; size[4] = 0xc0000;  /* gfx-data */
    base[7] = 0x100025bc000ULL; size[7] = 0xb4000;  /* gfx1-data */
}

static void agx_ext_fill_copies_the_macos_fixture(void)
{
    u64 base[9], size[9];
    OPENBOOT_AGX_EXTENSION e;

    fixture(base, size);
    base[8] = 0x1234; size[8] = 0x77; /* a VA: copied as is, no alignment rule */
    memset(&e, 0xa5, sizeof(e));
    assert(agx_ext_fill(&e, base, size, OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT) == 0);
    assert(e.Header.Type == 18 && e.Header.Size == 200 && e.Header.Reserved == 0);
    assert(e.Version == 1 && e.Flags == OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT);
    assert(e.GpuBase == 0x2300000000ULL && e.GpuSize == 0x3fdc000ULL);
    assert(e.IntidOutbox == 140 && e.IntidMcw == 141 && e.IntidSapt == 142 && e.IntidDrain == 0);
    for (unsigned i = 0; i < 9; i++) {
        assert(e.Region[i][0] == base[i]);
        assert(e.Region[i][1] == size[i]);
    }
    assert(e.Region[0][0] == 0x10bfff20000ULL && e.Region[7][1] == 0xb4000);
    assert(e.Region[5][0] == 0 && e.Region[5][1] == 0 && e.Region[6][1] == 0); /* absent stays 0/0 */
}

static void agx_ext_fill_rejects_misaligned_dram_regions(void)
{
    u64 base[9], size[9];
    OPENBOOT_AGX_EXTENSION e;

    fixture(base, size);
    assert(agx_ext_fill(NULL, base, size, 0) == -1);
    assert(agx_ext_fill(&e, NULL, size, 0) == -1);
    assert(agx_ext_fill(&e, base, NULL, 0) == -1);
    for (unsigned i = 0; i < 8; i++) {
        fixture(base, size);
        base[i] += 0x1000;
        memset(&e, 0x5a, sizeof(e));
        assert(agx_ext_fill(&e, base, size, 0) == -2);
        assert(e.Header.Type == 0x5a5a5a5aU); /* nothing written on refusal */
        fixture(base, size);
        size[i] += 0x1000;
        assert(agx_ext_fill(&e, base, size, 0) == -2);
    }
    fixture(base, size);
    base[8] = 0x1; size[8] = 0x3; /* VA entry is exempt */
    assert(agx_ext_fill(&e, base, size, 0) == 0);
    assert(agx_ext_fill(&e, base, size, 0x4) == -3);
    /* DRAIN_ROW_LIVE would need IntidDrain != 0 (Ruling D-7: 143, row disabled until ring readiness is proven); refused, nothing written */
    memset(&e, 0x5a, sizeof(e));
    assert(agx_ext_fill(&e, base, size, OPENBOOT_AGX_FLAG_DRAIN_ROW_LIVE) == -3);
    assert(e.Header.Type == 0x5a5a5a5aU);
}

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_AGX_EXTENSION Agx;
    unsigned char Spare[8];
} with_agx;

static void seal_agx(void)
{
    unsigned char *b = (unsigned char *)&with_agx;
    with_agx.Core.HandoffCrc32 = 0;
    with_agx.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, b, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_agx.Core.HandoffCrc32 = crc32_openboot(with_agx.Core.HandoffCrc32, b + sizeof(with_agx.Core),
                                                with_agx.Core.TotalSize - sizeof(with_agx.Core));
}

static void handoff_validate_accepts_a_handoff_with_an_agx_record(void)
{
    OPENBOOT_UEFI_HANDOFF *h = &with_agx.Core;
    u64 base[9], size[9];

    memset(&with_agx, 0, sizeof(with_agx));
    h->Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    h->Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    h->HeaderSize = sizeof(*h);
    h->TotalSize = sizeof(with_agx) - sizeof(with_agx.Spare);
    h->FirmwareBase = 0x100000000ULL;
    h->FirmwareSize = 0x800000;
    h->FvBase = h->FirmwareBase + 0x20000;
    h->FvSize = 0x7e0000;
    h->SystemMemoryBase = h->FirmwareBase;
    h->SystemMemorySize = 0x4000000;
    h->UefiMemoryBase = h->FirmwareBase + 0x800000;
    h->UefiMemorySize = 0x2000000;
    h->StackBase = h->UefiMemoryBase + 0x1000000;
    h->StackSize = 0x10000;
    fixture(base, size);
    assert(agx_ext_fill(&with_agx.Agx, base, size, OPENBOOT_AGX_FLAG_REGIONS_FROM_ADT) == 0);
    seal_agx();
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(h, OPENBOOT_EXT_AGX) == &with_agx.Agx.Header);

    with_agx.Agx.Header.Size = 192; /* wrong record size is refused */
    seal_agx();
    assert(OpenBootHandoffValidate(h) == EFI_INVALID_PARAMETER);

    /* only the exact-size check catches this: 8 spare bytes make a 208-byte record walk cleanly */
    with_agx.Agx.Header.Size = sizeof(with_agx.Agx) + sizeof(with_agx.Spare);
    h->TotalSize = sizeof(with_agx);
    seal_agx();
    assert(OpenBootHandoffValidate(h) == EFI_INVALID_PARAMETER);
}

/* task H: the type 29 record */
/* the flip argument exists only in an OB_DCP_FLIP image's agx_ext.c (EDK2_HANDOFF_DCP_FLIP); run_agx.sh builds this test both ways */
#ifdef EDK2_HANDOFF_DCP_FLIP
#define FLIP(x) , x
#else
#define FLIP(x)
#endif

static void agx_guest_ext_layout_and_fill(void)
{
    OPENBOOT_AGX_GUEST_EXTENSION e;

    assert(sizeof(OPENBOOT_AGX_GUEST_EXTENSION) == 64);
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, Version) == 16);
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, Flags) == 20);
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, Gfx1SharedRoBase) == 24);
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, Gfx1SharedRoSize) == 32);
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, Fw1IntidCount) == 40);
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, Fw1Intid) == 44);
    assert(OPENBOOT_EXT_AGX_GUEST == 29U && OPENBOOT_EXT_AGX_GUEST != OPENBOOT_EXT_AGX);
    /* the pair only */
    assert(agx_guest_ext_fill(&e, true, 0x10002670000ULL, 0x8000, false FLIP(0)) == 0);
    assert(e.Header.Type == OPENBOOT_EXT_AGX_GUEST && e.Header.Size == 64 && e.Version == OPENBOOT_AGX_GUEST_VERSION);
    assert(e.Flags == OPENBOOT_AGX_GUEST_F_GFX1_RO && e.Gfx1SharedRoBase == 0x10002670000ULL && e.Gfx1SharedRoSize == 0x8000);
    assert(e.Fw1IntidCount == 0 && e.Fw1Intid[0] == 0 && e.FlipIntid == 0);
    /* the INTIDs only */
    assert(agx_guest_ext_fill(&e, false, 0, 0, true FLIP(0)) == 0);
    assert(e.Flags == OPENBOOT_AGX_GUEST_F_FW1_IRQ && e.Fw1IntidCount == 4 && e.Gfx1SharedRoBase == 0 && e.Gfx1SharedRoSize == 0);
    for (unsigned i = 0; i < 4; i++)
        assert(e.Fw1Intid[i] == 144 + i);
    /* both */
    assert(agx_guest_ext_fill(&e, true, 0x4000, 0x4000, true FLIP(0)) == 0);
    assert(e.Flags == (OPENBOOT_AGX_GUEST_F_GFX1_RO | OPENBOOT_AGX_GUEST_F_FW1_IRQ));
    /* nothing asked: no record, the struct zeroed */
    memset(&e, 0x5a, sizeof e);
    assert(agx_guest_ext_fill(&e, false, 0x4000, 0x4000, false FLIP(0)) == AGX_GUEST_EXT_NOTHING);
    assert(e.Header.Type == 0 && e.Flags == 0);
    /* refusals: misaligned, empty, wrapping pair; NULL */
    assert(agx_guest_ext_fill(&e, true, 0x4001, 0x4000, false FLIP(0)) == -2);
    assert(agx_guest_ext_fill(&e, true, 0x4000, 0x4001, false FLIP(0)) == -2);
    assert(agx_guest_ext_fill(&e, true, 0x4000, 0, false FLIP(0)) == -2);
    assert(agx_guest_ext_fill(&e, true, 0xFFFFFFFFFFFFC000ULL, 0x8000, false FLIP(0)) == -2);
    assert(e.Header.Type == 0);
    assert(agx_guest_ext_fill(NULL, true, 0x4000, 0x4000, false FLIP(0)) == -1);
#ifdef EDK2_HANDOFF_DCP_FLIP
    /* OB_DCP_FLIP: the flip SPI alone makes a record; with the others it is added */
    assert(agx_guest_ext_fill(&e, false, 0, 0, false, 148) == 0);
    assert(e.Flags == OPENBOOT_AGX_GUEST_F_DCP_FLIP && e.FlipIntid == 148 && e.Fw1IntidCount == 0 && e.Gfx1SharedRoSize == 0);
    assert(agx_guest_ext_fill(&e, true, 0x4000, 0x4000, true, 148) == 0);
    assert(e.Flags == (OPENBOOT_AGX_GUEST_F_GFX1_RO | OPENBOOT_AGX_GUEST_F_FW1_IRQ | OPENBOOT_AGX_GUEST_F_DCP_FLIP) && e.FlipIntid == 148);
#endif
    assert(OFFSET_OF(OPENBOOT_AGX_GUEST_EXTENSION, FlipIntid) == 60);
}

static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_AGX_GUEST_EXTENSION Guest;
} with_guest;

static void handoff_validate_checks_the_type_29_record_size(void)
{
    OPENBOOT_UEFI_HANDOFF *h = &with_guest.Core;

    memset(&with_guest, 0, sizeof(with_guest));
    h->Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    h->Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    h->HeaderSize = sizeof(*h);
    h->TotalSize = sizeof(with_guest);
    h->FirmwareBase = 0x100000000ULL;
    h->FirmwareSize = 0x800000;
    h->FvBase = h->FirmwareBase + 0x20000;
    h->FvSize = 0x7e0000;
    h->SystemMemoryBase = h->FirmwareBase;
    h->SystemMemorySize = 0x4000000;
    h->UefiMemoryBase = h->FirmwareBase + 0x800000;
    h->UefiMemorySize = 0x2000000;
    h->StackBase = h->UefiMemoryBase + 0x1000000;
    h->StackSize = 0x10000;
    assert(agx_guest_ext_fill(&with_guest.Guest, true, 0x10002670000ULL, 0x8000, true FLIP(0)) == 0);
#define SEAL() do { unsigned char *b_ = (unsigned char *)&with_guest; h->HandoffCrc32 = 0; \
    h->HandoffCrc32 = crc32_openboot(0xffffffffU, b_, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32)); \
    h->HandoffCrc32 = crc32_openboot(h->HandoffCrc32, b_ + sizeof(with_guest.Core), h->TotalSize - sizeof(with_guest.Core)); } while (0)
    SEAL();
    assert(OpenBootHandoffValidate(h) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(h, OPENBOOT_EXT_AGX_GUEST) == &with_guest.Guest.Header);
    with_guest.Guest.Header.Size = 56; /* a wrong record size is refused */
    SEAL();
    assert(OpenBootHandoffValidate(h) == EFI_INVALID_PARAMETER);
    with_guest.Guest.Header.Size = 64;
    with_guest.Guest.Header.Type = 30; /* an unknown type is refused (an older FD does the same with 29) */
    SEAL();
    assert(OpenBootHandoffValidate(h) == EFI_INVALID_PARAMETER);
#undef SEAL
}

int main(void)
{
    agx_ext_layout_is_200_bytes_with_fixed_offsets();
    agx_ext_fill_copies_the_macos_fixture();
    agx_ext_fill_rejects_misaligned_dram_regions();
    handoff_validate_accepts_a_handoff_with_an_agx_record();
    agx_guest_ext_layout_and_fill();
    handoff_validate_checks_the_type_29_record_size();
    puts("test_agx_ext: ALL PASS");
    return 0;
}

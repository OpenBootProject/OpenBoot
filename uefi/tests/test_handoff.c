// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include <assert.h>
#include <stdio.h>
#include <string.h>
#include <Library/OpenBootHandoffLib.h>
#include <Protocol/GraphicsOutput.h>

static OPENBOOT_UEFI_HANDOFF handoff;

static unsigned crc32_openboot(unsigned crc, const unsigned char *data, unsigned size)
{
    for (unsigned i = 0; i < size; i++) {
        crc ^= data[i];
        for (unsigned bit = 0; bit < 8; bit++)
            crc = (crc >> 1) ^ (0xedb88320U & (0U - (crc & 1U)));
    }
    return ~crc;
}

static void seal(void)
{
    handoff.HandoffCrc32 = 0;
    handoff.HandoffCrc32 = crc32_openboot(0xffffffffU, (const unsigned char *)&handoff,
                                         OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
}

static void valid(void)
{
    memset(&handoff, 0, sizeof(handoff));
    handoff.Signature = OPENBOOT_UEFI_HANDOFF_SIGNATURE;
    handoff.Version = OPENBOOT_UEFI_HANDOFF_VERSION;
    handoff.HeaderSize = sizeof(handoff);
    handoff.TotalSize = sizeof(handoff);
    handoff.FirmwareBase = 0x100000000ULL;
    handoff.FirmwareSize = 0x800000;
    handoff.FvBase = handoff.FirmwareBase + 0x20000;
    handoff.FvSize = 0x7e0000;
    handoff.SystemMemoryBase = handoff.FirmwareBase;
    handoff.SystemMemorySize = 0x4000000;
    handoff.UefiMemoryBase = handoff.FirmwareBase + 0x800000;
    handoff.UefiMemorySize = 0x2000000;
    handoff.StackBase = handoff.UefiMemoryBase + 0x1000000;
    handoff.StackSize = 0x10000;
    handoff.Flags = OPENBOOT_HANDOFF_HAS_FRAME_BUFFER | OPENBOOT_HANDOFF_HAS_AIC |
                    OPENBOOT_HANDOFF_HAS_STORAGE;
    handoff.FrameBufferBase = 0x200000000ULL;
    handoff.FrameBufferSize = 1920 * 1080 * 4;
    handoff.FrameBufferWidth = 1920;
    handoff.FrameBufferHeight = 1080;
    handoff.FrameBufferStride = 1920 * 4;
    handoff.PixelFormat = PixelBlueGreenRedReserved8BitPerColor;
    handoff.AicBase = 0x280400000ULL;
    handoff.AicSize = 0x1cc000;
    handoff.AicIackOffset = 0x2004;
    handoff.AicMaskSetOffset = 0x14400;
    handoff.AicMaskClearOffset = 0x14600;
    handoff.AicMaskSetStride = 0x4a00;
    handoff.AicMaskClearStride = 0x4a00;
    handoff.AicIrqsPerDie = 2048;
    handoff.AicDieCount = 1;
    handoff.AicTimerIrq = 30;
    handoff.StorageRead = 0x12345000;
    handoff.StorageBlockCount = 4096;
    handoff.StorageMaxTransferBlocks = 16;
    handoff.StorageBlockSize = 512;
    handoff.StorageFlags = OPENBOOT_STORAGE_REMOVABLE | OPENBOOT_STORAGE_READ_ONLY;
    seal();
}

/* The header followed by one EXT_EL2 record, the way the producer writes it under the HVC conduit. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_EL2_EXTENSION El2;
} with_el2;

static void seal_el2(void)
{
    unsigned char *base = (unsigned char *)&with_el2;

    with_el2.Core.HandoffCrc32 = 0;
    with_el2.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_el2.Core.HandoffCrc32 = crc32_openboot(with_el2.Core.HandoffCrc32, base + sizeof(with_el2.Core),
                                                with_el2.Core.TotalSize - sizeof(with_el2.Core));
}

static void valid_el2(void)
{
    valid();
    with_el2.Core = handoff;
    with_el2.Core.Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    with_el2.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    with_el2.Core.PsciVersion = 0x00010001U;
    with_el2.Core.TotalSize = sizeof(with_el2);
    with_el2.El2.Header.Type = OPENBOOT_EXT_EL2;
    with_el2.El2.Header.Size = sizeof(with_el2.El2);
    with_el2.El2.Header.Reserved = 0;
    with_el2.El2.Version = OPENBOOT_EL2_VERSION;
    with_el2.El2.Flags = OPENBOOT_EL2_GUEST_CNTP_FIQ | OPENBOOT_EL2_PC_SAMPLER;
    with_el2.El2.FiqDoneFid = 0xC6000001U;
    with_el2.El2.Reserved = 0;
    seal_el2();
}

/* The header followed by one EXT_VXHCI record, the way the producer writes it next to EXT_EL2 (HVC conduit). */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_VXHCI_EXTENSION Vx;
} with_vx;

static void seal_vx(void)
{
    unsigned char *base = (unsigned char *)&with_vx;

    with_vx.Core.HandoffCrc32 = 0;
    with_vx.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                               OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_vx.Core.HandoffCrc32 = crc32_openboot(with_vx.Core.HandoffCrc32, base + sizeof(with_vx.Core),
                                               with_vx.Core.TotalSize - sizeof(with_vx.Core));
}

static void valid_vx(void)
{
    valid();
    memset(&with_vx, 0, sizeof(with_vx));
    with_vx.Core = handoff;
    with_vx.Core.Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    with_vx.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    with_vx.Core.PsciVersion = 0x00010001U;
    with_vx.Core.TotalSize = sizeof(with_vx);
    with_vx.Vx.Header.Type = OPENBOOT_EXT_VXHCI;
    with_vx.Vx.Header.Size = sizeof(with_vx.Vx);
    with_vx.Vx.Version = OPENBOOT_VXHCI_VERSION;
    with_vx.Vx.Intid = 96;
    with_vx.Vx.Base = 0x1F001000000ULL;
    with_vx.Vx.Size = 0x10000;
    seal_vx();
}

static void vxhci_refused(void)
{
    seal_vx();
    assert(OpenBootHandoffValidate(&with_vx.Core) == EFI_INVALID_PARAMETER);
}

/* The header followed by one EXT_VANS record, the way the producer writes it next to EXT_EL2 (HVC conduit): no EXT_NVME, no EXT_ANS_START. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_VANS_EXTENSION Vans;
} with_vans;

static void seal_vans(void)
{
    unsigned char *base = (unsigned char *)&with_vans;

    with_vans.Core.HandoffCrc32 = 0;
    with_vans.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                 OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_vans.Core.HandoffCrc32 = crc32_openboot(with_vans.Core.HandoffCrc32, base + sizeof(with_vans.Core),
                                                 with_vans.Core.TotalSize - sizeof(with_vans.Core));
}

static void valid_vans(void)
{
    valid();
    memset(&with_vans, 0, sizeof(with_vans));
    with_vans.Core = handoff;
    with_vans.Core.Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    with_vans.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    with_vans.Core.PsciVersion = 0x00010001U;
    with_vans.Core.TotalSize = sizeof(with_vans);
    with_vans.Vans.Header.Type = OPENBOOT_EXT_VANS;
    with_vans.Vans.Header.Size = sizeof(with_vans.Vans);
    with_vans.Vans.Base = 0x1F001100000ULL;
    with_vans.Vans.Size = 0x40000;
    with_vans.Vans.Intid = 97;
    with_vans.Vans.Cca = 1;
    seal_vans();
}

static void vans_refused(void)
{
    seal_vans();
    assert(OpenBootHandoffValidate(&with_vans.Core) == EFI_INVALID_PARAMETER);
}

/* vans_record_round_trips: the record the producer writes validates and is found by type; with it the NVME and ANS_START records are absent */
static void vans_record_round_trips(void)
{
    valid_vans();
    assert(OpenBootHandoffValidate(&with_vans.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_vans.Core, OPENBOOT_EXT_VANS) == &with_vans.Vans.Header);
    assert(with_vans.Vans.Base == 0x1F001100000ULL && with_vans.Vans.Size == 0x40000 && with_vans.Vans.Intid == 97 && with_vans.Vans.Cca == 1);
    assert(OpenBootHandoffFindExtension(&with_vans.Core, OPENBOOT_EXT_NVME) == NULL);
    assert(OpenBootHandoffFindExtension(&with_vans.Core, OPENBOOT_EXT_ANS_START) == NULL);

    valid_vans(); with_vans.Vans.Cca = 0; seal_vans();
    assert(OpenBootHandoffValidate(&with_vans.Core) == EFI_SUCCESS);
    valid_vans(); with_vans.Vans.Cca = 2; vans_refused();
    valid_vans(); with_vans.Vans.Reserved = 1; vans_refused();
    valid_vans(); with_vans.Vans.Size = 0x10000; vans_refused();
    valid_vans(); with_vans.Vans.Base = 0; vans_refused();
    valid_vans(); with_vans.Vans.Base = 0x1F001100800ULL; vans_refused();
    valid_vans(); with_vans.Vans.Base = with_vans.Core.SystemMemoryBase + 0x1000; vans_refused();
    valid_vans(); with_vans.Vans.Intid = 31; vans_refused();
    valid_vans(); with_vans.Vans.Intid = 1020; vans_refused();
    valid_vans(); with_vans.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_NONE; vans_refused();
}

/* The EXT_NVME record, with and without NATIVE (the guest-owned ANS), after the HVC conduit and the EXT_VANS rules. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_NVME_EXTENSION Nvme;
    OPENBOOT_VANS_EXTENSION Vans;
} with_nvme;

static void seal_nvme(void)
{
    unsigned char *base = (unsigned char *)&with_nvme;

    with_nvme.Core.HandoffCrc32 = 0;
    with_nvme.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                 OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_nvme.Core.HandoffCrc32 = crc32_openboot(with_nvme.Core.HandoffCrc32, base + sizeof(with_nvme.Core),
                                                 with_nvme.Core.TotalSize - sizeof(with_nvme.Core));
}

static void valid_nvme(unsigned flags)
{
    valid();
    memset(&with_nvme, 0, sizeof(with_nvme));
    with_nvme.Core = handoff;
    with_nvme.Core.Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    with_nvme.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    with_nvme.Core.PsciVersion = 0x00010001U;
    with_nvme.Core.TotalSize = sizeof(with_nvme.Core) + sizeof(with_nvme.Nvme);
    with_nvme.Nvme.Header.Type = OPENBOOT_EXT_NVME;
    with_nvme.Nvme.Header.Size = sizeof(with_nvme.Nvme);
    with_nvme.Nvme.NvmeBase = 0x45dcc0000ULL;
    with_nvme.Nvme.NvmeSize = 0x20000;
    with_nvme.Nvme.SartBase = 0x41dc50000ULL;
    with_nvme.Nvme.SartSize = 0x1000;
    with_nvme.Nvme.AscBase = 0x419600000ULL;
    with_nvme.Nvme.AscSize = 0x8000;
    with_nvme.Nvme.SartVersion = 4;
    with_nvme.Nvme.SartEntries = 8;
    with_nvme.Nvme.QueueEntries = 16;
    with_nvme.Nvme.Flags = flags;
    seal_nvme();
}

static void nvme_refused(void)
{
    seal_nvme();
    assert(OpenBootHandoffValidate(&with_nvme.Core) == EFI_INVALID_PARAMETER);
}

static void nvme_accepted(void)
{
    seal_nvme();
    assert(OpenBootHandoffValidate(&with_nvme.Core) == EFI_SUCCESS);
}

static void nvme_native_flags_validated(void)
{
    const unsigned native = OPENBOOT_NVME_F_NATIVE;

    /* Flags == 0 is the record as it always was, with or without the HVC conduit */
    valid_nvme(0); assert(OpenBootHandoffValidate(&with_nvme.Core) == EFI_SUCCESS);
    valid_nvme(0); with_nvme.Core.Flags &= ~OPENBOOT_HANDOFF_HAS_PSCI; with_nvme.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_NONE;
    with_nvme.Core.PsciVersion = 0; nvme_accepted();

    /* bits outside OPENBOOT_NVME_F_KNOWN; CCA and an INTID need NATIVE */
    valid_nvme(0); with_nvme.Nvme.Flags = BIT2; nvme_refused();
    valid_nvme(native); with_nvme.Nvme.Flags |= BIT15; nvme_refused();
    valid_nvme(OPENBOOT_NVME_F_CCA); nvme_refused();
    valid_nvme(97U << OPENBOOT_NVME_F_INTID_SHIFT); nvme_refused();

    /* NATIVE: no interrupt, CCA, and the INTID range 32..1019 */
    valid_nvme(native); assert(OpenBootHandoffValidate(&with_nvme.Core) == EFI_SUCCESS);
    valid_nvme(native | OPENBOOT_NVME_F_CCA); assert(OpenBootHandoffValidate(&with_nvme.Core) == EFI_SUCCESS);
    valid_nvme(native | (97U << OPENBOOT_NVME_F_INTID_SHIFT)); assert(OpenBootHandoffValidate(&with_nvme.Core) == EFI_SUCCESS);
    valid_nvme(native | (32U << OPENBOOT_NVME_F_INTID_SHIFT)); nvme_accepted();
    valid_nvme(native | (1019U << OPENBOOT_NVME_F_INTID_SHIFT)); nvme_accepted();
    valid_nvme(native | (31U << OPENBOOT_NVME_F_INTID_SHIFT)); nvme_refused();
    valid_nvme(native | (1U << OPENBOOT_NVME_F_INTID_SHIFT)); nvme_refused();
    valid_nvme(native | (1020U << OPENBOOT_NVME_F_INTID_SHIFT)); nvme_refused();
    valid_nvme(native | (0xFFFFU << OPENBOOT_NVME_F_INTID_SHIFT)); nvme_refused();

    /* NATIVE needs the HVC conduit (the EL2 launch) */
    valid_nvme(native); with_nvme.Core.Flags &= ~OPENBOOT_HANDOFF_HAS_PSCI; with_nvme.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_NONE;
    with_nvme.Core.PsciVersion = 0; nvme_refused();
    valid_nvme(native); with_nvme.Core.PsciConduit = 2U; nvme_refused();

    /* NATIVE never next to a vANS record, in either order */
    valid_nvme(native);
    with_nvme.Core.TotalSize = sizeof(with_nvme);
    with_nvme.Vans.Header.Type = OPENBOOT_EXT_VANS;
    with_nvme.Vans.Header.Size = sizeof(with_nvme.Vans);
    with_nvme.Vans.Base = 0x1F001100000ULL;
    with_nvme.Vans.Size = OPENBOOT_VANS_SIZE;
    with_nvme.Vans.Intid = 97;
    with_nvme.Vans.Cca = 1;
    nvme_refused();
    with_nvme.Nvme.Flags = 0;                                    /* the same pair without NATIVE is not this rule's business */
    nvme_accepted();

    /* the info page must not overlap SystemMemory (it ends where DRAM starts: no overlap) */
    valid_nvme(native);
    with_nvme.Core.SystemMemoryBase = OPENBOOT_NVME_NATIVE_INFO_BASE;
    with_nvme.Core.FirmwareBase = with_nvme.Core.SystemMemoryBase; with_nvme.Core.FvBase = with_nvme.Core.FirmwareBase + 0x20000;
    with_nvme.Core.UefiMemoryBase = with_nvme.Core.FirmwareBase + 0x800000;
    with_nvme.Core.StackBase = with_nvme.Core.UefiMemoryBase + 0x1000000;
    nvme_refused();
    with_nvme.Core.SystemMemoryBase -= with_nvme.Core.SystemMemorySize;   /* DRAM ends exactly at the info page */
    with_nvme.Core.FirmwareBase = with_nvme.Core.SystemMemoryBase; with_nvme.Core.FvBase = with_nvme.Core.FirmwareBase + 0x20000;
    with_nvme.Core.UefiMemoryBase = with_nvme.Core.FirmwareBase + 0x800000;
    with_nvme.Core.StackBase = with_nvme.Core.UefiMemoryBase + 0x1000000;
    nvme_accepted();
}

static void vxhci_record_validated(void)
{
    valid_vx();
    assert(OpenBootHandoffValidate(&with_vx.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_vx.Core, OPENBOOT_EXT_VXHCI) == &with_vx.Vx.Header);

    valid_vx(); with_vx.Vx.Version = 2; vxhci_refused();
    valid_vx(); with_vx.Vx.Size = 0x20000; vxhci_refused();
    valid_vx(); with_vx.Vx.Base = 0x1F001008000ULL; vxhci_refused();
    valid_vx(); with_vx.Vx.Base = 0; vxhci_refused();
    valid_vx(); with_vx.Vx.Base = with_vx.Core.SystemMemoryBase + 0x10000; vxhci_refused();
    valid_vx(); with_vx.Vx.Base = with_vx.Core.SystemMemoryBase - 0x10000; seal_vx(); /* ends where DRAM starts: no overlap */
    assert(OpenBootHandoffValidate(&with_vx.Core) == EFI_SUCCESS);
    valid_vx(); with_vx.Vx.Intid = 31; vxhci_refused();
    valid_vx(); with_vx.Vx.Intid = 1020; vxhci_refused();
    valid_vx(); with_vx.Vx.Intid = 32; seal_vx();
    assert(OpenBootHandoffValidate(&with_vx.Core) == EFI_SUCCESS);
    valid_vx(); with_vx.Vx.Intid = 1019; seal_vx();
    assert(OpenBootHandoffValidate(&with_vx.Core) == EFI_SUCCESS);
    valid_vx();
    with_vx.Core.PsciConduit = 2U; /* SMC: not a conduit the handoff defines, so never HVC */
    vxhci_refused();
    valid_vx(); with_vx.Vx.Header.Size = sizeof(with_vx.Vx) - 8; with_vx.Core.TotalSize = sizeof(with_vx) - 8;
    vxhci_refused();
}

/* The header followed by one EXT_XHCI record and the EXT_USBPT record of the same port, the way the producer writes them (HVC conduit). */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_XHCI_EXTENSION Xhci;
    OPENBOOT_USBPT_EXTENSION Pt;
} with_pt;

static void seal_pt(void)
{
    unsigned char *base = (unsigned char *)&with_pt;

    with_pt.Core.HandoffCrc32 = 0;
    with_pt.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                               OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_pt.Core.HandoffCrc32 = crc32_openboot(with_pt.Core.HandoffCrc32, base + sizeof(with_pt.Core),
                                               with_pt.Core.TotalSize - sizeof(with_pt.Core));
}

static void valid_pt(void)
{
    valid();
    memset(&with_pt, 0, sizeof(with_pt));
    with_pt.Core = handoff;
    with_pt.Core.Flags |= OPENBOOT_HANDOFF_HAS_PSCI;
    with_pt.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_HVC;
    with_pt.Core.PsciVersion = 0x00010001U;
    with_pt.Core.TotalSize = sizeof(with_pt);
    with_pt.Xhci.Header.Type = OPENBOOT_EXT_XHCI;
    with_pt.Xhci.Header.Size = sizeof(with_pt.Xhci);
    with_pt.Xhci.ControllerBase = 0x2aa280000ULL;
    with_pt.Xhci.ControllerSize = 0x100000;
    with_pt.Xhci.ConfigBase = with_pt.Xhci.ControllerBase;
    with_pt.Xhci.ConfigSize = with_pt.Xhci.ControllerSize;
    with_pt.Xhci.DartBase = 0x2aa300000ULL;
    with_pt.Xhci.DartVmBase = 0x4000;
    with_pt.Xhci.Flags = OPENBOOT_XHCI_EL2_DART;
    with_pt.Pt.Header.Type = OPENBOOT_EXT_USBPT;
    with_pt.Pt.Header.Size = sizeof(with_pt.Pt);
    with_pt.Pt.Version = OPENBOOT_USBPT_VERSION;
    with_pt.Pt.Port = 1;
    with_pt.Pt.Intid = 101;
    with_pt.Pt.Base = with_pt.Xhci.ControllerBase;
    with_pt.Pt.Size = with_pt.Xhci.ControllerSize;
    seal_pt();
}

static void pt_refused(void)
{
    seal_pt();
    assert(OpenBootHandoffValidate(&with_pt.Core) == EFI_INVALID_PARAMETER);
}

/* usbpt_record_validated: the record the producer writes validates and is found by type; every field the guest relies on is checked,
 * except that a Kind other than XHCI is accepted whatever else it holds */
static void usbpt_record_validated(void)
{
    valid_pt();
    assert(OpenBootHandoffValidate(&with_pt.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_pt.Core, OPENBOOT_EXT_USBPT) == &with_pt.Pt.Header);

    valid_pt(); with_pt.Pt.Flags = OPENBOOT_USBPT_F_UNINIT; with_pt.Pt.Cca = 1; with_pt.Pt.Hid = 1; seal_pt();
    assert(OpenBootHandoffValidate(&with_pt.Core) == EFI_SUCCESS);
    valid_pt(); with_pt.Pt.Header.Size = sizeof(with_pt.Pt) - 8; with_pt.Core.TotalSize = sizeof(with_pt) - 8; pt_refused();
    valid_pt(); with_pt.Pt.Version = 2; pt_refused();
    valid_pt(); with_pt.Pt.Port = 8; pt_refused();
    valid_pt(); with_pt.Pt.Base = 0; pt_refused();
    valid_pt(); with_pt.Pt.Base = 0xFFFFFFFFFFFFF000ULL; with_pt.Pt.Size = 0x2000; pt_refused();
    valid_pt(); with_pt.Pt.Cca = 2; pt_refused();
    valid_pt(); with_pt.Pt.Hid = 2; pt_refused();
    valid_pt(); with_pt.Pt.Intid = 31; pt_refused();
    valid_pt(); with_pt.Pt.Intid = 1020; pt_refused();
    valid_pt(); with_pt.Pt.Flags = BIT1; pt_refused();
    valid_pt(); with_pt.Pt.Reserved = 1; pt_refused();
    valid_pt(); with_pt.Pt.Base += 0x1000; pt_refused();        /* no XHCI record of this port */
    valid_pt(); with_pt.Xhci.Flags = BIT1; pt_refused();
    valid_pt(); with_pt.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_NONE; pt_refused();

    /* a Kind no validator rule names (2 and up) is for another controller: accepted whatever else it holds */
    valid_pt(); with_pt.Pt.Kind = 2; with_pt.Pt.Version = 2; with_pt.Pt.Port = 8; with_pt.Pt.Base = 0; seal_pt();
    assert(OpenBootHandoffValidate(&with_pt.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindNextExtension(&with_pt.Core, OPENBOOT_EXT_USBPT, NULL) == &with_pt.Pt.Header);
}

/* Kind 1 (MTP): two USBPT records, Port 0 = the mailbox window, Port 1 = the DockChannel window (P:T9). No EXT_XHCI record and no
 * PSCI conduit rule: the pair is its own device. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_USBPT_EXTENSION Pt[2];
} with_mtp;

static void seal_mtp(void)
{
    unsigned char *base = (unsigned char *)&with_mtp;

    with_mtp.Core.HandoffCrc32 = 0;
    with_mtp.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_mtp.Core.HandoffCrc32 = crc32_openboot(with_mtp.Core.HandoffCrc32, base + sizeof(with_mtp.Core),
                                                with_mtp.Core.TotalSize - sizeof(with_mtp.Core));
}

static void valid_mtp(void)
{
    UINTN i;

    valid();
    memset(&with_mtp, 0, sizeof(with_mtp));
    with_mtp.Core = handoff;
    with_mtp.Core.TotalSize = sizeof(with_mtp);
    for (i = 0; i < 2; i++) {
        with_mtp.Pt[i].Header.Type = OPENBOOT_EXT_USBPT;
        with_mtp.Pt[i].Header.Size = sizeof(with_mtp.Pt[i]);
        with_mtp.Pt[i].Version = OPENBOOT_USBPT_VERSION;
        with_mtp.Pt[i].Kind = OPENBOOT_USBPT_KIND_MTP;
        with_mtp.Pt[i].Port = (UINT32)i;
        with_mtp.Pt[i].Hid = OPENBOOT_USBPT_HID_OBHD0001;
    }
    with_mtp.Pt[0].Base = 0x294608000ULL;      /* mailbox window, 0x4000 */
    with_mtp.Pt[0].Size = 0x4000;
    with_mtp.Pt[1].Base = 0x294b34000ULL;      /* DockChannel window, 0x1000 */
    with_mtp.Pt[1].Size = 0x1000;
    seal_mtp();
}

static void mtp_refused(void)
{
    seal_mtp();
    assert(OpenBootHandoffValidate(&with_mtp.Core) == EFI_INVALID_PARAMETER);
}

static void mtp_accepted(void)
{
    seal_mtp();
    assert(OpenBootHandoffValidate(&with_mtp.Core) == EFI_SUCCESS);
}

static void test_validate_usbpt_mtp_ok(void)
{
    OPENBOOT_USBPT_EXTENSION swap;

    valid_mtp();
    assert(OpenBootHandoffValidate(&with_mtp.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindNextExtension(&with_mtp.Core, OPENBOOT_EXT_USBPT, NULL) == &with_mtp.Pt[0].Header);
    assert(OpenBootHandoffFindNextExtension(&with_mtp.Core, OPENBOOT_EXT_USBPT, &with_mtp.Pt[0].Header) == &with_mtp.Pt[1].Header);
    /* the order of the two records is not part of the contract: Port says which window it is */
    valid_mtp();
    swap = with_mtp.Pt[0];
    with_mtp.Pt[0] = with_mtp.Pt[1];
    with_mtp.Pt[1] = swap;
    mtp_accepted();
    /* Port 0 carries Intid and Flags bits 0..2; Intid 0 (polled) and 32..1019 */
    valid_mtp();
    with_mtp.Pt[0].Intid = 98;
    with_mtp.Pt[0].Flags = OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED | OPENBOOT_USBPT_MTP_DEBUG_LINK;
    mtp_accepted();
    valid_mtp(); with_mtp.Pt[0].Intid = 32; mtp_accepted();
    valid_mtp(); with_mtp.Pt[0].Intid = 1019; mtp_accepted();
    /* the window may end exactly at 2^40 */
    valid_mtp(); with_mtp.Pt[1].Base = 0x10000000000ULL - 0x1000; mtp_accepted();
}

/* A Kind 1 pair beside a Kind 0 record with its own XHCI record: each is judged by its own rules. */
static void test_validate_usbpt_mtp_beside_xhci(void)
{
    static struct {
        OPENBOOT_UEFI_HANDOFF Core;
        OPENBOOT_XHCI_EXTENSION Xhci;
        OPENBOOT_USBPT_EXTENSION Pt[3];
    } both;
    unsigned char *base = (unsigned char *)&both;

    valid_pt();
    valid_mtp();
    memset(&both, 0, sizeof(both));
    both.Core = with_pt.Core;
    both.Core.TotalSize = sizeof(both);
    both.Xhci = with_pt.Xhci;
    both.Pt[0] = with_pt.Pt;
    both.Pt[1] = with_mtp.Pt[0];
    both.Pt[2] = with_mtp.Pt[1];
    both.Core.HandoffCrc32 = 0;
    both.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    both.Core.HandoffCrc32 = crc32_openboot(both.Core.HandoffCrc32, base + sizeof(both.Core), both.Core.TotalSize - sizeof(both.Core));
    assert(OpenBootHandoffValidate(&both.Core) == EFI_SUCCESS);
}

static void test_validate_usbpt_mtp_bad(void)
{
    UINTN p;

    for (p = 0; p < 2; p++) {
        valid_mtp(); with_mtp.Pt[p].Version = 2; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Version = 0; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Hid = 0; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Hid = 1; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Hid = 3; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Cca = 1; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Reserved = 1; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Base += 0x800; mtp_refused();           /* unaligned base */
        valid_mtp(); with_mtp.Pt[p].Size += 0x800; mtp_refused();           /* unaligned size */
        valid_mtp(); with_mtp.Pt[p].Base = 0; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Size = 0; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Base = 0x10000000000ULL; mtp_refused(); /* window end > 2^40 */
        valid_mtp(); with_mtp.Pt[p].Base = 0x10000000000ULL - 0x1000; with_mtp.Pt[p].Size = 0x2000; mtp_refused();
        valid_mtp(); with_mtp.Pt[p].Base = 0xFFFFFFFFFFFFF000ULL; with_mtp.Pt[p].Size = 0x2000; mtp_refused(); /* wraps */
    }
    valid_mtp(); with_mtp.Pt[0].Port = 2; mtp_refused();
    valid_mtp(); with_mtp.Pt[1].Port = 2; mtp_refused();
    valid_mtp(); with_mtp.Pt[0].Intid = 31; mtp_refused();
    valid_mtp(); with_mtp.Pt[0].Intid = 1020; mtp_refused();
    valid_mtp(); with_mtp.Pt[0].Flags = OPENBOOT_USBPT_MTP_DEBUG_LINK << 1; mtp_refused();   /* the bit above DEBUG_LINK (0x8) */
    valid_mtp(); with_mtp.Pt[0].Flags = 0x80000000U; mtp_refused();
    valid_mtp(); with_mtp.Pt[1].Intid = 98; mtp_refused();                                    /* the interrupt is Port 0's */
    valid_mtp(); with_mtp.Pt[1].Flags = OPENBOOT_USBPT_MTP_KBD_READY; mtp_refused();         /* so are the flags */
    /* the pair: both ports exactly once */
    valid_mtp(); with_mtp.Core.TotalSize -= sizeof(with_mtp.Pt[1]); mtp_refused();            /* Port 0 alone */
    valid_mtp(); with_mtp.Pt[0] = with_mtp.Pt[1]; with_mtp.Core.TotalSize -= sizeof(with_mtp.Pt[1]); mtp_refused(); /* Port 1 alone */
    valid_mtp(); with_mtp.Pt[1].Port = 0; mtp_refused();                                      /* Port 0 twice */
    valid_mtp(); with_mtp.Pt[0].Port = 1; mtp_refused();                                      /* Port 1 twice */
    /* a Kind 1 record of a different size is no Kind 1 record */
    valid_mtp(); with_mtp.Pt[1].Header.Size = sizeof(with_mtp.Pt[1]) - 8; with_mtp.Core.TotalSize -= 8; mtp_refused();
}

static const unsigned char golden_edid[128] = {
    0x00,0xff,0xff,0xff,0xff,0xff,0xff,0x00, 0x3c,0x54,0x56,0x34,0x00,0x00,0x00,0x00,
    0x00,0x24,0x01,0x04,0xa5,0x22,0x16,0x78, 0x06,0xee,0x91,0xa3,0x54,0x4c,0x99,0x26,
    0x0f,0x50,0x54,0x00,0x00,0x00,0x01,0x01, 0x01,0x01,0x01,0x01,0x01,0x01,0x01,0x01,
    0x01,0x01,0x01,0x01,0x01,0x01,0x48,0xc9, 0x80,0xa0,0xd0,0xba,0x8d,0x80,0x30,0x20,
    0x3a,0x00,0x59,0xdf,0x10,0x00,0x00,0x1a, 0x00,0x00,0x00,0xfc,0x00,0x4f,0x70,0x65,
    0x6e,0x42,0x6f,0x6f,0x74,0x0a,0x20,0x20, 0x20,0x20,0x00,0x00,0x00,0x10,0x00,0x00,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x10,
    0x00,0x00,0x00,0x00,0x00,0x00,0x00,0x00, 0x00,0x00,0x00,0x00,0x00,0x00,0x00,0xa4 };

/* The header followed by one EXT_DISPLAY record, the way the producer writes it. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_DISPLAY_EXTENSION Display;
} with_display;

/* The header followed by one EXT_BOOTPOLICY record, the way the producer writes it next to EXT_EL2 (HVC conduit). */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_BOOTPOLICY_EXTENSION Bp[2];
} with_bp;

static void seal_bp(void)
{
    unsigned char *base = (unsigned char *)&with_bp;

    with_bp.Core.HandoffCrc32 = 0;
    with_bp.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                               OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_bp.Core.HandoffCrc32 = crc32_openboot(with_bp.Core.HandoffCrc32, base + sizeof(with_bp.Core),
                                               with_bp.Core.TotalSize - sizeof(with_bp.Core));
}

static void valid_bp(void)
{
    valid();
    memset(&with_bp, 0, sizeof(with_bp));
    with_bp.Core = handoff;
    with_bp.Core.TotalSize = sizeof(with_bp.Core) + sizeof(with_bp.Bp[0]);
    with_bp.Bp[0].Header.Type = OPENBOOT_EXT_BOOTPOLICY;
    with_bp.Bp[0].Header.Size = sizeof(with_bp.Bp[0]);
    with_bp.Bp[0].Version = OPENBOOT_BOOTPOLICY_VERSION;
    with_bp.Bp[0].Target = OPENBOOT_BOOT_TARGET_INTERNAL;
    with_bp.Bp[0].EspGuid.Data1 = 0x11111111;
    seal_bp();
}

static void bp_refused(void)
{
    seal_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_INVALID_PARAMETER);
}

/* bootpolicy_record_validated: the record is found by type; the target, the version, the zero fields and the GUID that INTERNAL needs are checked */
static void bootpolicy_record_validated(void)
{
    valid_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_bp.Core, OPENBOOT_EXT_BOOTPOLICY) == &with_bp.Bp[0].Header);

    valid_bp(); with_bp.Bp[0].Target = OPENBOOT_BOOT_TARGET_MENU; memset(&with_bp.Bp[0].EspGuid, 0, sizeof(EFI_GUID)); seal_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_SUCCESS);
    valid_bp(); with_bp.Bp[0].Target = 4; bp_refused();
    valid_bp(); memset(&with_bp.Bp[0].EspGuid, 0, sizeof(EFI_GUID)); bp_refused();
    valid_bp(); with_bp.Bp[0].Version = 1; bp_refused();
    valid_bp(); with_bp.Bp[0].Flags = 2; bp_refused();
    valid_bp(); with_bp.Bp[0].Reserved = 1; bp_refused();
    valid_bp(); with_bp.Bp[0].Header.Size = sizeof(with_bp.Bp[0]) - 8; with_bp.Core.TotalSize = sizeof(with_bp.Core) + sizeof(with_bp.Bp[0]) - 8; bp_refused();
    valid_bp(); with_bp.Bp[1] = with_bp.Bp[0]; with_bp.Core.TotalSize = sizeof(with_bp); bp_refused();
}

/* bootpolicy_loader_flag_accepted: SEC's validator only bounds the flags (F_LOADER is the one bit); the path itself is validated in the DXE that uses it
 * (OpenBootBootManagerLib, tests in test_boot_manager.c), so the SEC image does not grow */
static void bootpolicy_loader_flag_accepted(void)
{
    valid_bp(); with_bp.Bp[0].Flags = OPENBOOT_BOOTPOLICY_F_LOADER; strcpy((char *)with_bp.Bp[0].LoaderPath, "\\EFI\\x.efi"); seal_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_SUCCESS);
    valid_bp(); with_bp.Bp[0].Flags = OPENBOOT_BOOTPOLICY_F_LOADER | 2; bp_refused();
}

static void seal_display(void)
{
    unsigned char *base = (unsigned char *)&with_display;

    with_display.Core.HandoffCrc32 = 0;
    with_display.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                    OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_display.Core.HandoffCrc32 = crc32_openboot(with_display.Core.HandoffCrc32,
                                                    base + sizeof(with_display.Core),
                                                    with_display.Core.TotalSize - sizeof(with_display.Core));
}

static void valid_display(void)
{
    valid();
    with_display.Core = handoff;
    with_display.Core.TotalSize = sizeof(with_display);
    with_display.Display.Header.Type = OPENBOOT_EXT_DISPLAY;
    with_display.Display.Header.Size = sizeof(with_display.Display);
    with_display.Display.Header.Reserved = 0;
    with_display.Display.Version = OPENBOOT_DISPLAY_VERSION;
    with_display.Display.Flags = OPENBOOT_DISPLAY_PPI_FROM_ADT;
    with_display.Display.MilliPpi = 254600;
    with_display.Display.WidthMm = 345;
    with_display.Display.HeightMm = 223;
    memcpy(with_display.Display.Edid, golden_edid, sizeof(golden_edid));
    seal_display();
}

static void display_record_rejected_when_corrupt(void)
{
    valid_display();
    with_display.Display.Edid[127] ^= 1;
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    with_display.Display.Edid[0] = 1;
    with_display.Display.Edid[127] = (unsigned char)(golden_edid[127] - 1); /* checksum still sums to 0 */
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    with_display.Display.Flags = BIT1;
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    with_display.Display.Version = 2;
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    with_display.Display.MilliPpi = 0;
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    with_display.Core.Flags &= ~OPENBOOT_HANDOFF_HAS_FRAME_BUFFER;
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    with_display.Display.Header.Size = sizeof(with_display.Display) - 8;
    with_display.Core.TotalSize = sizeof(with_display) - 8;
    seal_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_INVALID_PARAMETER);
}

/* The header, an SMP record and a debug record: the pair the validator checks against each other. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_DEBUG_EXTENSION Debug;
} with_debug;

static void seal_debug(void)
{
    unsigned char *base = (unsigned char *)&with_debug;

    with_debug.Core.HandoffCrc32 = 0;
    with_debug.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                  OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_debug.Core.HandoffCrc32 = crc32_openboot(with_debug.Core.HandoffCrc32, base + sizeof(with_debug.Core),
                                                  with_debug.Core.TotalSize - sizeof(with_debug.Core));
}

/* debug_cpu_in_smp_list_is_refused: the debug core's measured MPIDR must be none of the guest's. */
static void debug_cpu_in_smp_list_is_refused(void)
{
    valid();
    memset(&with_debug, 0, sizeof(with_debug));
    with_debug.Core = handoff;
    with_debug.Core.TotalSize = sizeof(with_debug);
    with_debug.Smp.Header.Type = OPENBOOT_EXT_SMP;
    with_debug.Smp.Header.Size = sizeof(with_debug.Smp);
    with_debug.Smp.CpuCount = 2;
    with_debug.Smp.Cpus[0].Mpidr = 0x040000;
    with_debug.Smp.Cpus[0].ImplReg = 0x210000000ULL;
    with_debug.Smp.Cpus[1].ImplReg = 0x210010000ULL;
    with_debug.Smp.Cpus[0].ReleaseAddress = 0x80010000ULL;
    with_debug.Smp.Cpus[1].Mpidr = 0x040001;
    with_debug.Smp.Cpus[1].ReleaseAddress = 0x80010040ULL;
    with_debug.Debug.Header.Type = OPENBOOT_EXT_DEBUG;
    with_debug.Debug.Header.Size = sizeof(with_debug.Debug);
    with_debug.Debug.CpuMpidr = 0x010205;
    with_debug.Debug.ControllerBase = 0x2a2280000ULL;
    with_debug.Debug.DartBase = 0x2a2f80000ULL;
    with_debug.Debug.RangeCount = 1;
    with_debug.Debug.Ranges[0].Base = 0x10023000000ULL;
    with_debug.Debug.Ranges[0].Size = 0x400000;
    seal_debug();
    assert(OpenBootHandoffValidate(&with_debug.Core) == EFI_SUCCESS);

    with_debug.Smp.Cpus[1].Mpidr = 0x010205;
    seal_debug();
    assert(OpenBootHandoffValidate(&with_debug.Core) == EFI_INVALID_PARAMETER);
    with_debug.Smp.Cpus[1].Mpidr = 0x040001;
    with_debug.Smp.Cpus[0].Mpidr = 0x010205;
    seal_debug();
    assert(OpenBootHandoffValidate(&with_debug.Core) == EFI_INVALID_PARAMETER);
}

/* debug_ext_without_cpu_accepted / debug_ext_cpu_in_list_refused: a DARK boot with the debug core given to the guest lists 18 CPUs and a DEBUG record with CpuMpidr 0
 * (no debug core, EL2's ranges and the USB ports stay); a record that does name a core must still be none of the 18. */
static void debug_ext_without_cpu(void)
{
    valid();
    memset(&with_debug, 0, sizeof(with_debug));
    with_debug.Core = handoff;
    with_debug.Core.TotalSize = sizeof(with_debug);
    with_debug.Smp.Header.Type = OPENBOOT_EXT_SMP;
    with_debug.Smp.Header.Size = sizeof(with_debug.Smp);
    with_debug.Smp.CpuCount = 18;
    for (UINTN cpu = 0; cpu < 18; cpu++) {
        with_debug.Smp.Cpus[cpu].Mpidr = (cpu < 6 ? 0x040000ULL : cpu < 12 ? 0x000100ULL : 0x010200ULL) + (cpu % 6);
        with_debug.Smp.Cpus[cpu].ImplReg = 0x210000000ULL + cpu * 0x10000ULL;
        with_debug.Smp.Cpus[cpu].ReleaseAddress = 0x80010000ULL + cpu * 0x40ULL;
    }
    with_debug.Debug.Header.Type = OPENBOOT_EXT_DEBUG;
    with_debug.Debug.Header.Size = sizeof(with_debug.Debug);
    with_debug.Debug.CpuMpidr = 0; /* none */
    with_debug.Debug.ControllerBase = 0x2a2280000ULL;
    with_debug.Debug.DartBase = 0x2a2f80000ULL;
    with_debug.Debug.RangeCount = 1;
    with_debug.Debug.Ranges[0].Base = 0x10023000000ULL;
    with_debug.Debug.Ranges[0].Size = 0x400000;
    seal_debug();
    assert(OpenBootHandoffValidate(&with_debug.Core) == EFI_SUCCESS); /* debug_ext_without_cpu_accepted */

    with_debug.Debug.CpuMpidr = with_debug.Smp.Cpus[17].Mpidr; /* debug_ext_cpu_in_list_refused */
    seal_debug();
    assert(OpenBootHandoffValidate(&with_debug.Core) == EFI_INVALID_PARAMETER);
    with_debug.Debug.CpuMpidr = 0x010209ULL; /* a core of its own, in none of the 18 */
    seal_debug();
    assert(OpenBootHandoffValidate(&with_debug.Core) == EFI_SUCCESS);
}

/* The header, an SMP record and a CPUSPEED record (16 vCPUs in three clusters, what the producer writes on the M5 Pro). */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_CPUSPEED_EXTENSION Speed;
} with_speed;

static void seal_speed(void)
{
    unsigned char *base = (unsigned char *)&with_speed;

    with_speed.Core.HandoffCrc32 = 0;
    with_speed.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_speed.Core.HandoffCrc32 = crc32_openboot(with_speed.Core.HandoffCrc32, base + sizeof(with_speed.Core),
                                                  with_speed.Core.TotalSize - sizeof(with_speed.Core));
}

static void valid_speed(void)
{
    static const unsigned mhz[3] = {2652, 1344, 1308};
    static const unsigned top[3] = {4380, 4380, 4608};
    static const unsigned idx[3] = {4, 0, 0};
    static const unsigned cpus[3] = {6, 6, 4};

    valid();
    memset(&with_speed, 0, sizeof(with_speed));
    with_speed.Core = handoff;
    with_speed.Core.TotalSize = sizeof(with_speed);
    with_speed.Smp.Header.Type = OPENBOOT_EXT_SMP;
    with_speed.Smp.Header.Size = sizeof(with_speed.Smp);
    with_speed.Smp.CpuCount = 16;
    for (unsigned i = 0; i < 16; i++) {
        with_speed.Smp.Cpus[i].Mpidr = 0x040000 + i;
        with_speed.Smp.Cpus[i].ImplReg = 0x210000000ULL + i * 0x10000;
        with_speed.Smp.Cpus[i].ReleaseAddress = 0x80010000ULL + i * 0x40;
    }
    with_speed.Speed.Header.Type = OPENBOOT_EXT_CPUSPEED;
    with_speed.Speed.Header.Size = sizeof(with_speed.Speed);
    with_speed.Speed.Version = OPENBOOT_CPUSPEED_VERSION;
    with_speed.Speed.ClusterCount = 3;
    with_speed.Speed.CpuCount = 16;
    for (unsigned i = 0; i < 16; i++)
        with_speed.Speed.CpuCluster[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
    strcpy((char *)with_speed.Speed.Name, "Apple M5 Pro");
    for (unsigned c = 0; c < 3; c++) {
        OPENBOOT_CPUSPEED_CLUSTER *cl = &with_speed.Speed.Clusters[c];
        cl->ClusterId = c;
        cl->Flags = OPENBOOT_CPUSPEED_CL_BOOT | OPENBOOT_CPUSPEED_CL_TABLE | (c == 2 ? OPENBOOT_CPUSPEED_CL_P : 0);
        cl->CpuCount = cpus[c];
        cl->L2CacheSize = c == 2 ? 0x1000000 : 0x800000;
        cl->BootMhz = mhz[c];
        cl->MaxMhz = top[c];
        cl->PstateIndex = idx[c];
        cl->PscRaw = 0x400102 + (c == 0 ? 4 : 0);
    }
    seal_speed();
}

static void speed_refused(void)
{
    seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_INVALID_PARAMETER);
}

static void cpuspeed_record_validated(void)
{
    valid_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_speed.Core, OPENBOOT_EXT_CPUSPEED) == &with_speed.Speed.Header);

    /* unknown is 0 and no index, a valid record */
    valid_speed();
    with_speed.Speed.Clusters[1].Flags = OPENBOOT_CPUSPEED_CL_TABLE;
    with_speed.Speed.Clusters[1].BootMhz = 0;
    with_speed.Speed.Clusters[1].PstateIndex = OPENBOOT_CPUSPEED_NO_INDEX;
    with_speed.Speed.Clusters[1].PscRaw = 0;
    seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    /* no table at all: unknown speed, unknown top */
    valid_speed();
    with_speed.Speed.Clusters[2].Flags = OPENBOOT_CPUSPEED_CL_P;
    with_speed.Speed.Clusters[2].BootMhz = with_speed.Speed.Clusters[2].MaxMhz = 0;
    with_speed.Speed.Clusters[2].PstateIndex = OPENBOOT_CPUSPEED_NO_INDEX;
    seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    valid_speed(); with_speed.Speed.Header.Size = 0x100; speed_refused();
    valid_speed(); with_speed.Speed.Flags = 1; speed_refused();
    valid_speed(); with_speed.Speed.ClusterCount = 0; speed_refused();
    valid_speed(); with_speed.Speed.ClusterCount = 5; speed_refused();
    valid_speed(); with_speed.Speed.CpuCount = 15; speed_refused();               /* not the SMP list's count */
    valid_speed(); with_speed.Smp.CpuCount = 15; with_speed.Speed.CpuCount = 15; speed_refused(); /* sum of cluster counts */
    valid_speed(); with_speed.Speed.CpuCluster[3] = 3; speed_refused();             /* names a cluster the record lacks */
    valid_speed(); with_speed.Speed.CpuCluster[3] = 1; speed_refused();             /* map disagrees with the cluster's CpuCount */
    valid_speed(); with_speed.Speed.Reserved8[2] = 1; speed_refused();
    valid_speed(); memset(with_speed.Speed.Name, 'A', sizeof(with_speed.Speed.Name)); speed_refused(); /* no NUL */
    valid_speed(); with_speed.Speed.Name[0] = 0; speed_refused();                   /* text after a NUL is not a name; empty then "pple" */
    valid_speed(); with_speed.Speed.Name[2] = 0x07; speed_refused();                /* control byte */
    valid_speed(); with_speed.Speed.Clusters[0].Flags |= BIT3; speed_refused();
    valid_speed(); with_speed.Speed.Clusters[0].CpuCount = 5; speed_refused();
    valid_speed(); with_speed.Speed.Clusters[0].BootMhz = 0; speed_refused();       /* BOOT flag with no speed */
    valid_speed(); with_speed.Speed.Clusters[0].MaxMhz = 2000; speed_refused();     /* table top below the boot speed */
    valid_speed(); with_speed.Speed.Clusters[0].PstateIndex = OPENBOOT_CPUSPEED_NO_INDEX; speed_refused();
    valid_speed(); with_speed.Speed.Clusters[0].PstateIndex = 30; speed_refused();
    valid_speed(); with_speed.Speed.Clusters[0].MaxMhz = 0; speed_refused();        /* TABLE flag with no top */
    valid_speed(); with_speed.Speed.Clusters[0].Reserved = 1; speed_refused();
    valid_speed(); with_speed.Speed.Clusters[0].Flags &= ~OPENBOOT_CPUSPEED_CL_TABLE; speed_refused(); /* current without a table */
    valid_speed(); with_speed.Speed.Clusters[0].MaxMhz = 30000; speed_refused();
    valid_speed(); with_speed.Speed.Clusters[1].Flags = OPENBOOT_CPUSPEED_CL_TABLE;
    speed_refused();                                                                   /* unknown flags but a speed still set */
    valid_speed(); with_speed.Speed.Clusters[1].Flags = OPENBOOT_CPUSPEED_CL_TABLE;
    with_speed.Speed.Clusters[1].BootMhz = 0;
    speed_refused();                                                                   /* unknown speed but an index still set */
}

/* Version skew is not fatal: a record of a Version the validator does not know is skipped, a known one with a bad size is not. */
static void cpuspeed_version_skew(void)
{
    /* a newer hypervisor (any content, here an unchanged layout) */
    valid_speed(); with_speed.Speed.Version = OPENBOOT_CPUSPEED_VERSION + 1; seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    /* the v1 record of the first build is skipped too */
    valid_speed(); with_speed.Speed.Version = 1; seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    /* a skipped record is not validated: garbage inside it does not matter, and it does not count against the SMP cpu count */
    valid_speed(); with_speed.Speed.Version = 9; with_speed.Speed.CpuCount = 3; with_speed.Speed.ClusterCount = 77;
    with_speed.Speed.Clusters[0].Flags = 0xFFFF; seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    /* a known Version whose size runs past the handoff is corruption of the framing: refused */
    valid_speed(); with_speed.Speed.Header.Size = 0x100; speed_refused();
    /* the header rules still hold for a skipped record */
    valid_speed(); with_speed.Speed.Version = 9; with_speed.Speed.Header.Size = 7; speed_refused();
    valid_speed(); with_speed.Speed.Version = 9; with_speed.Speed.Header.Reserved = 1; speed_refused();
    /* an older hypervisor without the record boots (no record at all) */
    valid();
    assert(OpenBootHandoffValidate(&handoff) == EFI_SUCCESS);
    /* only this record is skippable: another unknown type is still refused */
    valid_speed(); with_speed.Speed.Header.Type = 0x7F; speed_refused();
}

/* H2-HOST-1: one NVME, one AIC and one AGX record behind the core header. The SEC build (OPENBOOT_HANDOFF_SEC_LITE)
 * reads none of them, so their field-by-field content checks are DXE-only; the framing of all three is checked in
 * both builds. The AGX record has a framing check only (its content has no validator, by design). Both validator
 * builds use this fixture: the SEC-lite main asserts the content faults pass there, the full main asserts they are
 * refused here, so the move to the DXE weakened no check. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_NVME_EXTENSION Nvme;
    OPENBOOT_AIC_EXTENSION Aic;
    OPENBOOT_AGX_EXTENSION Agx;
} with_dev;

static void seal_dev(void)
{
    unsigned char *base = (unsigned char *)&with_dev;

    with_dev.Core.HandoffCrc32 = 0;
    with_dev.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base,
                                                OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_dev.Core.HandoffCrc32 = crc32_openboot(with_dev.Core.HandoffCrc32, base + sizeof(with_dev.Core),
                                                with_dev.Core.TotalSize - sizeof(with_dev.Core));
}

static void valid_dev(void)
{
    valid();
    memset(&with_dev, 0, sizeof(with_dev));
    with_dev.Core = handoff;
    with_dev.Core.TotalSize = sizeof(with_dev);
    with_dev.Nvme.Header.Type = OPENBOOT_EXT_NVME;
    with_dev.Nvme.Header.Size = sizeof(with_dev.Nvme);
    with_dev.Nvme.NvmeBase = 0x300000000ULL;
    with_dev.Nvme.NvmeSize = 0x10000;
    with_dev.Nvme.SartBase = 0x300100000ULL;
    with_dev.Nvme.SartSize = 0x1000;
    with_dev.Nvme.AscBase = 0x300200000ULL;
    with_dev.Nvme.AscSize = 0x40000;
    with_dev.Nvme.SartVersion = 4;
    with_dev.Nvme.SartEntries = 1;
    with_dev.Nvme.QueueEntries = 2;
    with_dev.Aic.Header.Type = OPENBOOT_EXT_AIC;
    with_dev.Aic.Header.Size = sizeof(with_dev.Aic);
    with_dev.Aic.Revision = 0xB;
    with_dev.Aic.ClusterCount = 3;
    with_dev.Aic.DieOffsetStride = 0x2100000000ULL;
    with_dev.Aic.SocOffsetStride = 0x4000000000ULL;
    with_dev.Aic.VectorCount = 18;
    for (unsigned i = 0; i < 18; i++)
        with_dev.Aic.Vectors[i] = 69 + 32 * (i / 6) + 3 * (i % 6);
    with_dev.Aic.IrqCount = 100;
    with_dev.Aic.Cap0 = 100;
    with_dev.Aic.MaxNumIrq = 200;
    with_dev.Agx.Header.Type = OPENBOOT_EXT_AGX;
    with_dev.Agx.Header.Size = sizeof(with_dev.Agx);
    with_dev.Agx.Version = OPENBOOT_AGX_VERSION;
    seal_dev();
}

#ifdef OPENBOOT_HANDOFF_SEC_LITE
/* The SEC build of the validator (OPENBOOT_HANDOFF_SEC_LITE): the core header, the CRC, the ranges and the framing of every record are checked * exactly as in the full one; the content of the two DXE-only records (BOOTPOLICY, CPUSPEED) is not. The full build refuses what this one lets
 * through (every refusal above), and OpenBootHandoffGet in the DXE runs the full one (test_dxe_handoff.c). */
static void sec_lite_keeps_framing_and_drops_dxe_only_content(void)
{
    /* what the full validator refuses for its content passes here */
    valid_bp(); with_bp.Bp[0].Target = 4; with_bp.Bp[0].Flags = 2; with_bp.Bp[0].Reserved = 1; seal_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_SUCCESS);
    valid_bp(); with_bp.Bp[1] = with_bp.Bp[0]; with_bp.Core.TotalSize = sizeof(with_bp); seal_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_SUCCESS);
    valid_speed(); with_speed.Speed.Flags = 1; with_speed.Speed.ClusterCount = 77; with_speed.Speed.Name[2] = 7; seal_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
    valid_speed(); with_speed.Speed.CpuCount = 15; seal_speed();   /* not the SMP list's count */
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);

    /* what it still refuses: the framing of the same records, the CRC, the core and the type */
    valid_bp(); with_bp.Bp[0].Header.Size = sizeof(with_bp.Bp[0]) - 8; with_bp.Core.TotalSize = sizeof(with_bp.Core) + sizeof(with_bp.Bp[0]) - 8; bp_refused();
    valid_bp(); with_bp.Bp[0].Header.Reserved = 1; bp_refused();
    valid_bp(); with_bp.Bp[0].Header.Size = 0x1000; bp_refused();
    valid_bp(); with_bp.Bp[0].Header.Type = 0x7F; bp_refused();
    valid_bp(); with_bp.Core.HandoffCrc32 ^= 1;
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_CRC_ERROR);
    valid_speed(); with_speed.Speed.Header.Size = 0x100; speed_refused();
    valid_speed(); with_speed.Speed.Header.Size = 7; speed_refused();
    valid_speed(); with_speed.Speed.Header.Type = 0x7F; speed_refused();
    valid(); handoff.StackSize = 4096; seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);
    valid();
    assert(OpenBootHandoffValidate(&handoff) == EFI_SUCCESS);
    /* a valid record of each kind is of course accepted */
    valid_bp();
    assert(OpenBootHandoffValidate(&with_bp.Core) == EFI_SUCCESS);
    valid_speed();
    assert(OpenBootHandoffValidate(&with_speed.Core) == EFI_SUCCESS);
}

static void sec_lite_drops_all_dxe_only_record_content(void)
{
    /* content faults this build must pass: NVME fields, an AIC vector, the AGX version (AGX has a framing check only) */
    valid_dev(); with_dev.Nvme.SartVersion = 3; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_SUCCESS);
    valid_dev(); with_dev.Nvme.QueueEntries = 3; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_SUCCESS);
    valid_dev(); with_dev.Aic.Vectors[2] = 0xdead; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_SUCCESS);
    valid_dev(); with_dev.Agx.Version = 99; with_dev.Agx.Flags = 0xffff; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_SUCCESS);

    /* framing of the same records is still refused */
    valid_dev(); with_dev.Nvme.Header.Size = sizeof(with_dev.Nvme) - 8; with_dev.Core.TotalSize = sizeof(with_dev) - 8; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);
    valid_dev(); with_dev.Aic.Header.Reserved = 1; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);
    valid_dev(); with_dev.Agx.Header.Size = 0x80; with_dev.Core.TotalSize = sizeof(with_dev.Core) + 0x80 +
        sizeof(with_dev.Nvme) + sizeof(with_dev.Aic); seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);

    /* the EL2 record's content is still checked here (SEC reads it) */
    valid_el2(); with_el2.El2.Version = OPENBOOT_EL2_VERSION + 1; seal_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_INVALID_PARAMETER);
    valid_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_SUCCESS);
}

int main(void)
{
    sec_lite_keeps_framing_and_drops_dxe_only_content();
    sec_lite_drops_all_dxe_only_record_content();
    puts("OpenBoot handoff tests (SEC lite) OK");
    return 0;
}
#else

/* CPUPERF (T15): the header, an SMP record of 16 CPUs and a CPUPERF record shaped like T6050 (clusters 0, 1 with 15 states,
 * cluster 2 the P cluster with 20; guest CPUs 0-5 -> 0, 6-11 -> 1, 12-15 -> 2). The kHz rows are an increasing ramp starting at
 * the T6050 first rows (1344000, 1344000, 1308000); only their strict increase is validated here. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_CPUPERF_EXTENSION Perf;
} with_perf;

static void seal_perf(void)
{
    unsigned char *base = (unsigned char *)&with_perf;

    with_perf.Core.HandoffCrc32 = 0;
    with_perf.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_perf.Core.HandoffCrc32 = crc32_openboot(with_perf.Core.HandoffCrc32, base + sizeof(with_perf.Core),
                                                 with_perf.Core.TotalSize - sizeof(with_perf.Core));
}

static void valid_perf(void)
{
    static const unsigned counts[3] = {15, 15, 20};
    static const unsigned first[3] = {1344000, 1344000, 1308000};

    valid();
    memset(&with_perf, 0, sizeof(with_perf));
    with_perf.Core = handoff;
    with_perf.Core.TotalSize = sizeof(with_perf);
    with_perf.Smp.Header.Type = OPENBOOT_EXT_SMP;
    with_perf.Smp.Header.Size = sizeof(with_perf.Smp);
    with_perf.Smp.CpuCount = 16;
    for (unsigned i = 0; i < 16; i++) {
        with_perf.Smp.Cpus[i].Mpidr = 0x040000 + i;
        with_perf.Smp.Cpus[i].ImplReg = 0x210000000ULL + 0x10000ULL * i;
        with_perf.Smp.Cpus[i].ReleaseAddress = 0x80010000ULL + 0x40ULL * i;
    }
    with_perf.Perf.Header.Type = OPENBOOT_EXT_CPUPERF;
    with_perf.Perf.Header.Size = sizeof(with_perf.Perf);
    with_perf.Perf.Version = OPENBOOT_CPUPERF_VERSION;
    with_perf.Perf.ClusterCount = 3;
    with_perf.Perf.CpuCount = 16;
    for (unsigned i = 0; i < 16; i++)
        with_perf.Perf.CpuCluster[i] = i < 6 ? 0 : i < 12 ? 1 : 2;
    for (unsigned c = 0; c < 3; c++) {
        OPENBOOT_CPUPERF_CLUSTER *cl = &with_perf.Perf.Clusters[c];
        cl->ClusterId = c;
        cl->Flags = c == 2 ? OPENBOOT_CPUPERF_CL_P : 0;
        cl->L2CacheSize = c == 2 ? 16777216 : 8388608;
        cl->StateCount = counts[c];
        for (unsigned s = 0; s < counts[c]; s++)
            cl->StateKhz[s] = first[c] + 300000U * s;
        cl->CeilingIndex = 4;
    }
    seal_perf();
}

static void perf_refused(void)
{
    seal_perf();
    assert(OpenBootHandoffValidate(&with_perf.Core) == EFI_INVALID_PARAMETER);
}

static void cpuperf_record_tests(void)
{
    /* cpuperf_good */
    valid_perf();
    assert(OpenBootHandoffValidate(&with_perf.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_perf.Core, OPENBOOT_EXT_CPUPERF) == &with_perf.Perf.Header);
    valid_perf(); with_perf.Perf.Flags = OPENBOOT_CPUPERF_CPPC_VALID; with_perf.Perf.CppcBase = 0x300000000ULL;
    with_perf.Perf.CppcSize = 0x4000; seal_perf();
    assert(OpenBootHandoffValidate(&with_perf.Core) == EFI_SUCCESS);
    /* cpuperf_wrong_size */
    valid_perf(); with_perf.Perf.Header.Size = sizeof(with_perf.Perf) - 8; with_perf.Core.TotalSize = sizeof(with_perf) - 8; perf_refused();
    /* cpuperf_version2 */
    valid_perf(); with_perf.Perf.Version = 2; perf_refused();
    valid_perf(); with_perf.Perf.Version = 0; perf_refused();
    /* cpuperf_clustercount_0_and_5 */
    valid_perf(); with_perf.Perf.ClusterCount = 0; perf_refused();
    valid_perf(); with_perf.Perf.ClusterCount = 5; perf_refused();
    /* cpuperf_statecount_0_and_25 */
    valid_perf(); with_perf.Perf.Clusters[1].StateCount = 0; perf_refused();
    valid_perf(); with_perf.Perf.Clusters[1].StateCount = 25; perf_refused();
    /* cpuperf_cpucluster_out_of_range */
    valid_perf(); with_perf.Perf.CpuCluster[15] = 3; perf_refused();
    valid_perf(); with_perf.Perf.CpuCluster[16] = 1; perf_refused();   /* beyond CpuCount */
    /* CpuCount 0 and 19 */
    valid_perf(); with_perf.Perf.CpuCount = 0; perf_refused();
    valid_perf(); with_perf.Perf.CpuCount = 19; perf_refused();
    /* cpuperf_cpucount_mismatch_rejected */
    valid_perf(); with_perf.Smp.CpuCount = 17;
    with_perf.Smp.Cpus[16].Mpidr = 0x040010; with_perf.Smp.Cpus[16].ImplReg = 0x210100000ULL;
    with_perf.Smp.Cpus[16].ReleaseAddress = 0x80010400ULL; perf_refused();
    /* cpuperf_without_smp_rejected: the SMP record is the first extension; move the CPUPERF record to the front and shrink */
    valid_perf();
    memmove(&with_perf.Smp, &with_perf.Perf, sizeof(with_perf.Perf));
    with_perf.Core.TotalSize = sizeof(with_perf.Core) + sizeof(with_perf.Perf);
    perf_refused();
    /* cpuperf_cppc_flag_inconsistent */
    valid_perf(); with_perf.Perf.Flags = OPENBOOT_CPUPERF_CPPC_VALID; perf_refused();
    valid_perf(); with_perf.Perf.Flags = OPENBOOT_CPUPERF_CPPC_VALID; with_perf.Perf.CppcBase = 0x300000000ULL; perf_refused();
    valid_perf(); with_perf.Perf.CppcBase = 0x300000000ULL; with_perf.Perf.CppcSize = 0x4000; perf_refused();
    valid_perf(); with_perf.Perf.CppcBase = 0x300000000ULL; perf_refused();   /* flag clear, base set */
    valid_perf(); with_perf.Perf.CppcSize = 0x4000; perf_refused();           /* flag clear, size set */
    valid_perf(); with_perf.Perf.Flags = BIT1; perf_refused();
    /* cpuperf_table_not_increasing */
    valid_perf(); with_perf.Perf.Clusters[0].StateKhz[5] = with_perf.Perf.Clusters[0].StateKhz[4]; perf_refused();
    valid_perf(); with_perf.Perf.Clusters[2].StateKhz[19] = 1; perf_refused();
    valid_perf(); with_perf.Perf.Clusters[0].StateKhz[15] = 4000000; perf_refused();  /* nonzero at or above StateCount */
    /* cpuperf_ceiling and flags per cluster */
    valid_perf(); with_perf.Perf.Clusters[0].CeilingIndex = 15; perf_refused();
    valid_perf(); with_perf.Perf.Clusters[0].Flags = BIT1; perf_refused();
    /* cpuperf_reserved_nonzero */
    valid_perf(); with_perf.Perf.Reserved8[0] = 1; perf_refused();
    valid_perf(); with_perf.Perf.Clusters[1].Reserved = 1; perf_refused();
    valid_perf(); with_perf.Perf.Header.Reserved = 1; perf_refused();
    /* unused cluster must be all zero */
    valid_perf(); with_perf.Perf.Clusters[3].L2CacheSize = 1; perf_refused();
    /* cpuperf_duplicate_rejected: a second CPUPERF record is refused even when the first matches SMP */
    {
        static struct {
            OPENBOOT_UEFI_HANDOFF Core;
            OPENBOOT_SMP_EXTENSION Smp;
            OPENBOOT_CPUPERF_EXTENSION Perf;
            OPENBOOT_CPUPERF_EXTENSION Perf2;
        } dup;
        unsigned char *base = (unsigned char *)&dup;

        valid_perf();
        dup.Core = with_perf.Core;
        dup.Smp = with_perf.Smp;
        dup.Perf = with_perf.Perf;
        dup.Perf2 = with_perf.Perf;
        dup.Perf2.CpuCount = 17;
        dup.Core.TotalSize = sizeof(dup);
        dup.Core.HandoffCrc32 = 0;
        dup.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
        dup.Core.HandoffCrc32 = crc32_openboot(dup.Core.HandoffCrc32, base + sizeof(dup.Core),
                                               dup.Core.TotalSize - sizeof(dup.Core));
        assert(OpenBootHandoffValidate(&dup.Core) == EFI_INVALID_PARAMETER);
    }
}

/* The SECBOOT record: REQ_ON accepted, anything else refused by the full validator. The SEC lite
 * build (test_handoff_sec_lite) checks only the framing, so the content corruption cases below are
 * compiled out there; the ON-request acceptance must hold in both. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SECBOOT_EXTENSION Sb;
} with_sb;

static void seal_sb(void)
{
    unsigned char *base = (unsigned char *)&with_sb;

    with_sb.Core.HandoffCrc32 = 0;
    with_sb.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_sb.Core.HandoffCrc32 = crc32_openboot(with_sb.Core.HandoffCrc32, base + sizeof(with_sb.Core),
                                               with_sb.Core.TotalSize - sizeof(with_sb.Core));
}

static void valid_sb(void)
{
    valid();
    with_sb.Core = handoff;
    with_sb.Core.TotalSize = sizeof(with_sb);
    with_sb.Sb.Header.Type = OPENBOOT_EXT_SECBOOT;
    with_sb.Sb.Header.Size = sizeof(with_sb.Sb);
    with_sb.Sb.Header.Reserved = 0;
    with_sb.Sb.Version = OPENBOOT_SECBOOT_VERSION;
    with_sb.Sb.Request = OPENBOOT_SECBOOT_REQ_ON;
    with_sb.Sb.Reserved = 0;
    with_sb.Sb.Reserved2 = 0;
    seal_sb();
}

static void sb_refused(void)
{
    seal_sb();
    assert(OpenBootHandoffValidate(&with_sb.Core) == EFI_INVALID_PARAMETER);
}

static void secboot_record_tests(void)
{
    valid_sb();
    assert(OpenBootHandoffValidate(&with_sb.Core) == EFI_SUCCESS);
    /* an explicit OFF request is a valid record too: it asks for the stock boot in writing */
    valid_sb(); with_sb.Sb.Request = OPENBOOT_SECBOOT_REQ_OFF; seal_sb();
    assert(OpenBootHandoffValidate(&with_sb.Core) == EFI_SUCCESS);
    valid_sb(); with_sb.Sb.Request = 2; sb_refused();
    valid_sb(); with_sb.Sb.Version = 0; sb_refused();
    valid_sb(); with_sb.Sb.Version = 2; sb_refused();
    valid_sb(); with_sb.Sb.Reserved = 1; sb_refused();
    valid_sb(); with_sb.Sb.Reserved2 = 1; sb_refused();
    valid_sb(); with_sb.Sb.Header.Type = OPENBOOT_EXT_SECBOOT + 1; sb_refused();   /* unknown type */
    valid_sb(); with_sb.Sb.Header.Size = sizeof(with_sb.Sb) - 8;
    with_sb.Core.TotalSize = (UINT32)(sizeof(with_sb) - 8); sb_refused();
}

/* OPENBOOT_EXT_SMCTELEM (type 30): the validator knows the type and checks the size; the content rules belong to the consumer (SmcTelemSsdt.c, test_smctelem_ssdt.c) */
static struct {
    OPENBOOT_UEFI_HANDOFF       Core;
    OPENBOOT_SMCTELEM_EXTENSION T;
} with_tm;

static void seal_tm(void)
{
    unsigned char *base = (unsigned char *)&with_tm;

    with_tm.Core.HandoffCrc32 = 0;
    with_tm.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_tm.Core.HandoffCrc32 = crc32_openboot(with_tm.Core.HandoffCrc32, base + sizeof(with_tm.Core), with_tm.Core.TotalSize - sizeof(with_tm.Core));
}

static void valid_tm(void)
{
    valid();
    with_tm.Core = handoff;
    with_tm.Core.TotalSize = sizeof(with_tm);
    memset(&with_tm.T, 0, sizeof(with_tm.T));
    with_tm.T.Header.Type = OPENBOOT_EXT_SMCTELEM;
    with_tm.T.Header.Size = sizeof(with_tm.T);
    with_tm.T.Version = OPENBOOT_SMCTELEM_VERSION;
    with_tm.T.PageVersion = 1;
    with_tm.T.Base = 0x1F001300000ULL;
    with_tm.T.Size = 0x1000;
    seal_tm();
}

static void smctelem_record_tests(void)
{
    valid_tm();
    assert(OpenBootHandoffValidate(&with_tm.Core) == EFI_SUCCESS);
    assert(OpenBootHandoffFindExtension(&with_tm.Core, OPENBOOT_EXT_SMCTELEM) == &with_tm.T.Header);
    valid_tm(); with_tm.T.Header.Size = sizeof(with_tm.T) - 8; with_tm.Core.TotalSize = (UINT32)(sizeof(with_tm) - 8); seal_tm();
    assert(OpenBootHandoffValidate(&with_tm.Core) == EFI_INVALID_PARAMETER);
}

/* H2-HOST-1: the full validator refuses the record-content faults the SEC-lite build passes; the SEC-lite main
 * asserts the pass there, this one the refusal, so the move to the DXE weakened no check. */
static void full_validator_refuses_dxe_only_record_content(void)
{
    valid_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_SUCCESS);
    valid_dev(); with_dev.Nvme.SartVersion = 3; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);
    valid_dev(); with_dev.Nvme.QueueEntries = 3; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);
    valid_dev(); with_dev.Aic.Vectors[2] = 0xdead; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);
    valid_dev(); with_dev.Agx.Version = 99; with_dev.Agx.Flags = 0xffff; seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_SUCCESS);   /* AGX: framing only, both builds */
    valid_dev(); with_dev.Agx.Header.Size = 0x80; with_dev.Core.TotalSize = sizeof(with_dev.Core) + 0x80 +
        sizeof(with_dev.Nvme) + sizeof(with_dev.Aic); seal_dev();
    assert(OpenBootHandoffValidate(&with_dev.Core) == EFI_INVALID_PARAMETER);
}

/* Device-config phase 0 the AIC record is checked for self-consistency (and against the SMP record), not against the
 * M5 Pro literals (3 clusters, 18 vectors, revision 0xB, the 69+32c+3k vector formula). The M5 values still pass (valid_dev
 * above); other topologies that are consistent pass, and every corrupt shape is refused. */
static struct {
    OPENBOOT_UEFI_HANDOFF Core;
    OPENBOOT_SMP_EXTENSION Smp;
    OPENBOOT_AIC_EXTENSION Aic;
} with_topo;

static void seal_topo(void)
{
    unsigned char *base = (unsigned char *)&with_topo;

    with_topo.Core.HandoffCrc32 = 0;
    with_topo.Core.HandoffCrc32 = crc32_openboot(0xffffffffU, base, OFFSET_OF(OPENBOOT_UEFI_HANDOFF, HandoffCrc32));
    with_topo.Core.HandoffCrc32 = crc32_openboot(with_topo.Core.HandoffCrc32, base + sizeof(with_topo.Core),
                                                 with_topo.Core.TotalSize - sizeof(with_topo.Core));
}

/* clusters x per cores, vectors from an arbitrary increasing rule, SMP listing the first `cpus` of them */
static void valid_topo(unsigned clusters, unsigned per, unsigned cpus, UINT32 rev)
{
    valid();
    memset(&with_topo, 0, sizeof(with_topo));
    with_topo.Core = handoff;
    with_topo.Core.TotalSize = sizeof(with_topo);
    with_topo.Smp.Header.Type = OPENBOOT_EXT_SMP;
    with_topo.Smp.Header.Size = sizeof(with_topo.Smp);
    with_topo.Smp.CpuCount = cpus;
    for (unsigned i = 0; i < cpus; i++) {
        with_topo.Smp.Cpus[i].Mpidr = 0x80000000ULL | ((UINT64)(i / per) << 8) | (i % per);
        with_topo.Smp.Cpus[i].ImplReg = 0x210000000ULL + 0x10000ULL * i;
        with_topo.Smp.Cpus[i].ReleaseAddress = i == 0 ? 0 : 0x80010000ULL + 0x40ULL * i;
    }
    with_topo.Aic.Header.Type = OPENBOOT_EXT_AIC;
    with_topo.Aic.Header.Size = sizeof(with_topo.Aic);
    with_topo.Aic.Revision = rev;
    with_topo.Aic.ClusterCount = clusters;
    with_topo.Aic.DieOffsetStride = 0x1000000000ULL;
    with_topo.Aic.SocOffsetStride = 0x2000000000ULL;
    with_topo.Aic.VectorCount = clusters * per;
    for (unsigned i = 0; i < clusters * per; i++)
        with_topo.Aic.Vectors[i] = 40 + 16 * (i / per) + 2 * (i % per);
    with_topo.Aic.IrqCount = with_topo.Aic.Cap0 = 100;
    with_topo.Aic.MaxNumIrq = 200;
    seal_topo();
}

#define TOPO_REFUSED() assert(OpenBootHandoffValidate(&with_topo.Core) == EFI_INVALID_PARAMETER)
#define TOPO_OK()      assert(OpenBootHandoffValidate(&with_topo.Core) == EFI_SUCCESS)

static void aic_topology_is_self_consistent(void)
{
    /* the M5 shape (3x6, rev 0xB, the old formula) is accepted with its SMP record, the guest using 16 of the 18 */
    valid_topo(3, 6, 18, 0xB);
    for (unsigned i = 0; i < 18; i++) with_topo.Aic.Vectors[i] = 69 + 32 * (i / 6) + 3 * (i % 6);
    seal_topo(); TOPO_OK();
    valid_topo(3, 6, 16, 0xB); TOPO_OK();
    /* other consistent topologies are accepted */
    valid_topo(1, 8, 8, 0x9);  TOPO_OK();
    valid_topo(2, 4, 8, 0xC);  TOPO_OK();
    valid_topo(4, 4, 15, 0x1); TOPO_OK();
    /* corrupt vector lists */
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.Vectors[5] = 0; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.Vectors[7] = with_topo.Aic.Vectors[6]; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.Vectors[7] = with_topo.Aic.Vectors[3]; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.Vectors[17] = 0xdead; with_topo.Aic.Vectors[16] = 0xdeae; seal_topo(); TOPO_REFUSED();
    /* counts and fields out of range */
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.ClusterCount = 0; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.ClusterCount = 5; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.VectorCount = 0; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.VectorCount = 19; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.Revision = 0; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.DieOffsetStride = 0; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.SocOffsetStride = 0; seal_topo(); TOPO_REFUSED();
    /* against the SMP record: more vCPUs than vectors, a CPU in a cluster the AIC does not have */
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.VectorCount = 17; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Aic.ClusterCount = 2; seal_topo(); TOPO_REFUSED();
    valid_topo(3, 6, 18, 0xB); with_topo.Smp.Cpus[17].Mpidr = 0x80000000ULL | (7ULL << 8); seal_topo(); TOPO_REFUSED();
}

int main(void)
{
    debug_cpu_in_smp_list_is_refused();
    debug_ext_without_cpu();
    assert(OpenBootHandoffValidate(NULL) == EFI_INVALID_PARAMETER);
    valid();
    assert(OpenBootHandoffValidate(&handoff) == EFI_SUCCESS);
    handoff.HandoffCrc32 ^= 1;
    assert(OpenBootHandoffValidate(&handoff) == EFI_CRC_ERROR);

    valid();
    handoff.UefiMemoryBase = handoff.FirmwareBase + 0x100000;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid();
    handoff.StackSize = 4096;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid();
    handoff.FirmwareBase += 0x4000000;
    handoff.FvBase += 0x4000000;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid();
    handoff.StorageBlockSize = 513;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid();
    handoff.AicTimerIrq = handoff.AicIrqsPerDie;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid();
    handoff.FrameBufferStride = 4;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid();
    handoff.Flags |= BIT7;
    seal();
    assert(OpenBootHandoffValidate(&handoff) == EFI_INVALID_PARAMETER);

    valid_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_SUCCESS);

    valid_el2();
    with_el2.El2.Reserved = 1;
    seal_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_INVALID_PARAMETER);

    valid_el2();
    with_el2.El2.Header.Size = sizeof(with_el2.El2) - 8;
    with_el2.Core.TotalSize = sizeof(with_el2) - 8;
    seal_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_INVALID_PARAMETER);

    valid_el2();
    with_el2.El2.Flags |= BIT3;
    seal_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_INVALID_PARAMETER);

    valid_el2();
    with_el2.El2.Version = 2;
    seal_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_INVALID_PARAMETER);

    valid_el2();
    with_el2.Core.Flags &= ~OPENBOOT_HANDOFF_HAS_PSCI;
    with_el2.Core.PsciConduit = OPENBOOT_PSCI_CONDUIT_NONE;
    with_el2.Core.PsciVersion = 0;
    seal_el2();
    assert(OpenBootHandoffValidate(&with_el2.Core) == EFI_INVALID_PARAMETER);

    valid_display();
    assert(OpenBootHandoffValidate(&with_display.Core) == EFI_SUCCESS);
    display_record_rejected_when_corrupt();

    vxhci_record_validated();
    vans_record_round_trips();
    nvme_native_flags_validated();
    usbpt_record_validated();
    bootpolicy_record_validated();
    bootpolicy_loader_flag_accepted();
    test_validate_usbpt_mtp_ok();
    test_validate_usbpt_mtp_beside_xhci();
    test_validate_usbpt_mtp_bad();
    cpuspeed_record_validated();
    cpuspeed_version_skew();
    cpuperf_record_tests();
    full_validator_refuses_dxe_only_record_content();
    aic_topology_is_self_consistent();

    secboot_record_tests();
    smctelem_record_tests();

    puts("OpenBoot handoff tests OK");
    return 0;
}
#endif

/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The Kind 1 (MTP) passthrough records the EL2 producer writes for obhid (P:T13): the two records' bytes and the Port 0 flags.
 * The literals are the ones uefi/tests/test_ssdt.c mtp_record() uses for the MTP0 node (copied, so a drift on either side fails a test):
 *   Port 0 = the mailbox window 0x294608000 + 0x4000, Port 1 = the DockChannel data window 0x294b34000 + 0x1000, Hid 2.
 * PROVEN windows (mailbox mapped at ui_mtp_probe.c map_page, DockChannel data
 * ADT size 0x1000); the mailbox size 0x4000 is the design's allocation (design-input-native.md table row 32), INFERRED. */
#include <string.h>
#include "dbg_test.h"
#include "edk2_handoff.h"
#include "edk2_usbpt.h"

#define MBOX_BASE 0x294608000ULL
#define MBOX_SIZE 0x4000ULL
#define DC_BASE   0x294b34000ULL
#define DC_SIZE   0x1000ULL

TEST(usbpt_mtp_fill_layout)
{
    OPENBOOT_USBPT_EXTENSION a, b, e;

    memset(&a, 0xA5, sizeof a);
    memset(&b, 0xA5, sizeof b);
    edk2_usbpt_mtp_fill(&a, 0, MBOX_BASE, MBOX_SIZE, 0, OPENBOOT_USBPT_MTP_KBD_READY | OPENBOOT_USBPT_MTP_TP_LOADED);
    edk2_usbpt_mtp_fill(&b, 1, DC_BASE, DC_SIZE, 0, 0);

    /* the byte image the MtpSsdtTwoWindowsNoIrq test builds the node from (Flags are the Port 0 record's own) */
    memset(&e, 0, sizeof e);
    e.Header.Type = OPENBOOT_EXT_USBPT;
    e.Header.Size = sizeof(OPENBOOT_USBPT_EXTENSION);
    e.Version = OPENBOOT_USBPT_VERSION;
    e.Kind = OPENBOOT_USBPT_KIND_MTP;
    e.Port = 0;
    e.Base = 0x294608000ULL;
    e.Size = 0x4000;
    e.Hid = OPENBOOT_USBPT_HID_OBHD0001;
    e.Flags = 3;
    CHECK_MEM(&a, &e, sizeof e);
    e.Port = 1;
    e.Base = 0x294b34000ULL;
    e.Size = 0x1000;
    e.Flags = 0;
    CHECK_MEM(&b, &e, sizeof e);

    CHECK_EQ(a.Header.Type, 15);
    CHECK_EQ(a.Header.Size, 64);
    CHECK_EQ(a.Header.Reserved, 0);
    CHECK_EQ(a.Version, 1);
    CHECK_EQ(a.Kind, 1);
    CHECK_EQ(a.Hid, 2);
    CHECK_EQ(a.Cca, 0);
    CHECK_EQ(a.Reserved, 0);
    CHECK_EQ(b.Intid, 0);
}

TEST(usbpt_mtp_fill_overwrites_everything)
{
    OPENBOOT_USBPT_EXTENSION a, clean;

    memset(&a, 0xFF, sizeof a);
    memset(&clean, 0, sizeof clean);
    edk2_usbpt_mtp_fill(&clean, 0, MBOX_BASE, MBOX_SIZE, 98, 4);
    edk2_usbpt_mtp_fill(&a, 0, MBOX_BASE, MBOX_SIZE, 98, 4);
    CHECK_MEM(&a, &clean, sizeof a); /* no byte of the caller's buffer, padding included, leaks into the record */
    CHECK_EQ(a.Intid, 98);
    CHECK_EQ(a.Flags, 4);
}

TEST(usbpt_mtp_flags)
{
    /* KBD_READY from the snapshot's keyboard, TP_LOADED from the trackpad load verdict, DEBUG_LINK from the debug handoff */
    CHECK_EQ(edk2_usbpt_mtp_flags(0, 0, false), 0);
    CHECK_EQ(edk2_usbpt_mtp_flags(1, 0, false), OPENBOOT_USBPT_MTP_KBD_READY);
    CHECK_EQ(edk2_usbpt_mtp_flags(0, 1, false), OPENBOOT_USBPT_MTP_TP_LOADED);
    CHECK_EQ(edk2_usbpt_mtp_flags(0, 0, true), OPENBOOT_USBPT_MTP_DEBUG_LINK);
    CHECK_EQ(edk2_usbpt_mtp_flags(1, 1, true), 7);
    CHECK_EQ(edk2_usbpt_mtp_flags(1, 1, false), 3);
    /* any nonzero input is one bit, never a wider value (the validator refuses bits above 2) */
    CHECK_EQ(edk2_usbpt_mtp_flags(255, 255, true), 7);
    CHECK_EQ(OPENBOOT_USBPT_MTP_KBD_READY, 1);
    CHECK_EQ(OPENBOOT_USBPT_MTP_TP_LOADED, 2);
    CHECK_EQ(OPENBOOT_USBPT_MTP_DEBUG_LINK, 4);
}

TEST(usbpt_mtp_flags_in_the_port0_record_only)
{
    OPENBOOT_USBPT_EXTENSION a, b;
    UINT32 flags = edk2_usbpt_mtp_flags(1, 1, false);

    edk2_usbpt_mtp_fill(&a, 0, MBOX_BASE, MBOX_SIZE, 0, flags);
    edk2_usbpt_mtp_fill(&b, 1, DC_BASE, DC_SIZE, 0, 0);
    CHECK_EQ(a.Flags & OPENBOOT_USBPT_MTP_TP_LOADED, OPENBOOT_USBPT_MTP_TP_LOADED);
    CHECK_EQ(b.Flags, 0);
    CHECK_EQ(b.Intid, 0);
}

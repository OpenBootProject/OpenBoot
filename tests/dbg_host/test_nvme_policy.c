// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* nvme_policy.h: what a NVME_NO_WRITE image may send. IO queue: READ only. Admin queue: the five commands of init/shutdown/identify.
 * 0x01 is CREATE_SQ on the admin queue and WRITE on the IO queue; 0x00 is DELETE_SQ (admin) and FLUSH (IO). */
#include "dbg_test.h"
#include "nvme_policy.h"

TEST(io_read_only)
{
    for (unsigned op = 0; op < 256; op++)
        CHECK_EQ(nvme_nowrite_allows(false, op), op == 0x02);
}

TEST(io_write_flush_dsm_zeroes_refused)
{
    CHECK(!nvme_nowrite_allows(false, 0x01)); /* WRITE */
    CHECK(!nvme_nowrite_allows(false, 0x00)); /* FLUSH */
    CHECK(!nvme_nowrite_allows(false, 0x09)); /* Dataset Management */
    CHECK(!nvme_nowrite_allows(false, 0x08)); /* Write Zeroes */
    CHECK(!nvme_nowrite_allows(false, 0x04)); /* Write Uncorrectable */
    CHECK(!nvme_nowrite_allows(false, 0x80)); /* vendor / Format-like */
}

TEST(admin_allowlist_exact)
{
    for (unsigned op = 0; op < 256; op++) {
        bool want = op == 0x00 || op == 0x01 || op == 0x04 || op == 0x05 || op == 0x06;
        CHECK_EQ(nvme_nowrite_allows(true, op), want);
    }
}

TEST(admin_format_firmware_namespace_refused)
{
    CHECK(!nvme_nowrite_allows(true, 0x80)); /* Format NVM */
    CHECK(!nvme_nowrite_allows(true, 0x10)); /* Firmware Commit */
    CHECK(!nvme_nowrite_allows(true, 0x11)); /* Firmware Image Download */
    CHECK(!nvme_nowrite_allows(true, 0x0d)); /* Namespace Management */
    CHECK(!nvme_nowrite_allows(true, 0x15)); /* Namespace Attachment */
    CHECK(!nvme_nowrite_allows(true, 0x09)); /* Set Features is 0x09 on admin: not used, refused */
    CHECK(!nvme_nowrite_allows(true, 0x84)); /* Sanitize */
}

/* the same opcode value is allowed on the admin queue and refused on the IO queue */
TEST(queue_kind_matters)
{
    CHECK(nvme_nowrite_allows(true, 0x01));
    CHECK(!nvme_nowrite_allows(false, 0x01));
    CHECK(nvme_nowrite_allows(true, 0x00));
    CHECK(!nvme_nowrite_allows(false, 0x00));
    CHECK(!nvme_nowrite_allows(true, 0x02)); /* READ is not an admin command */
}

/* a write image: IO queue READ, WRITE, FLUSH; the admin queue stays the five commands of init/shutdown/identify */
TEST(write_build_io_read_write_flush_only)
{
    for (unsigned op = 0; op < 256; op++)
        CHECK_EQ(nvme_write_allows(false, op), op <= 0x02);
    CHECK(!nvme_write_allows(false, 0x09)); /* Dataset Management (TRIM) */
    CHECK(!nvme_write_allows(false, 0x08)); /* Write Zeroes */
    CHECK(!nvme_write_allows(false, 0x04)); /* Write Uncorrectable */
    CHECK(!nvme_write_allows(false, 0x80)); /* vendor specific */
}

TEST(write_build_admin_allowlist_is_the_same_five)
{
    for (unsigned op = 0; op < 256; op++)
        CHECK_EQ(nvme_write_allows(true, op), nvme_nowrite_allows(true, op));
    CHECK(!nvme_write_allows(true, 0x80)); /* Format NVM */
    CHECK(!nvme_write_allows(true, 0x84)); /* Sanitize */
    CHECK(!nvme_write_allows(true, 0x0d)); /* Namespace Management */
    CHECK(!nvme_write_allows(true, 0x15)); /* Namespace Attachment */
    CHECK(!nvme_write_allows(true, 0x10)); /* Firmware Commit */
    CHECK(!nvme_write_allows(true, 0x11)); /* Firmware Image Download */
    CHECK(!nvme_write_allows(true, 0x81)); /* Security Send */
    CHECK(!nvme_write_allows(true, 0x82)); /* Security Receive */
    CHECK(!nvme_write_allows(true, 0x02)); /* READ is not an admin command */
}

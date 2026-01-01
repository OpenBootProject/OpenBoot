/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/*
 * The one write module of the NOR path (docs/boot-macos.md, phase 2): erase 4 KiB sectors, program 256 byte
 * pages, read back. It sends four opcodes and no other: write enable 0x06, read status 0x05, sector erase
 * 0x20, page program 0x02 (the opcodes and timings are the ones AppleQSPIMC's flash driver uses, observation
 * com.apple.driver.AppleQSPIMC). tests/dbg_host/check_nor_readonly.sh holds this file to
 * that list.
 *
 * Every write is bounded to the region of the ADT node anvram, like the reads (nor_region_set). Which
 * bytes of the region may be written is the caller's rule (bootmac.c: only a bank that is not the active
 * one); this module only writes whole sectors.
 */

#ifndef NOR_WRITE_H
#define NOR_WRITE_H

#include "nor_flash.h"

#define NOR_SECTOR 4096u
#define NOR_PAGE   256u

/* Where a write stopped. */
#define NOR_W_WEL     0 /* the chip did not set its write enable latch */
#define NOR_W_ERASE   1
#define NOR_W_PROGRAM 2
#define NOR_W_VERIFY  3
#define NOR_W_SEAL    4 /* the last program, the leading bytes that make the span recognisable */

/* What is known of the span after a failed write (nor_wstat.outcome). */
#define NOR_O_NONE      0 /* no failure */
#define NOR_O_UNTOUCHED 1 /* failed before any erase or program went out: the flash is as it was */
#define NOR_O_BLANK     2 /* the first NOR_O_PROBE bytes of the span were read back, all 0xFF */
#define NOR_O_UNSEALED  3 /* read back: the leading seal bytes are 0xFF (not a bank), other bytes of the head are not */
#define NOR_O_UNKNOWN   4 /* not shown: the chip stayed busy, the read back differs or could not be made */
#define NOR_O_WEDGED    5 /* a controller error: nothing more was sent, the span is whatever it was. Reboot. */
#define NOR_O_PROBE     32

struct nor_wstat {
    int rc;
    u32 stage;       /* NOR_W_* */
    u32 flash_off;   /* flash address of the sector or page the stage stopped at */
    u32 sectors, pages; /* erased, programmed */
    bool touched;    /* an erase or program went out */
    u32 outcome;     /* NOR_O_*: what a read back showed after the failure, never a guess */
};

/* One line for the maintainer about a failed write: what is known of the span, from outcome alone. */
const char *nor_wstat_text(const struct nor_wstat *st);

bool nor_write_op_allowed(u8 opcode);

/* Writes img (len bytes) at off in the region. off and len are whole sectors and inside the region, seal is
 * 1..NOR_PAGE, else NOR_E_INVAL and nothing is sent. The first seal bytes of img are what makes the span
 * recognisable (the "3VVN" magic of a bank); they are written last:
 *   1. all sectors are erased, first sector first;
 *   2. the pages that are not blank are programmed from the last page down to the first, the first page with
 *      its leading seal bytes held at 0xFF;
 *   3. the whole span is read back and compared against img with those seal bytes at 0xFF (NOR_E_VERIFY);
 *   4. only then the seal bytes are programmed, and the first sector is read back and compared with img.
 * So the span does not look like what it is until everything else in it is programmed and verified.
 * On a controller error (NOR_E_IO, NOR_E_TIMEOUT of a transfer, NOR_E_FIFO) nothing more is sent: no
 * recovery erase, outcome NOR_O_WEDGED, and the controller refuses every later transfer until the SoC is reset.
 * On any other failure the chip is asked for its status; if it is idle, the first sector is erased again only
 * after a verify mismatch or a busy timeout of the seal program, and the first NOR_O_PROBE bytes are read back
 * to set outcome, only from an idle chip (a recovery erase that fails or leaves WIP set gives NOR_O_UNKNOWN,
 * never a read). 0, or a NOR_E_ code with *st saying where. */
int nor_write_span(struct nor_flash *f, u32 off, const u8 *img, u32 len, u32 seal, struct nor_wstat *st);

#endif

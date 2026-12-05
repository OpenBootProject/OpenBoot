/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The pure side of the crumb follower (CRUMB_FOLLOW=1, M1 hang hunt): walks the agxkmd breadcrumb page (win/gpu/agxkmd/core/agx_logbuf.h: 24-byte header = u64 magic,
 * u64 next_seq, u32 count, u32 reserved; 80 records of 192 bytes = u32 seq, u16 len, u16 pad, text) and hands out, one call at a time, the next record whose
 * sequence number is above the last one printed, as one console line. The page is guest-written and read while the guest runs: every length and the NUL are
 * checked, nothing is trusted. el2_crumb_follow.c does the timing, the lock and the read of the real page. */
#ifndef EL2_CRUMB_CORE_H
#define EL2_CRUMB_CORE_H

#include "types.h"

#define CRUMB_PAGE_SIZE 0x4000u
#define CRUMB_MAGIC     0x4147584c4f470001ULL
#define CRUMB_MAX       80u
#define CRUMB_REC       192u
#define CRUMB_DATA      24u
#define CRUMB_TEXT      184u

/* the interrupt-level ring in the page tail (agx_crumb.c AGX_CRUMB_ISR_*): u32 total, u32 pad, 14 slots of 64 bytes (u32 seq, u32 pad, 56 bytes text) */
#define CRUMB_ISR_OFF   0x3c40u
#define CRUMB_ISR_SLOTS 14u
#define CRUMB_ISR_SLOT  64u

struct crumb_follow {
    u32 isr_last;  /* highest interrupt-ring number handed out */
    u32 isr_lost;  /* interrupt-ring entries overwritten before they were seen */
    u32 last_seq;  /* highest sequence number handed out */
    u32 printed;   /* records handed out */
    u32 gaps;      /* sequence numbers skipped (the ring dropped records before they were seen) */
    u32 restarts;  /* the page's next_seq went below last_seq: the driver restarted its ring */
    bool any;
};

/* Next line: "crumb seq=N <text>\n" (NUL terminated) into line[cap], returns its length, 0 when there is nothing new or the page is not a valid crumb page. */
u32 crumb_follow_next(struct crumb_follow *f, const volatile u8 *page, char *line, u32 cap);
/* Next interrupt-ring line: "crumb isr n=N <text>\n" (and a "crumb isr total=T lost=L" line when entries were overwritten first), 0 when nothing is new. Same page, same validity rule. */
u32 crumb_follow_next_isr(struct crumb_follow *f, const volatile u8 *page, char *line, u32 cap);

#endif

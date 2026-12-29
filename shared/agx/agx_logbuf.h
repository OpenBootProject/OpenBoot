// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The bounded guest-RAM log mirror (H2-INIT6 P-LOG): every agx_log line is additionally stored as one fixed
 * record in a 16 KiB page the WDM glue allocates from Windows-owned coherent RAM, and the page PA is published
 * in the GFX handoff region at +0x10 (agx_handoff_publish_logbuf) so the EL2 monitor can read the log back with
 * `hwprobe agxlog` while the driver is loaded. OpenBoot's reader (openboot/src/dbg/dbg_hwprobe.c) validates
 * magic/count/len and never writes; the layout below is the contract between the two sides.
 *
 * Page layout (exactly 16 KiB):
 *   +0x0000  u64 magic 0x4147584c4f470001 ("AGXLOG\0\1")
 *   +0x0008  u64 next_seq
 *   +0x0010  u32 count, +0x0014 u32 reserved (zero)
 * The header is 24 bytes (the plan's "16-byte header" cannot hold u64+u64+u32+u32; the field list is the
 * contract): records live at 24 + i * 192 for i in 0..79 (80 records, 15384 bytes, 904 bytes spare).
 *   record: +0x00 u32 seq, +0x04 u16 len, +0x06 u16 reserved (zero), +0x08 char text[184], NUL-terminated
 *
 * Append-only, no wrapping: count 80 means full; later lines are dropped (the dropped counter stays conceptual,
 * nothing is stored for them) and append returns 0. The caller serializes appends (the WDM layer holds a spinlock
 * around agx_logbuf_append); the record text is one agx_log line with exactly one trailing '\n' stripped,
 * truncated to 183 bytes so the NUL always fits at text[len].
 */
#ifndef AGX_LOGBUF_H
#define AGX_LOGBUF_H

#include <stddef.h>
#include <stdint.h>

#define AGX_LOGBUF_MAGIC    0x4147584c4f470001ull
#define AGX_LOGBUF_PAGE     0x4000u
#define AGX_LOGBUF_MAX      80u
#define AGX_LOGBUF_TEXT     184u                 /* record text bytes; a record is 8 + 184 = 192 */
#define AGX_LOGBUF_REC      192u
#define AGX_LOGBUF_DATA_OFF 24u                  /* header bytes: magic 8, next_seq 8, count 4, reserved 4 */
#define AGX_LOGBUF_DATA     (AGX_LOGBUF_DATA_OFF + AGX_LOGBUF_MAX * AGX_LOGBUF_REC) /* 15376, fits the page */

/* the mirror state; page == NULL means not armed (appends are silent no-ops) */
struct agx_logbuf {
    uint8_t *page;    /* the 16 KiB coherent page, CPU VA */
    uint64_t pa;      /* its device/guest PA, published at handoff+0x10 */
    uint32_t count;   /* cached header count (the page header is written at the same time) */
    uint32_t next_seq;
    /* Optional, set by the host after agx_logbuf_init (which clears both): the last `keep` records are stored only for lines that start
     * with keep_prefix, so a verdict line still fits after a long bring-up log. 0 / NULL = every line competes equally. */
    uint32_t keep;
    const char *keep_prefix;
    /* 090: ring mode for the tail. 0 (the default) = append-only as above (count 80 = full, later lines dropped). N > 0 = the first N records are kept for good (the bring-up) and a full page drops the
     * oldest AGX_LOGBUF_RING_DROP records after them (moved down, seq numbers kept, so the reader sees the gap), so the newest lines of a long run (the display's 2B lines, the health lines) always fit.
     * Set by the host after init / adopt (both clear it), like keep. The reader (`hwprobe agxlog`) needs no change: it reads count records in order. */
    uint32_t ring_head;
};

#define AGX_LOGBUF_RING_DROP 8u

static inline _Bool agx_logbuf_armed(const struct agx_logbuf *lb)
{
    return lb != NULL && lb->page != NULL && lb->pa != 0;
}

/* Arm the mirror on a zeroed 16 KiB page: writes the header (magic, next_seq 0, count 0, reserved 0).
 * The page must be at least AGX_LOGBUF_PAGE bytes; the allocator zeroes it (agx_os.alloc_coherent). */
void agx_logbuf_init(struct agx_logbuf *lb, void *page, uint64_t pa);

/* Detach / attach: arm the mirror on a page that already holds the records of an earlier driver instance (the persistent range). A valid page (magic, count <= AGX_LOGBUF_MAX) keeps its
 * records and the next append goes after them; anything else is cleared like agx_logbuf_init. Returns 1 when the earlier records were kept, 0 when the page was cleared. keep / keep_prefix are cleared. */
_Bool agx_logbuf_adopt(struct agx_logbuf *lb, void *page, uint64_t pa);
/* Append every record of the logbuf page `src` (a page of the same layout, e.g. the early page of one start) to lb, in order, through agx_logbuf_append. Returns the number stored. */
uint32_t agx_logbuf_copy_records(struct agx_logbuf *lb, const void *src);

/* Append one record (text/len is one formatted agx_log line; a single trailing '\n' is stripped, the text is
 * truncated to AGX_LOGBUF_TEXT - 1 bytes and NUL-terminated). Returns 1 when stored, 0 when dropped
 * (not armed, or count 80 = full: nothing is written, no counter exists). The caller serializes. */
uint32_t agx_logbuf_append(struct agx_logbuf *lb, const char *text, size_t len);

/* 090: the DbgPrint filter of the quiet log level: 1 when the line reports a failure (FAIL / fail / HUNG / error / TDR), 0 otherwise. A zero counter is not a failure: "(0 failed)", "0 error(s)",
 * "failed 0", "errors: 0" do not count (088: "unbound from user context N: 3 extent(s) unmapped (0 failed)" passed the old filter and flooded kd at about 10 lines a second). Pure. */
_Bool agx_log_is_error(const char *text);

/* TOOLSKIP: the monotonic timestamp of an extended-log line, "[%5u.%03u] " = seconds.milliseconds since boot (KeQueryInterruptTime / 10000), 12 bytes ("[99999.999] " for the first 27 hours; later the seconds grow
 * a digit, the field is not cut). Writes at most `cap` bytes WITHOUT a terminator and returns the number written, 0 when `cap` is too small. Pure; the NT glue (agx_xlog_append) puts it in front of every `agxlog -x` line. */
size_t agx_log_stamp(char *dst, size_t cap, uint64_t ms);

/* Keep only the records that start with `prefix`, the last `last_n` of them, in order; returns the count left. */
uint32_t agx_logbuf_trim(struct agx_logbuf *lb, const char *prefix, uint32_t last_n);

#endif

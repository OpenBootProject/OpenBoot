// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* Hang-proof breadcrumbs (M1 hang hunt): every step writes one line into a private 16 KiB agx_logbuf page (non-paged, physically contiguous, written BEFORE the step runs) and, when the registry value
 * Parameters\CrumbHandoffPa (REG_QWORD, the GFX handoff region base of the machine's ADT) is set, publishes the page PA at handoff+0x10 so the EL2 monitor reads it back with `hwprobe agxlog` while the guest is
 * stuck. Test aid, off by default (the registry value absent: the page exists, nothing is published). Windows-only, plain C header. */
#ifndef AGX_CRUMB_H
#define AGX_CRUMB_H

#include <stddef.h>

struct agx_logbuf;

/* The persistent ring (core/agx_pcr.h) behind every agx_crumb. */
struct agx_crumb_info {
    unsigned next_seq, oldest_seq, inst, nslots, next_from, flushes;
    unsigned armed, from_file, legacy_page, wdpoll, wd_modules;
    long load_status, bin_status, txt_status; /* NTSTATUS of the DriverEntry file read and of the last flush's two writes (0x103 = no flush yet) */
};
/* one agx_log line into the ring ("L " in front), PASSIVE..DISPATCH_LEVEL */
void agx_crumb_logline(const char *text, size_t len);
/* PASSIVE_LEVEL..DISPATCH_LEVEL, no adapter needed: the lines with seq >= from as text (whole lines, at most cap bytes incl. a NUL) and the ring state; the next call asks from info->next_from */
size_t agx_crumb_ring_read(unsigned from, char *out, size_t cap, struct agx_crumb_info *info);
void agx_crumb_info(struct agx_crumb_info *info);
/* PASSIVE_LEVEL: write the ring to \SystemRoot\Temp\agxkmd-crumbs.bin / .txt (StopDevice, RemoveDevice, failed start, Unload) */
void agx_crumb_pcr_flush(const char *why);
void agx_crumb_ticker_start(void); /* 007: ~1 s raw-ring flush to the .bin file from StartDevice until stop (a hang leaves a trail) */
void agx_crumb_ticker_stop(void);

/* DriverEntry, first thing after the registry path is known: allocate the page, publish it at handoff_pa + 0x10 (0 = do not publish). Fail-soft, returns nothing. */
void agx_crumb_init(unsigned long long handoff_pa);
/* one line, printf-like (%s %d %lu %lx %llx %u %x only through RtlStringCbVPrintfA), PASSIVE..DISPATCH_LEVEL; silently dropped above that or when the page does not exist */
void agx_crumb(const char *fmt, ...);
/* 090: agx_crumb of a hot path (per DDI call of a device / context / allocation / process / paging operation): sampled like agx_log_hot (core/agx_os.h; the first 4 of a call site, then every 256th,
 * LogLevel 2 = all). The persistent ring holds about a thousand lines: unsampled, the paging and query crumbs of the 088 display boot pushed every display line out of it within seconds. */
#define agx_crumb_hot(...)                                            \
    do {                                                              \
        static unsigned agx_hot_c_;                                   \
        if (AGX_LOG_HOT_ALL || agx_log_hot_pass(&agx_hot_c_))         \
            agx_crumb(__VA_ARGS__);                                   \
    } while (0)
/* 090: a formatted DbgPrintEx line through the LogLevel filter and the rate limit of agx_aux_dbg_wanted (the flip test's and the embedded DOD's lines, which were unconditional). <= DISPATCH_LEVEL. */
void agx_crumb_dbgf(const char *fmt, ...);
/* m1d: any IRQL (ISR, DPC, DxgkCb calls from DIRQL), lock-free, no formatting beyond `what` + two hex values: the last 14 of these live in the page tail and the EL2 follower prints them as `crumb isr` lines. Silent after agx_crumb_unpublish. */
void agx_crumb_isr(const char *what, unsigned long a, unsigned long b);
/* m1e-002: log the line-number globals of dxgkrnl / dxgmms2 (PASSIVE_LEVEL only) */
void agx_crumb_wdline(const char *where);
/* m1e-003: spin thread recording every change of the two line globals between CreateContext's return and DestroyContext */
void agx_crumb_wdpoll_enable(int on); /* registry WdPoll, default off */
void agx_crumb_wdpoll_start(void);
void agx_crumb_wdpoll_stop(void);
/* StartDevice with StartMode != 0: the GPU ladders publish their own log page at handoff+0x10 and refuse a slot that is not zero: write 0 back. Idempotent. */
void agx_crumb_unpublish(void);
/* registry note CrumbSlot: the slot value read back now (PASSIVE_LEVEL) */
void agx_crumb_note_slot(const char *where);
/* copy up to `max` of the oldest crumb records into dst (an armed agx_logbuf of the adapter), so the adapter's own P-LOG carries the DriverEntry / AddDevice lines */
void agx_crumb_replay(struct agx_logbuf *dst, unsigned max);
/* DxgkDdiUnload */
void agx_crumb_free(void);

#define AGX_CRUMB(...) agx_crumb(__VA_ARGS__)

#endif

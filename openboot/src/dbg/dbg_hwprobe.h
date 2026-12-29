/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* `monitor hwprobe` (HWPROBE=1 builds): the text of a fixed table of read-only words, the cluster PSC words, the cpm words and the
 * first PTD words. Pure over a read callback and a table: no globals, no MMIO of its own, no write path of any kind, so nothing here can
 * change a p-state. The command takes no address; the table is the whole command. Plan (hardware gate H0, hw-queue Q-BD1).
 * Shim reason: Windows has no Apple DVFS or SMC driver; exit path: stage 2 (ACPI CPPC with EL2-backed registers), later a native Windows
 * driver. This probe only reads, to answer the questions that decide the first p-state write. */

#ifndef DBG_HWPROBE_H
#define DBG_HWPROBE_H

#include "types.h"

struct hwprobe_row {
    const char *name;
    u64 pa;
    u8 width; /* 4 or 8 bytes */
    u8 count; /* accesses, at pa + i * width */
};

extern const struct hwprobe_row hwprobe_rows[];
extern const u32 hwprobe_nrows;

/* One guarded access of exactly `width` bytes. 0: *val set. 1: a synchronous fault, *esr set (the syndrome of that fault). 2: an SError is
 * pending after this access (the flag is sticky; *val is not used). */
typedef int (*dbg_hwprobe_rd)(void *ctx, u64 addr, u32 width, u64 *val, u64 *esr);

/* The first line is `hwprobe: rows <n> read-only`. Then per row `hwprobe <name> 0x<pa> = 0x<v>[ 0x<v>...]` (16 hex digits for width 8, 8 for
 * width 4). A fault ends the walk, with no retry and no later row: the words already read in that row are written on their own line
 * first, then `hwprobe <name> 0x<pa + i * width> fault esr=0x<esr>`. A return of 2 ends the walk the same way (no retry, no later row): the words
 * already read in that row, then `hwprobe <name> 0x<pa + i * width> serror`. A row whose width is not 4 or 8, whose count is 0 or whose name is NULL
 * is `hwprobe <name or ?> 0x<pa> bad row` and is not read; rd NULL gives `hwprobe: no reader`. Writes at most cap bytes with a NUL; a cut text
 * still ends in a newline. Returns the length. */
size_t dbg_hwprobe_format(const struct hwprobe_row *rows, u32 n, dbg_hwprobe_rd rd, void *ctx, char *buf, size_t cap);

/* Plan task BU2-2 (`hwprobe ptd`): the second table, read-only like the first. Rows: PMGR PTD DB range 16 and range 27, and the AON PTD peek
 * slots; sum of the row counts is HWPROBE_PTD_WORDS. Meaning of every word except the decode list: UNRESOLVED U-B19 / U-B20 (hardware gates
 * HWQ-B-U19-1 and HWQ-B-U20-1). */
#define HWPROBE_PTD_WORDS 170u
extern const struct hwprobe_row hwprobe_ptd_rows[];
extern const u32 hwprobe_ptd_nrows;

/* Walks hwprobe_ptd_rows with dbg_hwprobe_format's exact row text (first line `hwprobe: rows 6 read-only`), records every word read into
 * scratch in table order, then appends one `hwprobe dec` line per entry of the decode list (four TR caps, five power budgets), computed from
 * scratch only, no extra read. An entry whose value and meta word were not both read (the walk stopped): `hwprobe dec <name> not read`.
 * scratch NULL or nscratch < HWPROBE_PTD_WORDS: the single line `hwprobe: ptd scratch too small` and no read. Returns the length. */
size_t dbg_hwprobe_format_ptd(dbg_hwprobe_rd rd, void *ctx, u64 *scratch, u32 nscratch, char *buf, size_t cap);

/* Plan task BU3-2 (`hwprobe tsens`): the third table, read-only like the others. Nine cluster temperature-sensor sample words (32-bit) and three
 * alarm flag words, HWPROBE_TSENS_WORDS in all, one access per row. The sample PA is tsens_sample_pa(cluster, sub, idx) and the alarm PA
 * tsens_alarm_pa(cluster, 0, 0) (PROVEN on the PMP side, design D§20 X1). Whether the AP can read these words, whether they are valid with the
 * PMP not serving them and the unit of the sample: UNRESOLVED (hardware gate HWQ-B-U21-1). */
#define HWPROBE_TSENS_WORDS 12u
extern const struct hwprobe_row hwprobe_tsens_rows[];
extern const u32 hwprobe_tsens_nrows;

/* Walks hwprobe_tsens_rows with dbg_hwprobe_format's exact row text (first line `hwprobe: rows 12 read-only`), records every word read into
 * scratch in table order, then appends one `hwprobe dec` line per row, computed from scratch only, no extra read: sample rows
 * `hwprobe dec <name> id=<adt id> valid=<0|1> t64=<d> mC=<d> calmC=<d>`, alarm rows `hwprobe dec <name> al0=<bit 24> al1=<bit 25>`, a row that
 * was not read `hwprobe dec <name> not read`. scratch NULL or nscratch < HWPROBE_TSENS_WORDS: the single line `hwprobe: tsens scratch too small`
 * and no read. Returns the length. */
size_t dbg_hwprobe_format_tsens(dbg_hwprobe_rd rd, void *ctx, u64 *scratch, u32 nscratch, char *buf, size_t cap);

/* `hwprobe agxmem` (T-MEM, hw-queue.md line 2305; hardware gate HWQ-A25 with the Q-A3 addendum): the read-only 64-bit
 * walk of the four iBoot-owned GPU DRAM pages the LIVE ADT /arm-io/sgx publishes — gpu-region (the TTBAT), the 16 KiB
 * gfx-shared-l2-region page, the first 64 qwords of gfx-shared-region and the handoff qwords at 0x00..0x78 and
 * 0x600..0x640. Region ids 8/217/52/56 per the S1-B inventory: the carve-outs the gpu allow list keeps readable at
 * EL2 (el2_agx_map.h); nothing here reads the firmware patchbay / any coprocessor-private page, and there is no MMIO
 * and no write of any kind — the only accesses are the two callbacks below. Every PA comes from the ADT pair
 * (property names as in el2_agx_map.c agx_rsv_prop, PROVEN), never from a constant.
 *
 * The io contract: rd is one guarded 8-byte load (dbg_hwprobe_rd's: 0 ok, 1 fault + *esr, 2 sticky SError).
 * readable(ctx, base, size) != 0 confirms every 4 KiB page of the read span before any load of it (at run time
 * mmu_el2_readable per page, the rtkit.c gate); NULL or 0 refuses that region's walk. A region pair that is absent,
 * half-present or mis-sized in the ADT, a span the region size does not hold, or a failed readability gate: one
 * factual `... skipped` line and that region's walk only — the other regions still run. A guarded fault or SError
 * ends the whole command (the words already read of the current item stay printed, then the fault/serror line and
 * `hwprobe agxmem: stop at <walk> 0x<pa> ...`): no retry, no allow-all, nothing after it is read. The reply is
 * bounded before overflow: a line that would not leave room for the stop line ends the walk with
 * `hwprobe agxmem: stopped before <row>[<i>], reply full`; `shl2: all zero` is printed only when the whole 16 KiB
 * page read with no non-zero qword (witnesses already printed are the non-zero answer). Lines:
 *   hwprobe agxmem <region> 0x<base>+0x<size>            one per resolved ADT pair
 *   hwprobe agxmem ttbat ctx<n>: 0x<q0> 0x<q1>           n = 0..3, 64 bytes at gpu-region-base
 *   hwprobe agxmem shl2[0x<off>] = 0x<v>                every non-zero qword of the 16 KiB shared-L2 page, or
 *   hwprobe agxmem shl2: all zero
 *   hwprobe agxmem fwroot[0x<off>] = 0x<v>              the non-zero qwords among the first 64 of gfx-shared-region
 *   hwprobe agxmem handoff[0x<off>] = 0x<v>             0x00..0x78 and 0x600..0x640, zero values printed too
 *   hwprobe agxmem: done, <n> qwords read               last line of a walk that was not stopped
 * adt NULL, no /arm-io/sgx node, no reader or no gate: one factual line, nothing read. cap < AGXMEM_MIN_CAP reads
 * nothing (`hwprobe agxmem: reply room <n> < <min>, nothing read`). Writes at most cap bytes with a NUL; a cut text
 * still ends in a newline. Returns the length. */
struct agxmem_io {
    void *ctx;
    int (*readable)(void *ctx, u64 base, u64 size); /* every 4 KiB page of the span readable at EL2 */
    dbg_hwprobe_rd rd;                              /* one guarded 8-byte load */
};

/* the smallest reply room a full non-truncated answer is guaranteed with: the worst case is the four region lines,
 * every region refusing but one walk, 64 non-zero fwroot lines, an all-zero shared-L2 page, all 24 handoff lines
 * and one fault pair or stop line (each line also keeps AGXMEM_STOP_MAX=160 of reserve behind it) */
#define AGXMEM_MIN_CAP 6656u

size_t dbg_hwprobe_format_agxmem(const void *adt, const struct agxmem_io *io, char *buf, size_t cap);

/* `hwprobe agxstat` (S1-H2-INIT gate, owner direction 2026-11-16): the small read-only status answer that decides whether the
 * post-drvload EL2 readback of the dedicated AGX_INIT_PROBE KMD may run at all. ONE guarded 32-bit read of ps_gfx
 * (AGXPWR_PS_GFX, the GFX PMGR domain state word, PROVEN readable with the domain off); only when its bits 7:4 read 0xf
 * (GFX on, the AGXPWR_PS_ACTUAL/AGXPWR_PS_ON rule of dbg_agxpwr.h) the three fixed GPU-window rows are read: ASC
 * CPU_CONTROL (AGXPWR_GPU_WIN + 0x2600044, 32), the UAT enable (AGXPWR_GPU_WIN + 0xd08000, 32) and RVBAR
 * (AGXPWR_GPU_WIN + 0x2050000, 64) — the H1 identity rows. ps_gfx off, a fault or a sticky SError is a factual stop:
 * nothing after it is read, no retry, no power action of any kind (this probe never writes and never switches domains;
 * `agxpwr` is the step that powers GFX on). Read-only by construction: the only access is rd.
 *
 * Lines:
 *   hwprobe agxstat ps_gfx 0x2300e80110 = 0x<v>          always first
 *   hwprobe agxstat asc_cpu_control 0x2302600044 = 0x<v>  only when GFX is on
 *   hwprobe agxstat uat_enable 0x2300d08000 = 0x<v>       only when GFX is on
 *   hwprobe agxstat rvbar 0x2302050000 = 0x<v>            only when GFX is on (64-bit)
 *   hwprobe agxstat: done, GFX on                          last line of a full walk
 * ps_gfx bits 7:4 not 0xf: `hwprobe agxstat: stop, ps_gfx 0x<v> bits 7:4 are not 0xf (GFX off); no GPU window read`.
 * A fault/SError: the row's `... fault esr=0x<esr>|serror` line, then `hwprobe agxstat: stop at <name> 0x<pa>, no later
 * reads` — nothing after it is read. rd NULL: `hwprobe agxstat: no reader, nothing read`. cap < AGXSTAT_MIN_CAP reads
 * nothing (`hwprobe agxstat: reply room <n> < <min>, nothing read`). Writes at most cap bytes with a NUL; a cut text
 * still ends in a newline. Returns the length. */
#define AGXSTAT_MIN_CAP 384u

size_t dbg_hwprobe_format_agxstat(dbg_hwprobe_rd rd, void *ctx, char *buf, size_t cap);

/* `hwprobe agxlog` (H2-INIT6 P-LOG, owner direction 2026-11-17): the bounded read-only answer of the KMD's
 * guest-RAM log mirror (shared/agx/agx_logbuf.h). The KMD formats every agx_log line into one fixed
 * record of a 16 KiB Windows-owned coherent page — 24-byte header (u64 magic 0x4147584c4f470001, u64 next_seq,
 * u32 count, u32 reserved) plus 80 fixed 192-byte records at +24 + i*192 (u32 seq, u16 len, u16 reserved,
 * 184-byte NUL-terminated text) — and publishes the page PA in the GFX handoff region at +0x10. This reader
 * takes the gfx-handoff base/size pair from the live ADT /arm-io/sgx (never a constant), reads the u64 at
 * +0x10, then the page. Read-only by construction: the only accesses are io->readable (the EL2-readability
 * gate, per 4 KiB page) and io->rd (one guarded load).
 *
 * Validation and stops (a stop prints its line and reads nothing after it): a missing /arm-io/sgx node, a
 * missing/half gfx-handoff pair, a region under 0x18 bytes, a failed readability gate, a fault/SError, a zero
 * +0x10 (the PA was never published), a log PA not 4 KiB aligned, a failed gate on the log page, a bad header
 * magic, a count over 80, a record len over 183 (no room for the NUL) or a text[len] that is not NUL are all
 * factual stops. seq/next_seq are printed as data, not validated. The text is emitted on one line per record
 * with control bytes (<0x20, 0x7f) shown as '?'. The reply is bounded before overflow: a line that would not
 * leave room for the stop reserve ends the walk factually. Writes at most cap bytes with a NUL; a cut text
 * still ends in a newline. Returns the length.
 *
 * Lines:
 *   hwprobe agxlog handoff+0x10 0x<pa> = 0x<logpa>        always (or its fault/serror line + the stop line)
 *   hwprobe agxlog log 0x<logpa> magic 0x<16 hex>         then, on a mismatch, `hwprobe agxlog: stop, bad magic ...`
 *   hwprobe agxlog log 0x<logpa> next_seq <n>
 *   hwprobe agxlog log 0x<logpa> count <n>                then, over 80, `hwprobe agxlog: stop, bad count ...`
 *   hwprobe agxlog rec<i> seq=<n> <text>                  one per record; control bytes as '?'
 *   hwprobe agxlog rec<i> hdr 0x<pa> fault esr=0x<esr>    the record header's fault/serror, then the stop line
 *   hwprobe agxlog: stop, rec<i> len <n> over 183, no later reads
 *   hwprobe agxlog: stop, rec<i> not NUL-terminated, no later reads
 *   hwprobe agxlog: done, <n> records                     last line of a full walk
 * adt NULL or no node: `hwprobe agxlog: /arm-io/sgx not in the ADT, nothing read`. io/rd/readable NULL, or
 * cap < AGXLOG_MIN_CAP: one factual line, nothing read (the cap line names both numbers). */
#define AGXLOG_MIN_CAP 17920u /* the worst answer: the four header lines + 80 records of a 183-byte text + the
                               * done line = 65+62+59+46 + 80*220 + 34 + 1 = 17867, rounded up to a 256-byte line */

struct agxlog_io {
    void *ctx;
    int (*readable)(void *ctx, u64 base, u64 size); /* every 4 KiB page of the read span readable at EL2 */
    dbg_hwprobe_rd rd;                              /* one guarded 8-byte load (width 4 or 8) */
};

size_t dbg_hwprobe_format_agxlog(const void *adt, const struct agxlog_io *io, char *buf, size_t cap);

/* `hwprobe gpu` (the hazard list 13, firmware-side hang diagnostics): the read-only GPU / ASC dump for a hung Windows guest, the EL2 half of the KMD's `agxlog -g` (openboot-windows-drivers/drivers/gpu/agxkmd/core/agx_gpudiag.h; the text of the
 * crash log and the ring tail is the same code, core/agx_diag_fmt.c). Command: `hwprobe gpu [crash <pa> [bytes]] [ring <hdr_pa> <data_pa> <slots> [n]] [rec <e730_pa>]`; the KMD prints the addresses
 * ready to paste in its report line `GPUDIAG monitor: hwprobe gpu crash .. ring .. rec ..`. Read only: every access is io->readable (EL2-readable, per 4 KiB page) and io->rd (one guarded load); no write, no select,
 * no ack, no power action. Lines:
 *   hwprobe gpu ps_gfx 0x2300e80110 = 0x<v>               always first; bits 7:4 not 0xf: `hwprobe gpu: GFX off, no GPU window read` (the crash / ring / rec parts, plain DRAM, still run)
 *   hwprobe gpu <asc_cpu_control|asc_cpu_status|asc_idle_status|mmu_fault_stat|mmu_fault_addr|uat_enable|rvbar> 0x<pa> = 0x<v>
 *                                                         (mmu_fault_*: the first fault record as it stands, no select written)
 *   GPUDIAG crash fwN ...                                 the crash buffer (core/agx_diag_fmt.c lines), `fw0` = the buffer at <pa>
 *   GPUDIAG ev0 ring ...                                  the newest <n> (8 by default, at most 32) entries of the ring, as the KMD prints them
 *   hwprobe gpu rec count=0x.. state=0x.. host=0x.. prog=0x..   the firmware recovery handshake words (e730 + 0x4ad0 / 0x4ae0 / 0x4af0 / 0x4b00)
 * A fault or SError ends the whole command at that word: `hwprobe gpu: stop at <name> 0x<pa>, no later reads`. A part whose pages are not EL2-readable is named and skipped. */
#define GPU_CRASH_MAX 0x2000u /* bytes of the crash buffer the monitor reads (the buffer is 0x8000, the header's size field is about 0x9c0); also the scratch size */
#define GPU_RING_MAX_SLOTS 0x400u
#define GPU_MIN_CAP 8192u

struct gpu_args {
    u64 crash_pa;                     /* 0 = no crash part */
    u32 crash_bytes;                  /* 0 = GPU_CRASH_MAX */
    u64 ring_hdr, ring_data;          /* 0 = no ring part */
    u32 slots, n;                     /* ring slots (at most GPU_RING_MAX_SLOTS), entries to print (0 = 8) */
    u64 rec_pa;                       /* 0 = no rec part */
};

size_t dbg_hwprobe_format_gpu(const struct gpu_args *a, const struct agxlog_io *io, u8 *scratch, size_t nscratch, char *buf, size_t cap);

#endif

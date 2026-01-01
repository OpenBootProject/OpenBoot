/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* rdbench.exe \\.\PhysicalDrive<n> [options]: raw read speed of a disk, read-only (run with --help for the options).
 * rdbench.exe --cmp <file a> <file b>: compares two files byte for byte (WinPE has no fc); both are opened for reading only, b without the file cache. Without options: sequential 256 MiB in
 * 1 MiB reads at queue depth 32, then 10000 random 4 KiB reads at depth 1 and at depth 32, printed as rdbench_line prints them. With any option, one key=value
 * line per phase (rdbench_ext_line). Every thread opens the disk for reading only, so nothing here can write the disk. */

#include <windows.h>
#include <winioctl.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "rdbench_core.h"

#define HIST_US 100000u
#define MAX_THREADS 64u
#define MAX_QD 1024u

struct opts {
    u32 seq_mib, seq_kib, qd, threads, rand_count, rand_kib, cpu0;
    u64 seconds, span_gib, offset_gib, crc_mib;
    bool pin, ext, seq, rand1, randq;
};

struct thr {
    HANDLE disk, port;
    u8 *buf;
    OVERLAPPED *ov;
    LARGE_INTEGER *t0;
    u32 *hist, *freed;
    /* per phase */
    u32 qd, block, count;
    bool seq;
    u64 base, rng, span_blocks, deadline;
    /* result */
    u64 ios, bytes, sum_lat, stall_us;
    u32 max_lat, stalls;
};

static LARGE_INTEGER freq;

static u64 now_us(void)
{
    LARGE_INTEGER t;

    QueryPerformanceCounter(&t);
    return (u64)t.QuadPart * 1000000ull / (u64)freq.QuadPart;
}

static void die(const char *what, u64 offset, DWORD err)
{
    fprintf(stderr, "rdbench: %s at offset %llu, error %lu\n", what, (unsigned long long)offset, err);
    ExitProcess(1);
}

static u64 ov_offset(const OVERLAPPED *o)
{
    return ((u64)o->OffsetHigh << 32) | o->Offset;
}

/* One thread's share of a phase: `count` reads (or reads until the deadline) of `block` bytes at depth `qd` through its own handle and port. A read that
 * finishes at once is queued to the port too, so every read is reaped the same way; completions come back in any order, so a slot is reused only once reaped. */
static DWORD WINAPI worker(void *arg)
{
    struct thr *t = arg;
    u32 issued = 0, done = 0, nfree = t->qd;
    bool stop = false;

    for (u32 i = 0; i < t->qd; i++)
        t->freed[i] = i;
    t->ios = t->bytes = t->sum_lat = t->stall_us = 0;
    t->max_lat = t->stalls = 0;
    while (stop ? done < issued : done < t->count) {
        while (!stop && issued < t->count && nfree) {
            u32 slot = t->freed[nfree - 1];
            u64 offset = t->seq ? t->base + (u64)issued * t->block : rdbench_lba(&t->rng, t->span_blocks, 1) * t->block;
            OVERLAPPED *o = &t->ov[slot];

            memset(o, 0, sizeof(*o));
            o->Offset = (DWORD)offset;
            o->OffsetHigh = (DWORD)(offset >> 32);
            QueryPerformanceCounter(&t->t0[slot]);
            if (t->deadline && (u64)t->t0[slot].QuadPart >= t->deadline) {
                stop = true;
                break;
            }
            if (!ReadFile(t->disk, t->buf + (u64)slot * t->block, t->block, NULL, o) && GetLastError() != ERROR_IO_PENDING)
                die("ReadFile failed", offset, GetLastError());
            nfree--;
            issued++;
        }
        if (stop && done == issued)
            break;
        DWORD got;
        ULONG_PTR key;
        OVERLAPPED *o = NULL;
        LARGE_INTEGER tw, t1;

        QueryPerformanceCounter(&tw);
        if (!GetQueuedCompletionStatus(t->port, &got, &key, &o, INFINITE) || got != t->block)
            die("read failed or short", o ? ov_offset(o) : 0, GetLastError());
        QueryPerformanceCounter(&t1);
        u64 waited = (u64)(t1.QuadPart - tw.QuadPart) * 1000000ull / (u64)freq.QuadPart;
        if (waited >= RDBENCH_STALL_US) { /* nothing completed for that long with reads in flight */
            t->stalls++;
            t->stall_us += waited;
        }
        u32 slot = (u32)(o - t->ov);
        u64 lat = (u64)(t1.QuadPart - t->t0[slot].QuadPart) * 1000000ull / (u64)freq.QuadPart;
        t->hist[lat < HIST_US ? lat : HIST_US]++;
        t->sum_lat += lat;
        if (lat > t->max_lat)
            t->max_lat = (u32)lat;
        t->freed[nfree++] = slot;
        done++;
    }
    t->ios = done;
    t->bytes = (u64)done * t->block;
    return 0;
}

static u64 ft_us(FILETIME f)
{
    return (((u64)f.dwHighDateTime << 32) | f.dwLowDateTime) / 10;
}

static void cpu_times(u64 *user, u64 *kernel)
{
    FILETIME c, e, k, u;

    GetProcessTimes(GetCurrentProcess(), &c, &e, &k, &u);
    *user = ft_us(u);
    *kernel = ft_us(k);
}

/* Runs one phase on nthr threads and merges what they measured. */
static void phase(const char *name, struct thr *thr, u32 nthr, const struct opts *o, bool legacy, enum rdbench_kind kind)
{
    HANDLE h[MAX_THREADS];
    struct rdbench_ext e = {.phase = name, .threads = nthr, .qd = thr[0].qd, .block = thr[0].block};
    u32 *hist = calloc(HIST_US + 1, sizeof(u32));
    u64 u0, k0, u1, k1, start;
    char line[384];

    if (!hist)
        die("out of memory", 0, 0);
    cpu_times(&u0, &k0);
    start = now_us();
    if (o->seconds && !thr[0].seq) {
        LARGE_INTEGER t;

        QueryPerformanceCounter(&t);
        for (u32 i = 0; i < nthr; i++)
            thr[i].deadline = (u64)t.QuadPart + o->seconds * (u64)freq.QuadPart;
    }
    for (u32 i = 0; i < nthr; i++) {
        memset(thr[i].hist, 0, (HIST_US + 1) * sizeof(u32));
        h[i] = CreateThread(NULL, 0, worker, &thr[i], CREATE_SUSPENDED, NULL);
        if (!h[i])
            die("CreateThread failed", 0, GetLastError());
        if (o->pin)
            SetThreadAffinityMask(h[i], 1ull << ((o->cpu0 + i) % 64));
        ResumeThread(h[i]);
    }
    WaitForMultipleObjects(nthr, h, TRUE, INFINITE);
    e.st.elapsed_us = now_us() - start;
    cpu_times(&u1, &k1);
    e.user_us = u1 - u0;
    e.kernel_us = k1 - k0;
    for (u32 i = 0; i < nthr; i++) {
        CloseHandle(h[i]);
        for (u32 b = 0; b <= HIST_US; b++)
            hist[b] += thr[i].hist[b];
        e.st.ios += (u32)thr[i].ios;
        e.st.bytes += thr[i].bytes;
        e.st.sum_lat_us += thr[i].sum_lat;
        if (thr[i].max_lat > e.st.max_lat_us)
            e.st.max_lat_us = thr[i].max_lat;
        e.stalls += thr[i].stalls;
        e.stall_us += thr[i].stall_us;
    }
    e.p50_us = rdbench_pct(hist, HIST_US + 1, e.st.ios, 50, e.st.max_lat_us);
    e.p99_us = rdbench_pct(hist, HIST_US + 1, e.st.ios, 99, e.st.max_lat_us);
    free(hist);
    if ((legacy ? rdbench_line(line, sizeof(line), kind, &e.st) : rdbench_ext_line(line, sizeof(line), &e)) > 0)
        puts(line);
    fflush(stdout);
}

static void usage(FILE *f)
{
    fputs("usage: rdbench \\\\.\\PhysicalDrive<n> [options]   (read-only; no options: the fixed 3-line run)\n"
          "       rdbench --cmp <file a> <file b>          (read-only; exit 0 equal, 3 different, 1 cannot read)\n"
          "  --phase seq|rand1|randq|all  phases to run (default all): seq, random at qd1, random at --qd\n"
          "  --seq-size <MiB>   total sequential read, split evenly over the threads (default 256)\n"
          "  --seq-block <KiB>  sequential block (default 1024)\n"
          "  --offset <GiB>     where the sequential read starts (default 0)\n"
          "  --qd <n>           queue depth per thread for seq and randq (default 32); rand1 is always 1\n"
          "  --threads <n>      threads, each with its own handle and port (default 1); in flight = threads x qd\n"
          "  --cpu <n>          pin thread i to CPU n+i (implies --pin)\n"
          "  --pin              pin thread i to CPU i (default: not pinned, the scheduler places them)\n"
          "  --rand-count <n>   random reads per phase, split over the threads (default 10000)\n"
          "  --seconds <s>      random phases run for s seconds instead of a count\n"
          "  --rand-block <KiB> random block (default 4)\n"
          "  --span <GiB>       random offsets cover the first n GiB (default the whole disk)\n"
          "  --crc <MiB>        instead of the phases: read that much from --offset in 1 MiB blocks and print its CRC32 (zlib)\n"
          "  --help\n"
          "With any option each phase prints one line: rdbench: phase= bytes= seconds= mbps= iops= ios= lat_avg_us= lat_p50_us= lat_p99_us= lat_max_us=\n"
          "threads= qd= block= user_us= kernel_us= cpu_us_per_io= stalls= stall_us= (waits of 5 ms or more for a completion), then 'rdbench: done'.\n"
          "--cmp prints: rdbench: cmp a_bytes= b_bytes= compared= crc32= result=equal|differ [first_diff=]\n", f);
}

static bool num(const char *s, u64 *v)
{
    char *end;

    if (!*s)
        return false;
    *v = strtoull(s, &end, 10);
    return !*end;
}

/* 0 = ok, 1 = bad usage, 2 = --help */
static int parse(int argc, char **argv, struct opts *o)
{
    for (int i = 2; i < argc; i++) {
        const char *a = argv[i];
        u64 v;

        if (!strcmp(a, "--help"))
            return 2;
        o->ext = true;
        if (!strcmp(a, "--pin")) {
            o->pin = true;
            continue;
        }
        if (i + 1 >= argc)
            return 1;
        const char *val = argv[++i];

        if (!strcmp(a, "--phase")) {
            o->seq = o->rand1 = o->randq = false;
            if (!strcmp(val, "seq"))
                o->seq = true;
            else if (!strcmp(val, "rand1"))
                o->rand1 = true;
            else if (!strcmp(val, "randq"))
                o->randq = true;
            else if (!strcmp(val, "all"))
                o->seq = o->rand1 = o->randq = true;
            else
                return 1;
            continue;
        }
        if (!num(val, &v) || (!v && strcmp(a, "--offset") && strcmp(a, "--cpu")) || v > 0xffffffffull)
            return 1;
        if (!strcmp(a, "--seq-size"))
            o->seq_mib = (u32)v;
        else if (!strcmp(a, "--seq-block"))
            o->seq_kib = (u32)v;
        else if (!strcmp(a, "--qd"))
            o->qd = (u32)v;
        else if (!strcmp(a, "--threads"))
            o->threads = (u32)v;
        else if (!strcmp(a, "--rand-count"))
            o->rand_count = (u32)v;
        else if (!strcmp(a, "--seconds"))
            o->seconds = v;
        else if (!strcmp(a, "--rand-block"))
            o->rand_kib = (u32)v;
        else if (!strcmp(a, "--crc"))
            o->crc_mib = v;
        else if (!strcmp(a, "--span"))
            o->span_gib = v;
        else if (!strcmp(a, "--cpu")) {
            o->cpu0 = (u32)v;
            o->pin = true;
        } else if (!strcmp(a, "--offset"))
            o->offset_gib = v;
        else
            return 1;
    }
    return 0;
}

static bool valid(const struct opts *o)
{
    return o->threads <= MAX_THREADS && o->qd <= MAX_QD && o->seq_kib % 4 == 0 && o->rand_kib % 4 == 0 && o->seq_kib <= 16384 && o->rand_kib <= 16384 &&
           o->seq_mib < (1u << 30) && o->rand_count < (1u << 30) && o->seconds < 86400 && o->span_gib < (1u << 20) && o->offset_gib < (1u << 20);
}

#define CMP_CHUNK (1u << 20)

/* One chunk of a file opened without the file cache: whole sectors are asked for, the end of the file answers short (0 bytes at the end). */
static bool cmp_read(HANDLE h, u8 *buf, DWORD *got)
{
    *got = 0;
    return ReadFile(h, buf, CMP_CHUNK, got, NULL) || GetLastError() == ERROR_HANDLE_EOF;
}

/* --cmp: 0 equal, 3 different (sizes or bytes), 1 a file cannot be opened or read. b is read without the file cache, so after a dismount its bytes come
 * from the disk; a is read through the cache (it is the source, usually on the RAM disk). */
static int compare(const char *pa, const char *pb)
{
    HANDLE a = CreateFileA(pa, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    HANDLE b = CreateFileA(pb, GENERIC_READ, FILE_SHARE_READ, NULL, OPEN_EXISTING, FILE_FLAG_NO_BUFFERING | FILE_FLAG_SEQUENTIAL_SCAN, NULL);
    u8 *ba = VirtualAlloc(NULL, CMP_CHUNK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    u8 *bb = VirtualAlloc(NULL, CMP_CHUNK, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    LARGE_INTEGER sa, sb;
    u64 at = 0;
    u32 crc = 0;

    if (a == INVALID_HANDLE_VALUE || b == INVALID_HANDLE_VALUE || !ba || !bb || !GetFileSizeEx(a, &sa) || !GetFileSizeEx(b, &sb)) {
        fprintf(stderr, "rdbench: cmp cannot open %s, error %lu\n", a == INVALID_HANDLE_VALUE ? pa : pb, GetLastError());
        return 1;
    }
    for (;;) {
        DWORD na, nb;
        u32 n, d;

        if (!cmp_read(a, ba, &na) || !cmp_read(b, bb, &nb)) {
            fprintf(stderr, "rdbench: cmp read failed at offset %llu, error %lu\n", (unsigned long long)at, GetLastError());
            return 1;
        }
        n = na < nb ? na : nb;
        d = rdbench_first_diff(ba, bb, n);
        crc = rdbench_crc32(crc, bb, d);
        at += d;
        if (d < n || na != nb) {
            printf("rdbench: cmp a_bytes=%llu b_bytes=%llu compared=%llu crc32=0x%08x result=differ first_diff=%llu\n", (unsigned long long)sa.QuadPart,
                   (unsigned long long)sb.QuadPart, (unsigned long long)at, crc, (unsigned long long)at);
            return 3;
        }
        if (!n)
            break;
    }
    if (sa.QuadPart != sb.QuadPart || (u64)sa.QuadPart != at) { /* the sizes the file system reports are part of what was written */
        printf("rdbench: cmp a_bytes=%llu b_bytes=%llu compared=%llu crc32=0x%08x result=differ\n", (unsigned long long)sa.QuadPart,
               (unsigned long long)sb.QuadPart, (unsigned long long)at, crc);
        return 3;
    }
    printf("rdbench: cmp a_bytes=%llu b_bytes=%llu compared=%llu crc32=0x%08x result=equal\n", (unsigned long long)sa.QuadPart, (unsigned long long)sb.QuadPart,
           (unsigned long long)at, crc);
    return 0;
}

int main(int argc, char **argv)
{
    struct opts o = {256, 1024, 32, 1, 10000, 4, 0, 0, 0, false, false, true, true, true};
    GET_LENGTH_INFORMATION len;
    DWORD ret;

    if (argc >= 2 && !strcmp(argv[1], "--help")) {
        usage(stdout);
        return 0;
    }
    if (argc >= 2 && !strcmp(argv[1], "--cmp")) {
        if (argc != 4) {
            usage(stderr);
            return 2;
        }
        return compare(argv[2], argv[3]);
    }
    int pr = argc < 2 ? 1 : parse(argc, argv, &o);

    if (pr == 2) {
        usage(stdout);
        return 0;
    }
    if (pr || !valid(&o) || !o.threads || !o.qd || !o.seq_kib || !o.rand_kib) {
        usage(stderr);
        return 2;
    }
    HANDLE first = INVALID_HANDLE_VALUE;
    struct thr *thr = calloc(o.threads, sizeof(*thr));
    u64 disk_bytes, maxblock = (u64)(o.seq_kib > o.rand_kib ? o.seq_kib : o.rand_kib) << 10;

    if (!thr)
        die("out of memory", 0, 0);
    QueryPerformanceFrequency(&freq);
    for (u32 i = 0; i < o.threads; i++) {
        struct thr *t = &thr[i];

        t->disk = CreateFileA(argv[1], GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, NULL, OPEN_EXISTING,
                              FILE_FLAG_NO_BUFFERING | FILE_FLAG_OVERLAPPED, NULL);
        if (t->disk == INVALID_HANDLE_VALUE) {
            fprintf(stderr, "rdbench: cannot open %s, error %lu\n", argv[1], GetLastError());
            return 1;
        }
        if (first == INVALID_HANDLE_VALUE)
            first = t->disk;
        t->port = CreateIoCompletionPort(t->disk, NULL, 0, 0);
        t->buf = VirtualAlloc(NULL, maxblock * o.qd, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE); /* page aligned, as unbuffered reads need; once per thread */
        t->ov = calloc(o.qd, sizeof(OVERLAPPED));
        t->t0 = calloc(o.qd, sizeof(LARGE_INTEGER));
        t->hist = calloc(HIST_US + 1, sizeof(u32));
        t->freed = calloc(o.qd, sizeof(u32));
        if (!t->port || !t->buf || !t->ov || !t->t0 || !t->hist || !t->freed) {
            fprintf(stderr, "rdbench: no completion port or no memory for thread %u\n", i);
            return 1;
        }
    }
    if (!DeviceIoControl(first, IOCTL_DISK_GET_LENGTH_INFO, NULL, 0, &len, sizeof(len), &ret, NULL)) {
        fprintf(stderr, "rdbench: no disk length, error %lu\n", GetLastError());
        return 1;
    }
    disk_bytes = (u64)len.Length.QuadPart;
    if (disk_bytes < (256ull << 20)) {
        fprintf(stderr, "rdbench: a disk under 256 MiB\n");
        return 1;
    }

    if (o.crc_mib) { /* what the disk holds, for a comparison with a reader that does not go through this driver */
        u32 crc = 0;
        u64 at = o.offset_gib << 30;
        HANDLE ev = CreateEventA(NULL, TRUE, FALSE, NULL); /* the handle has a completion port: an event with the low bit set keeps this read off it */

        if (!ev)
            die("no event", 0, GetLastError());

        if (at + (o.crc_mib << 20) > disk_bytes) {
            fprintf(stderr, "rdbench: the --crc range does not fit the disk\n");
            return 2;
        }
        for (u64 m = 0; m < o.crc_mib; m++, at += 1 << 20) {
            OVERLAPPED ov = {0};
            DWORD got = 0;

            ov.Offset = (DWORD)at, ov.OffsetHigh = (DWORD)(at >> 32);
            ov.hEvent = (HANDLE)((ULONG_PTR)ev | 1);
            ResetEvent(ev);
            if ((!ReadFile(first, thr[0].buf, 1 << 20, NULL, &ov) && GetLastError() != ERROR_IO_PENDING) ||
                !GetOverlappedResult(first, &ov, &got, TRUE) || got != (1 << 20))
                die("crc read failed or short", at, GetLastError());
            crc = rdbench_crc32(crc, thr[0].buf, 1u << 20);
        }
        printf("rdbench: crc offset-gib=%llu bytes=%llu crc32=0x%08x\n", (unsigned long long)o.offset_gib, (unsigned long long)(o.crc_mib << 20), crc);
        puts("rdbench: done");
        return 0;
    }

    u64 span = o.span_gib ? o.span_gib << 30 : disk_bytes;
    u64 seq_block = (u64)o.seq_kib << 10, rand_block = (u64)o.rand_kib << 10;
    u64 seq_chunk = ((u64)o.seq_mib << 20) / o.threads / seq_block * seq_block; /* bytes each thread reads, whole blocks */
    u64 seq_start = o.offset_gib << 30;

    if (span > disk_bytes || span < rand_block || (o.seq && (!seq_chunk || seq_start + seq_chunk * o.threads > disk_bytes))) {
        fprintf(stderr, "rdbench: the sequential range or the span does not fit the disk (%llu bytes) or a thread gets less than one block\n",
                (unsigned long long)disk_bytes);
        return 2;
    }
    if (o.seq) {
        for (u32 i = 0; i < o.threads; i++) {
            thr[i].seq = true;
            thr[i].qd = o.qd;
            thr[i].block = (u32)seq_block;
            thr[i].count = (u32)(seq_chunk / seq_block);
            thr[i].base = seq_start + (u64)i * seq_chunk;
            thr[i].deadline = 0;
        }
        phase("seq", thr, o.threads, &o, !o.ext, RDBENCH_SEQ);
    }
    for (int pass = 0; pass < 2; pass++) {
        if (!(pass ? o.randq : o.rand1))
            continue;
        for (u32 i = 0; i < o.threads; i++) {
            thr[i].seq = false;
            thr[i].qd = pass ? o.qd : 1;
            thr[i].block = (u32)rand_block;
            thr[i].count = o.seconds ? 0x7fffffffu : o.rand_count / o.threads + (i == 0 ? o.rand_count % o.threads : 0);
            thr[i].rng = 1 + (u64)i * 0x9E3779B97F4A7C15ull;
            thr[i].span_blocks = span / rand_block;
        }
        phase(pass ? "randq" : "rand1", thr, o.threads, &o, !o.ext, pass ? RDBENCH_RD4K_QD32 : RDBENCH_RD4K_QD1);
    }
    if (o.ext)
        puts("rdbench: done");
    return 0;
}

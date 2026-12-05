// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_dcache.c - the persistent on-disk shader cache (agxumd_dcache.h, SHADERCACHE.md). */
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agxumd_dcache.h"

#if defined(_WIN32)
#include <windows.h>
#define DC_SEP '\\'
#define DC_PATH 700
#define DC_TICKS 10000000ull          /* FILETIME: 100 ns */
#else
#include <dirent.h>
#include <time.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#define DC_SEP '/'
#define DC_PATH 700
#define DC_TICKS 1000000000ull        /* ns */
#endif

/* ------------------------------------------------------------------------------------------------ */
/* SHA-256 (FIPS 180-4)                                                                              */
/* ------------------------------------------------------------------------------------------------ */

static const uint32_t sha_k[64] = {
    0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3, 0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174,
    0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da, 0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967,
    0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13, 0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
    0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208, 0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2 };

#define ROR(x, n) (((x) >> (n)) | ((x) << (32 - (n))))

static void sha_block(agx_sha256 *s, const uint8_t *p)
{
    uint32_t w[64], a, b, c, d, e, f, g, h, t1, t2;
    int i;

    for (i = 0; i < 16; i++)
        w[i] = (uint32_t)p[4 * i] << 24 | (uint32_t)p[4 * i + 1] << 16 | (uint32_t)p[4 * i + 2] << 8 | p[4 * i + 3];
    for (i = 16; i < 64; i++)
        w[i] = w[i - 16] + (ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3)) + w[i - 7] + (ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10));
    a = s->h[0]; b = s->h[1]; c = s->h[2]; d = s->h[3]; e = s->h[4]; f = s->h[5]; g = s->h[6]; h = s->h[7];
    for (i = 0; i < 64; i++) {
        t1 = h + (ROR(e, 6) ^ ROR(e, 11) ^ ROR(e, 25)) + ((e & f) ^ (~e & g)) + sha_k[i] + w[i];
        t2 = (ROR(a, 2) ^ ROR(a, 13) ^ ROR(a, 22)) + ((a & b) ^ (a & c) ^ (b & c));
        h = g; g = f; f = e; e = d + t1; d = c; c = b; b = a; a = t1 + t2;
    }
    s->h[0] += a; s->h[1] += b; s->h[2] += c; s->h[3] += d; s->h[4] += e; s->h[5] += f; s->h[6] += g; s->h[7] += h;
}

void agx_sha256_init(agx_sha256 *s)
{
    static const uint32_t h0[8] = { 0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19 };

    memcpy(s->h, h0, sizeof h0);
    s->n = 0;
}

void agx_sha256_update(agx_sha256 *s, const void *data, size_t n)
{
    const uint8_t *p = (const uint8_t *)data;

    while (n) {
        size_t used = (size_t)(s->n & 63u), take = 64u - used < n ? 64u - used : n;

        memcpy(s->buf + used, p, take);
        s->n += take;
        p += take;
        n -= take;
        if ((s->n & 63u) == 0)
            sha_block(s, s->buf);
    }
}

void agx_sha256_final(agx_sha256 *s, uint8_t out[32])
{
    uint64_t bits = s->n * 8u;
    uint8_t pad = 0x80, z = 0, len[8];
    int i;

    agx_sha256_update(s, &pad, 1);
    while ((s->n & 63u) != 56u)
        agx_sha256_update(s, &z, 1);
    for (i = 0; i < 8; i++)
        len[i] = (uint8_t)(bits >> (56 - 8 * i));
    agx_sha256_update(s, len, 8);
    for (i = 0; i < 32; i++)
        out[i] = (uint8_t)(s->h[i >> 2] >> (24 - 8 * (i & 3)));
}

/* ------------------------------------------------------------------------------------------------ */
/* the few file operations, Win32 or POSIX                                                           */
/* ------------------------------------------------------------------------------------------------ */

typedef struct dc_ent { char name[80]; uint64_t size, mtime; } dc_ent;

#if defined(_WIN32)
static int os_mkdir(const char *p) { return CreateDirectoryA(p, NULL) || GetLastError() == ERROR_ALREADY_EXISTS ? 0 : -1; }
static unsigned long os_pid(void) { return (unsigned long)GetCurrentProcessId(); }
static int os_remove(const char *p) { return DeleteFileA(p) ? 0 : -1; }
#ifndef FILE_RENAME_FLAG_POSIX_SEMANTICS
#define FILE_RENAME_FLAG_REPLACE_IF_EXISTS 0x1
#define FILE_RENAME_FLAG_POSIX_SEMANTICS 0x2
#endif
/* replace `to` even while another process reads it (opened with FILE_SHARE_DELETE): the POSIX rename of Windows 10 1607+ (NTFS); MoveFileEx where that is refused */
static int os_rename(const char *from, const char *to)
{
    union { FILE_RENAME_INFO i; uint8_t b[sizeof(FILE_RENAME_INFO) + DC_PATH * sizeof(WCHAR)]; } u;
    HANDLE h = CreateFileA(from, DELETE | SYNCHRONIZE, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    int wn, ok = 0;

    if (h != INVALID_HANDLE_VALUE) {
        memset(&u, 0, sizeof u);
        wn = MultiByteToWideChar(CP_ACP, 0, to, -1, u.i.FileName, DC_PATH);
        if (wn > 0) {
            u.i.Flags = FILE_RENAME_FLAG_REPLACE_IF_EXISTS | FILE_RENAME_FLAG_POSIX_SEMANTICS;
            u.i.FileNameLength = (DWORD)((wn - 1) * sizeof(WCHAR));
            ok = SetFileInformationByHandle(h, FileRenameInfoEx, &u.i, (DWORD)sizeof u) != 0;
        }
        CloseHandle(h);
    }
    return ok || MoveFileExA(from, to, MOVEFILE_REPLACE_EXISTING) ? 0 : -1;
}

/* exclusive create of a new file + write all; 0 ok */
static int os_write_new(const char *p, const void *a, size_t na, const void *b, size_t nb)
{
    HANDLE h = CreateFileA(p, GENERIC_WRITE, 0, NULL, CREATE_NEW, FILE_ATTRIBUTE_NORMAL, NULL);
    DWORD w1 = 0, w2 = 0;
    int ok;

    if (h == INVALID_HANDLE_VALUE)
        return -1;
    ok = WriteFile(h, a, (DWORD)na, &w1, NULL) && w1 == na && (!nb || (WriteFile(h, b, (DWORD)nb, &w2, NULL) && w2 == nb));
    ok = CloseHandle(h) && ok;
    return ok ? 0 : -1;
}

/* the whole file (at most max bytes; a larger one is refused); shared for delete so a concurrent rename / eviction is never blocked by a reader */
static uint8_t *os_read_all(const char *p, size_t max, size_t *len)
{
    HANDLE h = CreateFileA(p, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, NULL);
    LARGE_INTEGER sz;
    uint8_t *b = NULL;
    DWORD got = 0;

    if (h == INVALID_HANDLE_VALUE)
        return NULL;
    if (GetFileSizeEx(h, &sz) && sz.QuadPart >= 0 && (uint64_t)sz.QuadPart <= max && (b = (uint8_t *)malloc(sz.QuadPart ? (size_t)sz.QuadPart : 1)) != NULL) {
        if (!ReadFile(h, b, (DWORD)sz.QuadPart, &got, NULL) || got != (DWORD)sz.QuadPart) {
            free(b);
            b = NULL;
        } else {
            *len = (size_t)sz.QuadPart;
        }
    }
    CloseHandle(h);
    return b;
}

/* the *.bin / *.tmp files of dir; returns the count (realloc'd array), -1 on failure */
static int os_list(const char *dir, dc_ent **out)
{
    char pat[DC_PATH];
    WIN32_FIND_DATAA fd;
    HANDLE h;
    int n = 0, cap = 0;

    *out = NULL;
    snprintf(pat, sizeof pat, "%s\\*", dir);
    h = FindFirstFileA(pat, &fd);
    if (h == INVALID_HANDLE_VALUE)
        return -1;
    do {
        size_t l = strlen(fd.cFileName);

        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || l < 5 || l >= sizeof(*out)->name || (strcmp(fd.cFileName + l - 4, ".bin") && strcmp(fd.cFileName + l - 4, ".tmp")))
            continue;
        if (n == cap) {
            dc_ent *g = (dc_ent *)realloc(*out, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *g);
            if (!g)
                break;
            *out = g;
        }
        memcpy((*out)[n].name, fd.cFileName, l + 1);
        (*out)[n].size = (uint64_t)fd.nFileSizeHigh << 32 | fd.nFileSizeLow;
        (*out)[n].mtime = (uint64_t)fd.ftLastWriteTime.dwHighDateTime << 32 | fd.ftLastWriteTime.dwLowDateTime;   /* 100 ns ticks */
        n++;
    } while (FindNextFileA(h, &fd));
    FindClose(h);
    return n;
}

static uint64_t os_now(void)
{
    FILETIME ft;

    GetSystemTimeAsFileTime(&ft);
    return (uint64_t)ft.dwHighDateTime << 32 | ft.dwLowDateTime;
}

void agx_dcache_module_id(char *out, size_t cap)
{
    HMODULE m = NULL;

    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)(uintptr_t)&agx_dcache_module_id, &m) && m) {
        const IMAGE_DOS_HEADER *d = (const IMAGE_DOS_HEADER *)m;
        const IMAGE_NT_HEADERS *nt = (const IMAGE_NT_HEADERS *)((const uint8_t *)m + d->e_lfanew);

        snprintf(out, cap, "pe %08lx %08lx %08lx", (unsigned long)nt->FileHeader.TimeDateStamp, (unsigned long)nt->OptionalHeader.SizeOfImage, (unsigned long)nt->OptionalHeader.CheckSum);
        return;
    }
    snprintf(out, cap, "pe unknown");
}
#else
static int os_mkdir(const char *p) { return mkdir(p, 0777) == 0 || errno == EEXIST ? 0 : -1; }
static unsigned long os_pid(void) { return (unsigned long)getpid(); }
static int os_remove(const char *p) { return unlink(p); }
static int os_rename(const char *from, const char *to) { return rename(from, to); }

static int write_full(int fd, const void *p, size_t n)
{
    const uint8_t *b = (const uint8_t *)p;

    while (n) {
        ssize_t w = write(fd, b, n);
        if (w <= 0)
            return -1;
        b += w;
        n -= (size_t)w;
    }
    return 0;
}

static int os_write_new(const char *p, const void *a, size_t na, const void *b, size_t nb)
{
    int fd = open(p, O_WRONLY | O_CREAT | O_EXCL, 0666), ok;

    if (fd < 0)
        return -1;
    ok = write_full(fd, a, na) == 0 && (!nb || write_full(fd, b, nb) == 0);
    ok = close(fd) == 0 && ok;
    return ok ? 0 : -1;
}

static uint8_t *os_read_all(const char *p, size_t max, size_t *len)
{
    int fd = open(p, O_RDONLY);
    struct stat st;
    uint8_t *b = NULL;

    if (fd < 0)
        return NULL;
    if (fstat(fd, &st) == 0 && st.st_size >= 0 && (uint64_t)st.st_size <= max && (b = (uint8_t *)malloc(st.st_size ? (size_t)st.st_size : 1)) != NULL) {
        size_t got = 0;

        while (got < (size_t)st.st_size) {
            ssize_t r = read(fd, b + got, (size_t)st.st_size - got);
            if (r <= 0)
                break;
            got += (size_t)r;
        }
        if (got != (size_t)st.st_size) {
            free(b);
            b = NULL;
        } else {
            *len = got;
        }
    }
    close(fd);
    return b;
}

static int os_list(const char *dir, dc_ent **out)
{
    DIR *d = opendir(dir);
    struct dirent *de;
    int n = 0, cap = 0;

    *out = NULL;
    if (!d)
        return -1;
    while ((de = readdir(d)) != NULL) {
        size_t l = strlen(de->d_name);
        char p[DC_PATH];
        struct stat st;

        if (l < 5 || l >= sizeof(*out)->name || (strcmp(de->d_name + l - 4, ".bin") && strcmp(de->d_name + l - 4, ".tmp")))
            continue;
        snprintf(p, sizeof p, "%s/%s", dir, de->d_name);
        if (stat(p, &st) != 0 || !S_ISREG(st.st_mode))
            continue;
        if (n == cap) {
            dc_ent *g = (dc_ent *)realloc(*out, (size_t)(cap = cap ? cap * 2 : 64) * sizeof *g);
            if (!g)
                break;
            *out = g;
        }
        memcpy((*out)[n].name, de->d_name, l + 1);
        (*out)[n].size = (uint64_t)st.st_size;
        (*out)[n].mtime = (uint64_t)st.st_mtim.tv_sec * DC_TICKS + (uint64_t)st.st_mtim.tv_nsec;
        n++;
    }
    closedir(d);
    return n;
}

static uint64_t os_now(void) { return (uint64_t)time(NULL) * DC_TICKS; }

void agx_dcache_module_id(char *out, size_t cap)
{
    struct stat st;

    if (stat("/proc/self/exe", &st) == 0)
        snprintf(out, cap, "exe %llu %llu", (unsigned long long)st.st_size, (unsigned long long)st.st_mtime);
    else
        snprintf(out, cap, "exe unknown");
}
#endif

/* ------------------------------------------------------------------------------------------------ */
/* the cache                                                                                         */
/* ------------------------------------------------------------------------------------------------ */

struct agx_dcache {
    char dir[260];
    uint64_t cap, added;            /* bytes written since the last size scan (a scan runs on the first put and then every cap / 16 bytes) */
    int scanned;
    unsigned long pid;
    uint32_t seq;
    agx_dcache_stats st;
    agx_dcache_log_fn log;
    void *log_user;
};

static const char dc_magic[8] = { 'A', 'G', 'X', 'D', 'S', 'C', '0', '1' };

static void dlog(const agx_dcache *c, const char *fmt, ...)
{
    char line[512];
    va_list ap;

    if (!c->log)
        return;
    va_start(ap, fmt);
    vsnprintf(line, sizeof line, fmt, ap);
    va_end(ap);
    c->log(c->log_user, line);
}

static void put32(uint8_t *p, uint32_t v) { p[0] = (uint8_t)v; p[1] = (uint8_t)(v >> 8); p[2] = (uint8_t)(v >> 16); p[3] = (uint8_t)(v >> 24); }
static uint32_t get32(const uint8_t *p) { return (uint32_t)p[0] | (uint32_t)p[1] << 8 | (uint32_t)p[2] << 16 | (uint32_t)p[3] << 24; }
static void put64(uint8_t *p, uint64_t v) { put32(p, (uint32_t)v); put32(p + 4, (uint32_t)(v >> 32)); }
static uint64_t get64(const uint8_t *p) { return (uint64_t)get32(p) | (uint64_t)get32(p + 4) << 32; }

/* mkdir -p */
static int make_dirs(const char *dir)
{
    char p[260];
    size_t i, n = strlen(dir);

    if (n == 0 || n >= sizeof p)
        return -1;
    memcpy(p, dir, n + 1);
    for (i = 1; i < n; i++)
        if (p[i] == '/' || p[i] == '\\') {
            if (p[i - 1] == ':' || p[i - 1] == '/' || p[i - 1] == '\\')
                continue;                       /* "C:\" and "\\server\" */
            p[i] = 0;
            (void)os_mkdir(p);
            p[i] = dir[i];
        }
    return os_mkdir(p);
}

static void temp_path(agx_dcache *c, const char *stem, char *out, size_t cap)
{
    snprintf(out, cap, "%s%c%s.%lu.%p.%u.tmp", c->dir, DC_SEP, stem, c->pid, (void *)c, (unsigned)++c->seq);
}

/* the directory exists (or was made) and a file can be created in it */
static int dir_usable(agx_dcache *c, const char *dir)
{
    char probe[DC_PATH];
    const uint8_t z = 0;

    if (!dir || !dir[0] || strlen(dir) >= sizeof c->dir - 100)
        return 0;
    if (make_dirs(dir) != 0)
        return 0;
    snprintf(c->dir, sizeof c->dir, "%s", dir);
    temp_path(c, "probe", probe, sizeof probe);
    if (os_write_new(probe, &z, 1, NULL, 0) != 0)
        return 0;
    (void)os_remove(probe);
    return 1;
}

agx_dcache *agx_dcache_open(const char *dir, const char *fallback, uint64_t cap_bytes, agx_dcache_log_fn log, void *log_user)
{
    agx_dcache *c = (agx_dcache *)calloc(1, sizeof *c);

    if (!c)
        return NULL;
    c->log = log;
    c->log_user = log_user;
    c->pid = os_pid();
    c->cap = cap_bytes ? cap_bytes : AGX_DCACHE_DEFAULT_CAP;
    if (dir_usable(c, dir)) {
        dlog(c, "dcache: shader disk cache %s (cap %llu MB)", c->dir, (unsigned long long)(c->cap >> 20));
        return c;
    }
    if (dir_usable(c, fallback)) {
        dlog(c, "dcache: %s is not writable: shader disk cache %s (cap %llu MB)", dir ? dir : "(none)", c->dir, (unsigned long long)(c->cap >> 20));
        return c;
    }
    if (log) {
        char line[600];

        snprintf(line, sizeof line, "dcache: no writable shader disk cache directory (%s, %s): every shader is compiled", dir ? dir : "(none)", fallback ? fallback : "(none)");
        log(log_user, line);
    }
    free(c);
    return NULL;
}

int agx_dcache_choose_dir(const agx_dcache_ident *id, char *out, size_t cap, int *admin_only)
{
    int n;

    *admin_only = id->is_system ? 1 : 0;
    if (id->override_dir && id->override_dir[0])
        n = snprintf(out, cap, "%s", id->override_dir);
    else if (id->is_system)
        n = (id->programdata && id->programdata[0]) ? snprintf(out, cap, "%s\\OpenBoot-agxumd-shadercache", id->programdata) : -1;
    else
        n = (id->localappdata && id->localappdata[0]) ? snprintf(out, cap, "%s\\OpenBoot\\agxumd\\shadercache", id->localappdata) : -1;
    if (n < 0 || (size_t)n >= cap) {
        if (cap)
            out[0] = 0;
        return -1;
    }
    return 0;
}

/* FILE_WRITE_DATA, APPEND, WRITE_EA, DELETE_CHILD, WRITE_ATTRIBUTES, DELETE, WRITE_DAC, WRITE_OWNER, GENERIC_ALL, GENERIC_WRITE, MAXIMUM_ALLOWED */
#define AGX_WRITE_LIKE (0x00000002u | 0x00000004u | 0x00000010u | 0x00000040u | 0x00000100u | 0x00010000u | 0x00040000u | 0x00080000u | 0x10000000u | 0x40000000u | 0x02000000u)
int agx_dcache_acl_ok(int owner_class, const agx_dcache_ace *aces, unsigned n, int admin_only, const char **why)
{
    const char *w = NULL;
    unsigned i;
    int priv = (owner_class == AGX_SID_SYSTEM || owner_class == AGX_SID_ADMINS);

    if (!priv && !(!admin_only && owner_class == AGX_SID_SELF))
        w = "owner is not SYSTEM / Administrators";
    for (i = 0; !w && i < n; i++) {
        int c = aces[i].sid_class;

        if (!aces[i].allow || !(aces[i].mask & AGX_WRITE_LIKE))
            continue;
        if (c == AGX_SID_SYSTEM || c == AGX_SID_ADMINS || c == AGX_SID_CREATOR || (!admin_only && c == AGX_SID_SELF))
            continue;
        w = "a principal other than SYSTEM / Administrators can write";
    }
    if (why)
        *why = w;
    return w == NULL;
}

void agx_dcache_close(agx_dcache *c)
{
    if (!c)
        return;
    dlog(c, "dcache: %u hits, %u misses, %u bad entries, %u writes (%u failed), %u evicted", c->st.hits, c->st.misses, c->st.bad, c->st.writes, c->st.write_fails, c->st.evicted);
    free(c);
}

const char *agx_dcache_dir(const agx_dcache *c) { return c ? c->dir : ""; }

void agx_dcache_get_stats(const agx_dcache *c, agx_dcache_stats *out)
{
    if (c)
        *out = c->st;
    else
        memset(out, 0, sizeof *out);
}

static void hex(const uint8_t *k, char *out)
{
    static const char d[] = "0123456789abcdef";
    unsigned i;

    for (i = 0; i < AGX_DCACHE_KEY_BYTES; i++) {
        out[2 * i] = d[k[i] >> 4];
        out[2 * i + 1] = d[k[i] & 15];
    }
    out[2 * AGX_DCACHE_KEY_BYTES] = 0;
}

void agx_dcache_entry_path(const agx_dcache *c, const uint8_t key[AGX_DCACHE_KEY_BYTES], char *out, size_t cap)
{
    char h[2 * AGX_DCACHE_KEY_BYTES + 1];

    hex(key, h);
    snprintf(out, cap, "%s%c%s.bin", c->dir, DC_SEP, h);
}

int agx_dcache_get(agx_dcache *c, const uint8_t key[AGX_DCACHE_KEY_BYTES], uint8_t **val, size_t *len)
{
    char p[DC_PATH];
    uint8_t *b, sum[32];
    size_t n = 0;
    const char *bad = NULL;
    agx_sha256 s;

    if (!c)
        return 0;
    agx_dcache_entry_path(c, key, p, sizeof p);
    b = os_read_all(p, AGX_DCACHE_HDR_BYTES + (size_t)AGX_DCACHE_MAX_PAYLOAD, &n);
    if (!b) {
        c->st.misses++;
        return 0;
    }
    if (n < AGX_DCACHE_HDR_BYTES)
        bad = "shorter than its header";
    else if (memcmp(b, dc_magic, 8) != 0)
        bad = "not an entry (magic)";
    else if (get32(b + 8) != AGX_DCACHE_VERSION || get32(b + 12) != AGX_DCACHE_HDR_BYTES)
        bad = "another format version";
    else if (memcmp(b + 16, key, AGX_DCACHE_KEY_BYTES) != 0)
        bad = "another key";
    else if (get64(b + 48) != n - AGX_DCACHE_HDR_BYTES)
        bad = "truncated or extended";
    else {
        agx_sha256_init(&s);
        agx_sha256_update(&s, b + AGX_DCACHE_HDR_BYTES, n - AGX_DCACHE_HDR_BYTES);
        agx_sha256_final(&s, sum);
        if (memcmp(sum, b + 56, 32) != 0)
            bad = "checksum";
    }
    if (bad) {
        c->st.bad++;
        c->st.misses++;
        dlog(c, "dcache: ignored a bad entry %s (%s); it is rewritten after the compile", p, bad);
        free(b);
        return 0;
    }
    n -= AGX_DCACHE_HDR_BYTES;
    memmove(b, b + AGX_DCACHE_HDR_BYTES, n);
    *val = b;
    *len = n;
    c->st.hits++;
    return 1;
}

static int ent_older(const void *a, const void *b)
{
    const dc_ent *x = (const dc_ent *)a, *y = (const dc_ent *)b;

    return x->mtime < y->mtime ? -1 : x->mtime > y->mtime ? 1 : strcmp(x->name, y->name);
}

/* the size cap: when the entries pass it, the oldest-written go (never `keep`, the entry just written) until 3/4 of the cap is left; temp files older than 10 minutes (a writer that died) go too */
static void enforce_cap(agx_dcache *c, const char *keep)
{
    dc_ent *e = NULL;
    int n = os_list(c->dir, &e), i;
    uint64_t total = 0, now = os_now();
    char p[DC_PATH];

    for (i = 0; i < n; i++) {
        size_t l = strlen(e[i].name);

        if (strcmp(e[i].name + l - 4, ".tmp") == 0) {
            if (e[i].mtime + 600u * DC_TICKS < now) {
                snprintf(p, sizeof p, "%s%c%s", c->dir, DC_SEP, e[i].name);
                (void)os_remove(p);
            }
            e[i].size = 0;
            e[i].mtime = UINT64_MAX;        /* never an eviction candidate */
        }
        total += e[i].size;
    }
    if (n > 0 && total > c->cap) {
        uint64_t target = c->cap / 4 * 3;

        qsort(e, (size_t)n, sizeof *e, ent_older);
        for (i = 0; i < n && total > target; i++) {
            if (e[i].mtime == UINT64_MAX || strcmp(e[i].name, keep) == 0)
                continue;
            snprintf(p, sizeof p, "%s%c%s", c->dir, DC_SEP, e[i].name);
            if (os_remove(p) == 0) {
                total -= e[i].size;
                c->st.evicted++;
            }
        }
        dlog(c, "dcache: size cap %llu MB: evicted down to %llu bytes (%u entries evicted so far)", (unsigned long long)(c->cap >> 20), (unsigned long long)total, c->st.evicted);
    }
    free(e);
}

int agx_dcache_put(agx_dcache *c, const uint8_t key[AGX_DCACHE_KEY_BYTES], const void *val, size_t len)
{
    uint8_t h[AGX_DCACHE_HDR_BYTES];
    char tmp[DC_PATH], dst[DC_PATH], stem[2 * AGX_DCACHE_KEY_BYTES + 1];
    agx_sha256 s;

    if (!c)
        return -1;
    if (len > AGX_DCACHE_MAX_PAYLOAD || AGX_DCACHE_HDR_BYTES + (uint64_t)len > c->cap) {
        c->st.write_fails++;
        return -1;
    }
    memset(h, 0, sizeof h);
    memcpy(h, dc_magic, 8);
    put32(h + 8, AGX_DCACHE_VERSION);
    put32(h + 12, AGX_DCACHE_HDR_BYTES);
    memcpy(h + 16, key, AGX_DCACHE_KEY_BYTES);
    put64(h + 48, len);
    agx_sha256_init(&s);
    agx_sha256_update(&s, val, len);
    agx_sha256_final(&s, h + 56);
    hex(key, stem);
    temp_path(c, stem, tmp, sizeof tmp);
    agx_dcache_entry_path(c, key, dst, sizeof dst);
    if (os_write_new(tmp, h, sizeof h, val, len) != 0 || os_rename(tmp, dst) != 0) {
        (void)os_remove(tmp);
        c->st.write_fails++;
        return -1;
    }
    c->st.writes++;
    c->added += sizeof h + len;
    if (!c->scanned || c->added >= c->cap / 16) {
        c->scanned = 1;
        c->added = 0;
        snprintf(tmp, sizeof tmp, "%s.bin", stem);
        enforce_cap(c, tmp);
    }
    return 0;
}

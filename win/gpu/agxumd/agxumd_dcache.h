// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/*
 * agxumd_dcache.h - the persistent on-disk shader cache (SHADERCACHE.md, support bit AGX_GG_SHADERCACHE): one file per entry, named by a 32-byte key (the caller's SHA-256), in one directory
 * shared by every process.  The caller (agxumd_rtc.c) derives the key and serialises its values; this module only stores and validates bytes.
 *
 * Entry file <64 hex digits of the key>.bin: a 96-byte header (magic "AGXDSC01", version, header size, the key, payload length, SHA-256 of the payload) + the payload.
 * Writes go to a private temp file and are renamed into place (atomic; a second writer of the same key just replaces an equal entry).  A read checks every header field and the checksum: anything
 * wrong (truncated, foreign version, another key, bad checksum) is a miss, and the caller's next put replaces it.  A size cap with eviction of the oldest-written entries.
 * The only module of the UMD with file-system calls besides the Windows loaders: Win32 on Windows, POSIX elsewhere (host tests).
 */
#ifndef AGXUMD_DCACHE_H
#define AGXUMD_DCACHE_H

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_DCACHE_KEY_BYTES 32u
#define AGX_DCACHE_VERSION 1u
#define AGX_DCACHE_HDR_BYTES 96u
#define AGX_DCACHE_MAX_PAYLOAD (64u << 20)     /* a larger value is not stored (and a header that claims more is bad) */
#define AGX_DCACHE_DEFAULT_CAP (256ull << 20)

typedef struct agx_sha256 { uint32_t h[8]; uint64_t n; uint8_t buf[64]; } agx_sha256;
void agx_sha256_init(agx_sha256 *s);
void agx_sha256_update(agx_sha256 *s, const void *p, size_t n);
void agx_sha256_final(agx_sha256 *s, uint8_t out[32]);

typedef void (*agx_dcache_log_fn)(void *user, const char *line);
typedef struct agx_dcache agx_dcache;
typedef struct agx_dcache_stats { uint32_t hits, misses, bad, writes, write_fails, evicted; } agx_dcache_stats;

/* Creates `dir` (and its parents) when missing and checks that a file can be created there; when that fails the same for `fallback` (may be NULL).  NULL = neither is usable (logged).
 * cap_bytes 0 = AGX_DCACHE_DEFAULT_CAP. */
agx_dcache *agx_dcache_open(const char *dir, const char *fallback, uint64_t cap_bytes, agx_dcache_log_fn log, void *log_user);
void agx_dcache_close(agx_dcache *c);
const char *agx_dcache_dir(const agx_dcache *c);
/* 1 = hit, *val (malloc, the caller frees) / *len; 0 = no valid entry (absent or bad; a bad one is counted and logged) */
int agx_dcache_get(agx_dcache *c, const uint8_t key[AGX_DCACHE_KEY_BYTES], uint8_t **val, size_t *len);
/* 0 = stored, -1 = not stored (counted; the cache never fails the caller) */
int agx_dcache_put(agx_dcache *c, const uint8_t key[AGX_DCACHE_KEY_BYTES], const void *val, size_t len);
void agx_dcache_get_stats(const agx_dcache *c, agx_dcache_stats *out);
/* the entry file of a key (tests corrupt it on purpose) */
void agx_dcache_entry_path(const agx_dcache *c, const uint8_t key[AGX_DCACHE_KEY_BYTES], char *out, size_t cap);
/* The identity of the binary this code is linked into: Windows = TimeDateStamp / SizeOfImage / CheckSum of the PE header of the module, elsewhere = size and mtime of /proc/self/exe.  Part of the
 * build id of the keys, so a rebuilt driver never reads the results of another build. */
void agx_dcache_module_id(char *out, size_t cap);


/* SCACHESEC.md: which directory a process uses, and whether a directory's security descriptor is strong enough.  Both are pure logic (the Windows wiring in agxumd_blob_win.c reads the identity,
 * the paths and the DACL and hands them in), so the host tests drive them with mock identities.
 *  - a user process: <localappdata>\OpenBoot\agxumd\shadercache (per user);
 *  - a system process (LocalSystem / LocalService / NetworkService / a DWM-n user / session 0): <programdata>\OpenBoot-agxumd-shadercache, one level under ProgramData, admin-only;
 *  - an override (tests / a policy set by an administrator) wins and keeps the class of the process; it is verified the same way.
 * There is no shared fallback (no %TEMP%): a missing base directory means no cache.  Returns 0 and fills out, *admin_only; -1 = no directory (cache off). */
typedef struct agx_dcache_ident {
    int is_system;                 /* the process runs as a system identity */
    const char *localappdata;      /* may be NULL / empty */
    const char *programdata;       /* may be NULL / empty */
    const char *override_dir;      /* may be NULL / empty */
} agx_dcache_ident;
int agx_dcache_choose_dir(const agx_dcache_ident *id, char *out, size_t cap, int *admin_only);

/* A security descriptor as the classes of its principals. */
enum { AGX_SID_OTHER = 0, AGX_SID_SYSTEM = 1, AGX_SID_ADMINS = 2, AGX_SID_SELF = 3, AGX_SID_CREATOR = 4 };
typedef struct agx_dcache_ace { int allow; int sid_class; uint32_t mask; } agx_dcache_ace;   /* mask = the access mask, GENERIC_* included */
/* 1 = acceptable.  admin_only: the owner is SYSTEM / Administrators and only SYSTEM / Administrators (and CREATOR OWNER) hold an allow ACE with any write-like right.  A user directory also accepts
 * the process's own user (SELF) as owner and writer.  Deny ACEs never make a directory acceptable.  *why (static string) names the failure when it returns 0. */
int agx_dcache_acl_ok(int owner_class, const agx_dcache_ace *aces, unsigned n, int admin_only, const char **why);

#ifdef __cplusplus
}
#endif
#endif

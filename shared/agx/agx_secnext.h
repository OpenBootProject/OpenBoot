// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECNEXT (SECNEXT-DESIGN.md, 2026-11-29): the pure parts of the package-205 security defaults. Header only, no OS call, so the Windows glue (wddm/agx_wddm_aux.c, wddm/agx_wddm.c) and the host tests
 * (openboot-windows-drivers/tests/agxkmd_host/test_secnext.c) use the same code.
 *
 *  - the KMD defaults of the two SECS6 runtime knobs: UmaGuard 1 (check and log; writes nothing) and RFaultAttr 1 (attribute a render fault-stop, only for a NAMED process that is not dwm.exe);
 *    the registry words UmaGuard / RFaultAttr override them (0 = rollback), `agxlog -k` still sets them at run time;
 *  - rfa_ok: the condition under which a render fault-stop may be attributed (and so the process killed). dxgkrnl gives the KMD no process name (namelen 0 on all 2844 CreateProcess lines of
 *    ./scratch/h-artifacts/m2), so until the name fix works on hardware the default is a no-op, never a dwm kill;
 *  - the image-name helpers of that fix (last path component of an ASCII / wide path). */
#ifndef AGX_SECNEXT_H
#define AGX_SECNEXT_H

#include <stddef.h>
#include <stdint.h>

#define AGX_UMA_GUARD_DEFAULT 1u
#define AGX_RFAULT_ATTR_DEFAULT 1u
#define AGX_UMAG_MODE1_LOG_MAX 8u /* mode 1 prints at most this many `umaguard:` lines per boot, then only counts (umag_bad keeps counting) */

/* a registry / knob value v in 0..hi, else def (out of range is refused, not clamped) */
static inline unsigned long agx_secnext_knob(unsigned long v, unsigned long hi, unsigned long def)
{
    return v <= hi ? v : def;
}

/* ASCII case-insensitive equality of a NUL-terminated name with a lower-case literal */
static inline int agx_secnext_name_is(const char *img, const char *lower)
{
    for (;; img++, lower++) {
        char c = *img;

        if (c >= 'A' && c <= 'Z')
            c = (char)(c - 'A' + 'a');
        if (c != *lower)
            return 0;
        if (c == 0)
            return 1;
    }
}

/* May a render fault-stop of this request be attributed to its process? Only a known process with a non-empty image name that is not dwm.exe, and only when the FAULTREC rule (user_fault_off) allows it.
 * An empty name (dxgkrnl gave none and the fix failed) is never attributed: the default then does nothing rather than kill dwm. */
static inline int agx_secnext_rfa_ok(int has_proc, const char *img, int user_fault_off)
{
    return has_proc && img != NULL && img[0] != 0 && !agx_secnext_name_is(img, "dwm.exe") && !user_fault_off;
}

/* the last path component of a NUL-terminated ASCII path, into dst (cap bytes); empty for none */
static inline void agx_secnext_basename(char *dst, size_t cap, const char *path)
{
    const char *start = path;
    size_t k = 0;

    dst[0] = 0;
    if (path == NULL || cap == 0)
        return;
    for (const char *c = path; *c != 0; c++)
        if (*c == '\\' || *c == '/')
            start = c + 1;
    for (const char *c = start; *c != 0 && k + 1 < cap; c++)
        dst[k++] = (*c >= 0x20 && *c < 0x7f) ? *c : '?';
    dst[k] = 0;
}

/* Is the name worth keeping? A name the fix gets back from the OS can be the System process or empty; those are filled again later (first CreateDevice). */
static inline int agx_secnext_name_useful(const char *img)
{
    return img != NULL && img[0] != 0 && !agx_secnext_name_is(img, "system") && !agx_secnext_name_is(img, "(system)");
}

#endif

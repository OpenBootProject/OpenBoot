// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_x_threads.c - G0-ARM64X: compiled ONLY in the ARM64X build (build-m2c.cmd arm64x), into both halves.  A replacement for the C11 call_once of libvcruntime's threads.obj (the compiler chain's Mesa code calls it).
 * Why: threads.obj also carries tssTlsCallback, a TLS callback; in an ARM64X dll running in a Prism x64 process the EC copy read garbage and raised an access violation at every thread exit and, fatally, at
 * process exit (ht1202T085819 / T090921: agxumd.dll+0x4e338a / 0x4e33d2).  With every reference to the object's symbols resolved here the linker does not pull threads.obj, so neither TLS callback exists.
 * once_flag is { void *_Opaque } (the MSVC threads.h), the same layout as INIT_ONCE; semantics = call_once: run the function once, every caller returns after it ran. */
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <threads.h>

static BOOL CALLBACK agx_x_once_cb(PINIT_ONCE once, PVOID param, PVOID *ctx)
{
    (void)once;
    (void)ctx;
    ((void (*)(void))param)();
    return TRUE;
}

void __cdecl call_once(once_flag *flag, void (*func)(void))
{
    (void)InitOnceExecuteOnce((PINIT_ONCE)flag, agx_x_once_cb, (PVOID)func, NULL);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agx3_plat_umd.c - the platform layer of the encoder (agx3enc src/port/agx3_plat.c) for a DLL that lives inside an application process.  Same three entry points as the library's agx3_plat.o, which
 * the link does not pull in when this object comes first (build-m2c.cmd).  Difference: the library installs a process-wide vectored exception handler (AddVectoredExceptionHandler, first in the
 * chain, never removed) that maps zero pages for any access violation in [WIN_LO, WIN_HI) on ANY thread.  Here the zero-page fix-up runs inside the __except filter of the guarded call: it is
 * active only on the thread and for the duration of agx3_plat_guarded(), nothing stays registered after the DLL unloads, and an access violation of the application in that window is not touched.
 * Windows only (the UMD is a Windows DLL); see M2-PREP.md "Runtime compile" for the analysis. */
#if defined(_WIN32)
#include <windows.h>
#include <string.h>
#include <stddef.h>
#include <stdint.h>

#define WIN_LO 0x200000000ULL      /* the table image's address space reads as zero around the image; a stray table index lands there */
#define WIN_HI 0x300000000ULL

void agx3_plat_init(void) {}

int agx3_image_put(uint64_t vma, const void *data, size_t len)
{
    uint64_t lo = vma & ~0xfffULL, hi = (vma + len + 0xfff) & ~0xfffULL, blk;

    for (blk = lo & ~0xffffULL; blk < hi; blk += 0x10000) {     /* one 64 KB reservation at a time: a commit must stay inside one reservation */
        uint64_t a = blk > lo ? blk : lo, z = blk + 0x10000 < hi ? blk + 0x10000 : hi;

        (void)VirtualAlloc((LPVOID)(uintptr_t)blk, 0x10000, MEM_RESERVE, PAGE_READWRITE);      /* fails harmlessly when the block is already reserved (a second load of the DLL) */
        if (!VirtualAlloc((LPVOID)(uintptr_t)a, (SIZE_T)(z - a), MEM_COMMIT, PAGE_READWRITE))
            return -1;                                          /* the address is taken by the application: the caller refuses the compile and the pack is used */
    }
    memcpy((void *)(uintptr_t)vma, data, len);
    return 0;
}

static LONG guard_filter(PEXCEPTION_POINTERS ep)
{
    if (ep->ExceptionRecord->ExceptionCode == EXCEPTION_ACCESS_VIOLATION && ep->ExceptionRecord->NumberParameters >= 2) {
        uintptr_t fa = (uintptr_t)ep->ExceptionRecord->ExceptionInformation[1];

        if (fa >= WIN_LO && fa < WIN_HI) {
            uintptr_t pg = fa & ~(uintptr_t)0xfff;

            (void)VirtualAlloc((LPVOID)(pg & ~(uintptr_t)0xffff), 0x10000, MEM_RESERVE, PAGE_READWRITE);
            if (VirtualAlloc((LPVOID)pg, 0x1000, MEM_COMMIT, PAGE_READWRITE))
                return EXCEPTION_CONTINUE_EXECUTION;            /* zero page there, retry the access */
        }
    }
    return EXCEPTION_EXECUTE_HANDLER;                           /* a fault of the encoder itself: the call reports a refusal */
}

int agx3_plat_guarded(void (*fn)(void *), void *arg)
{
    __try {
        fn(arg);
    } __except (guard_filter(GetExceptionInformation())) {
        return 0;
    }
    return 1;
}
#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_rtc_lock.h - the one lock the runtime-compile cache needs; the only OS dependency of agxumd_rtc.c.  Include once, in agxumd_rtc.c. */
#ifndef AGXUMD_RTC_LOCK_H
#define AGXUMD_RTC_LOCK_H
#if defined(_WIN32)
#include <windows.h>
typedef SRWLOCK agx_lock;
#define AGX_LOCK_INIT(l) InitializeSRWLock(l)
#define AGX_LOCK_FREE(l) ((void)(l))
#define AGX_LOCK(l)      AcquireSRWLockExclusive(l)
#define AGX_UNLOCK(l)    ReleaseSRWLockExclusive(l)
#else
#include <pthread.h>
typedef pthread_mutex_t agx_lock;
#define AGX_LOCK_INIT(l) pthread_mutex_init(l, NULL)
#define AGX_LOCK_FREE(l) pthread_mutex_destroy(l)
#define AGX_LOCK(l)      pthread_mutex_lock(l)
#define AGX_UNLOCK(l)    pthread_mutex_unlock(l)
#endif
#endif

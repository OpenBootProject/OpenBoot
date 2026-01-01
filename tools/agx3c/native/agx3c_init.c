// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* one-time process setup of the library: the encoder's tables (mapped once, read-only afterwards) and Mesa's type singleton */
#include "agx3c_native.h"
#include "nir.h"
#if defined(_WIN32)
#include <windows.h>
static INIT_ONCE g_once = INIT_ONCE_STATIC_INIT;
static BOOL CALLBACK once_cb(PINIT_ONCE o, PVOID p, PVOID *c) { (void)o; (void)p; (void)c; agx3_ref_init(NULL); glsl_type_singleton_init_or_ref(); return TRUE; }
void agx3c_native_init(void) { InitOnceExecuteOnce(&g_once, once_cb, NULL, NULL); }
#else
#include <pthread.h>
static pthread_once_t g_once = PTHREAD_ONCE_INIT;
static void once_fn(void) { agx3_ref_init(NULL); glsl_type_singleton_init_or_ref(); }
void agx3c_native_init(void) { pthread_once(&g_once, once_fn); }
#endif

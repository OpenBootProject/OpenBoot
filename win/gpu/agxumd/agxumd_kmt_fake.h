// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_kmt_fake.h - constructor and inspection hooks of the host fake behind agxumd_kmt.h. Host tests only. */
#ifndef AGXUMD_KMT_FAKE_H
#define AGXUMD_KMT_FAKE_H

#include "agxumd_kmt.h"

#ifdef __cplusplus
extern "C" {
#endif

#define AGX_FAKE_VA_BASE 0x0000000100000000ull   /* first fake GPU VA handed out */
#define AGX_FAKE_MAX_SUBMITS 16

typedef struct agx_fake_submit {
    uint64_t dma_va;
    uint32_t dma_length;
    uint32_t priv_size;
    uint8_t *priv;          /* copy of the blob (owned by the fake) */
    uint64_t fence_value;
} agx_fake_submit;

agx_kmt *agx_kmt_fake_open(void);
uint32_t agx_kmt_fake_submit_count(const agx_kmt *k);
void agx_kmt_fake_reset_submits(agx_kmt *k);                /* AVDDDI (tests): forget the recorded submissions (the fake keeps AGX_FAKE_MAX_SUBMITS) */
const agx_fake_submit *agx_kmt_fake_submit_at(const agx_kmt *k, uint32_t i);
uint32_t agx_kmt_fake_live_allocs(const agx_kmt *k);
uint32_t agx_kmt_fake_escape_count(const agx_kmt *k);
/* PERF.md section 8: settle escapes the fake KMD answered, ranges pending, and an old KMD (the settle escape fails) */
uint32_t agx_kmt_fake_settles(const agx_kmt *k);
uint32_t agx_kmt_fake_pending(const agx_kmt *k);
void agx_kmt_fake_old_kmd(agx_kmt *k);
/* PERF.md section 8: agx_kmt_free_keep parks (the allocation and its kept view come back from agx_kmt_alloc_buffer_at), as the Windows kmt does; default off (frees) */
void agx_kmt_fake_keep(agx_kmt *k, int on);
void agx_kmt_fake_fail_next_alloc(agx_kmt *k);       /* the next alloc returns AGX_KMT_E_NOMEM (each call adds one more failing alloc) */
void agx_kmt_fake_clear_fail_alloc(agx_kmt *k);      /* forget the queued alloc failures */
const agx_kmt_alloc_req *agx_kmt_fake_last_req(void);   /* the request of the last agx_kmt_alloc_ex */
void agx_kmt_fake_set_completed(agx_kmt *k, uint64_t v);
uint32_t agx_kmt_fake_nowaits(const agx_kmt *k);   /* PERF.md section 6: agx_kmt_submit_nowait calls */
uint32_t agx_kmt_fake_waits(const agx_kmt *k);     /* agx_kmt_wait_fence calls (each completes the fence) */
uint64_t agx_kmt_fake_last_wait(const agx_kmt *k);   /* RIBBON-SYNC: the fence value of the last agx_kmt_wait_fence call */
/* RIBBON-SYNC SYNCTOKEN: agx_kmt_sync_token calls, the last token / context / direction (1 = release), and the submissions made before the last call */
uint32_t agx_kmt_fake_sync_calls(const agx_kmt *k);
void *agx_kmt_fake_sync_token(const agx_kmt *k);
void *agx_kmt_fake_sync_ctx(const agx_kmt *k);
int agx_kmt_fake_sync_release(const agx_kmt *k);
uint32_t agx_kmt_fake_sync_after_subs(const agx_kmt *k);
uint32_t agx_kmt_fake_locks(const agx_kmt *k);     /* PERF.md section 7: agx_kmt_lock calls that locked (agx_kmt_lock_held counts only its first) */
/* D3D11-PATH D.9: cross-process sharing.  Every fake kmt is a device of its own "process" (its own VA space); agx_kmt_open_alloc in one finds an allocation another made (by handle) and maps the
 * same memory.  vidmm_shared: from now on every resource (rt_resource) colour target asked for CPU visible is refused, as VidMm refuses a SHARED one (dxgmms2 rule 0x33bb), so the DDI's GPU-only
 * retry runs; vidmm_refused counts those refusals.  alloc_priv: the agx_alloc_priv agx_kmt_alloc_ex gave the "KMD" for that handle (what the runtime hands the opener), -1 if none.  mem: the
 * memory behind a handle as this kmt maps it (the test's view of a GPU-only allocation, which agx_kmt_lock refuses). */
struct agx_alloc_priv;
void agx_kmt_fake_vidmm_shared(agx_kmt *k, int on);
uint32_t agx_kmt_fake_vidmm_refused(const agx_kmt *k);
int agx_kmt_fake_alloc_priv(uint64_t handle, struct agx_alloc_priv *out);
void *agx_kmt_fake_mem(agx_kmt *k, uint64_t handle);
void *agx_kmt_fake_mem_at(agx_kmt *k, uint64_t va, uint64_t len);
uint64_t agx_kmt_fake_find(agx_kmt *k, const void *pat, size_t len);   /* CAPIMPL5 (tests): VA of the first match in a live allocation (4-byte steps), 0 = none */   /* CAPIMPL5 (tests): the bytes behind [va, va + len) of a live allocation, or NULL */
/* D3D11-UMD-NOTES.md N1.3: agx_kmt_make_resident calls and agx_kmt_wait_paging calls; whether a handle was made resident (the fake allocates everything resident only through these) */
uint32_t agx_kmt_fake_resident_calls(const agx_kmt *k);
uint32_t agx_kmt_fake_paging_waits(const agx_kmt *k);
int agx_kmt_fake_is_resident(agx_kmt *k, uint64_t handle);

#ifdef __cplusplus
}
#endif
#endif

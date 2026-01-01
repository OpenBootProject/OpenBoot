// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxkmd node 1 = AVD (AVD-WDDM.md B1): the WDDM glue of the video decode engine. agx_wddm.c calls these from a handful of dispatch lines; everything
 * else (the moved avdkmd core in avd/core, the pure decisions in avd/agx_avd.c, the worker thread, the ISR half, the self-test escape) lives here.
 * Node 0 (3D) is never touched by this file: its own fence bookkeeping, its own reset, its own queue. */
#ifndef AGX_WAVD_H
#define AGX_WAVD_H

#include <ntddk.h>
#include <dispmprt.h>
#include "agx_os.h"
#include "agx_dsm.h"
#include "agx_avd.h"

struct agx_wavd;

/* StartDevice (PASSIVE), after the GPU start succeeded: reads _DSM function 4 through `eval`, picks the AVD resources from the translated list, maps the
 * windows, copies and checks the firmware, starts the worker thread. avd_node = the AvdNode registry value (0 = node 1 never reported). Node 1 is
 * reported only when every step passed; any failure is logged and leaves *pw NULL (the 3D adapter is unchanged). Never fails the start. */
void agx_wavd_start(struct agx_wavd **pw, const DXGKRNL_INTERFACE *dxgk, agx_os *log, PCM_RESOURCE_LIST xlat, agx_dsm_eval_fn eval, void *eval_ctx, unsigned long avd_node);
/* StopDevice / RemoveDevice (PASSIVE): worker stopped, AVD powered off (M3 halted, power words back), windows unmapped, state freed; *pw = NULL. */
void agx_wavd_stop(struct agx_wavd **pw);

unsigned agx_wavd_node_count(const struct agx_wavd *w); /* 2 with node 1, else 1 */
/* GetNodeMetadata of node 1: VIDEO_DECODE, "Apple AVD", gpummu as node 0. FALSE when node is not ours. */
BOOLEAN agx_wavd_node_metadata(const struct agx_wavd *w, UINT node, BOOLEAN gpummu, DXGK_NODEMETADATA *md);
/* B1 part 2: the adapter's memory services for the mirror (set once after agx_wavd_start; all PASSIVE):
 * lock / unlock = the adapter's mm_mutex (the one UPDATE_PAGE_TABLE and agx_vmap run under); cmo = clean + invalidate (dc civac) of a physical range through
 * a cached alias (as the 3D path's cache hook); pa_write = write n <= 64 bytes at pa (inside one 4 KiB page) through a kernel mapping, cleaned to memory. */
struct agx_wavd_mm {
    void *ctx;
    void (*lock)(void *ctx);
    void (*unlock)(void *ctx);
    void (*cmo)(void *ctx, uint64_t pa, uint64_t bytes);
    BOOLEAN (*pa_write)(void *ctx, uint64_t pa, const void *src, uint32_t n);
};
void agx_wavd_set_mm(struct agx_wavd *w, const struct agx_wavd_mm *mm);
struct agx_vmap;
/* CreateContext on node 1 (system or user): no render slot; fills ContextInfo. The first USER context of a process builds the process's dart-avd0 mirror
 * from vm (its extents) into *proc_slot (AGX_PROCESS.avd; mm_mutex is taken inside, so the caller must NOT hold it). proc_slot NULL = no process (system
 * context, MemModel 0): decode jobs of such a context are refused. */
NTSTATUS agx_wavd_ctx_create(struct agx_wavd *w, INOUT_PDXGKARG_CREATECONTEXT cc, void **proc_slot, const struct agx_vmap *vm);
/* agx_wddm_pb_update, mm_mutex HELD: [va, va + bytes) of the process changed in its extents (one applied leaf-level chunk): the mirror follows */
void agx_wavd_proc_sync(struct agx_wavd *w, void *proc, uint64_t va, uint64_t bytes);
/* DestroyProcess (PASSIVE, mm_mutex NOT held), before the process's extents are freed: no job of it touches them afterwards; *slot = NULL */
void agx_wavd_proc_destroy(struct agx_wavd *w, void **slot);
/* SubmitCommandVirtual / SubmitCommand of a node-1 context (<= DISPATCH_LEVEL): copies the private data, queues it with the context's process mirror
 * (proc = AGX_PROCESS.avd, may be NULL), returns at once. Never fails
 * (a failing return is a device removal): a refusal completes the fence and is counted. */
NTSTATUS agx_wavd_submit(struct agx_wavd *w, UINT fence, UINT node, UINT engine, const void *priv, UINT priv_len, void *proc);
/* PreemptCommand of node 1 (<= DISPATCH_LEVEL): queued jobs dropped, DMA_PREEMPTED now or after the running job. */
void agx_wavd_preempt(struct agx_wavd *w, UINT preempt_fence, UINT node, UINT engine);
/* ResetEngine of node 1 (PASSIVE): abort everything, M3 halted and AVD powered off (the next job runs the cold sequence). Node 0 is not touched. */
NTSTATUS agx_wavd_reset_engine(struct agx_wavd *w, UINT *last_aborted);
/* ResetFromTimeout (adapter-wide, PASSIVE): the same for node 1, fences advanced to the last submitted. */
void agx_wavd_reset_all(struct agx_wavd *w);
/* QueryEngineStatus of node 1: Responsive = no job older than 500 ms in the engine */
BOOLEAN agx_wavd_engine_status(struct agx_wavd *w);
UINT agx_wavd_current_fence(struct agx_wavd *w);

/* DIRQL, from AgxDdiInterruptRoutine (every _CRS line shares the one line-based ISR): claims the AVD outbox (masks the RX source, the worker reads
 * the record) and a dart-avd0 error (t8110 ERROR, cleared). FALSE when AVD is not powered or nothing of ours is pending. */
BOOLEAN agx_wavd_isr(struct agx_wavd *w);
/* the same ISR call saw nothing claimed by anyone while AVD was powered: a storm guard counts these and powers AVD off past a limit */
void agx_wavd_isr_unclaimed(struct agx_wavd *w);
/* DISPATCH, from AgxDdiDpcRoutine: wakes the worker that sleeps in the reply wait */
void agx_wavd_dpc(struct agx_wavd *w);

/* DxgkDdiEscape: TRUE when the buffer is an AVD escape ('AVDE' at w[0]); *st is the DDI's return. Admin only. */
BOOLEAN agx_wavd_escape(struct agx_wavd *w, const DXGKARG_ESCAPE *e, NTSTATUS *st);

#endif

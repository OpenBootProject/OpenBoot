/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* The write latch (nvme_wlatch.h). Pure apart from its own storage; nothing else may store to nvme_wlatch_st (check_nvme_nowrite.sh rule 7c). */

#include "nvme_wlatch.h"

#if defined(DBG_HOST) || (!defined(NVME_NO_WRITE) && defined(NVME_WRITE_GATE_ID))

enum { WL_UNSET = 0, WL_SETTING = 1, WL_OPEN = 2, WL_EMPTY = 3 };

static struct {
    u32 state;
    u32 rejects;
    u64 first[2], last[2];
    bool on[2];
} nvme_wlatch_st;

void nvme_wlatch_set(const struct med_window *win, const struct med_window *win2)
{
    u32 want = WL_UNSET;

    if (!__atomic_compare_exchange_n(&nvme_wlatch_st.state, &want, WL_SETTING, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE)) {
        __atomic_fetch_add(&nvme_wlatch_st.rejects, 1, __ATOMIC_RELAXED);
        return;
    }
    nvme_wlatch_st.on[0] = nvme_wlatch_st.on[1] = false;
    if (win && win->enabled && win->first <= win->last) {
        nvme_wlatch_st.on[0] = true;
        nvme_wlatch_st.first[0] = win->first;
        nvme_wlatch_st.last[0] = win->last;
        if (win2 && win2->enabled && win2->first <= win2->last) {
            nvme_wlatch_st.on[1] = true;
            nvme_wlatch_st.first[1] = win2->first;
            nvme_wlatch_st.last[1] = win2->last;
        }
    }
    __atomic_store_n(&nvme_wlatch_st.state, nvme_wlatch_st.on[0] ? WL_OPEN : WL_EMPTY, __ATOMIC_RELEASE);
}

/* [slba, slba + nlb) wholly inside one window; no wrap */
static bool in_window(u64 slba, u32 nlb)
{
    u64 last;

    if (nlb == 0 || slba > ~(u64)0 - (nlb - 1u))
        return false;
    last = slba + (nlb - 1u);
    for (int i = 0; i < 2; i++)
        if (nvme_wlatch_st.on[i] && slba >= nvme_wlatch_st.first[i] && last <= nvme_wlatch_st.last[i])
            return true;
    return false;
}

bool nvme_wlatch_allows(bool adminq, u8 opcode, u32 nsid, u64 slba, u32 nlb)
{
    if (adminq || __atomic_load_n(&nvme_wlatch_st.state, __ATOMIC_ACQUIRE) != WL_OPEN)
        return nvme_nowrite_allows(adminq, opcode);
    switch (opcode) {
        case NVME_WLATCH_OP_READ:
        case NVME_WLATCH_OP_FLUSH:
            return true;
        case NVME_WLATCH_OP_WRITE:
        case NVME_WLATCH_OP_WRITE_ZEROES: /* same dwords as WRITE: cdw10/11 = SLBA, cdw12 = 0-based NLB */
            /* the window belongs to ONE namespace: a write-class command to any other NSID (the controller has more) is refused, whatever the LBAs say */
            return nsid == NVME_BOUND_NSID && in_window(slba, nlb);
        case NVME_WLATCH_OP_DSM:
            /* DATASET MANAGEMENT carries its ranges in a data buffer; cdw10/11 are the range count and the attributes, not an LBA. Refused until the
             * ranges are parsed from an EL2-owned copy of the list. nvme_hw_opcode_ok and nvme_write_allows refuse 0x09 earlier today. */
            return false;
        default:
            return false;
    }
}

bool nvme_wlatch_is_set(void)
{
    u32 s = __atomic_load_n(&nvme_wlatch_st.state, __ATOMIC_ACQUIRE);
    return s == WL_OPEN || s == WL_EMPTY;
}

u32 nvme_wlatch_rejects(void)
{
    return __atomic_load_n(&nvme_wlatch_st.rejects, __ATOMIC_RELAXED);
}

#ifdef DBG_HOST
void nvme_wlatch_reset_for_test(void)
{
    __builtin_memset(&nvme_wlatch_st, 0, sizeof(nvme_wlatch_st));
}
#endif

#endif

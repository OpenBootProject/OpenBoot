// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The CPPC register-window constants of openboot/src/cppc_model.h, exported as plain data for uefi/tests/test_cppc_ssdt.c.
 * cppc_model.h includes openboot's types.h, which redefines uintptr_t and ptrdiff_t and so cannot share a translation unit with the
 * EDK2 headers the SSDT test needs; this file is compiled apart (openboot flags, no EDK2) and linked in. The test asserts that the
 * copies in CpuSsdt.h (CPUS_CPPC_*) equal these (cpc_offsets_match_model). */
#include "cppc_model.h"

struct cppc_model_ref {
    unsigned long long win_base;
    unsigned int win_size, max_cpus, stride, desired, minimum, maximum, perf_limited, ref_ctr, del_ctr, guaranteed, enable;
};

const struct cppc_model_ref cppc_model_ref = {
    CPPC_WIN_BASE, CPPC_WIN_SIZE, CPPC_MAX_CPUS, CPPC_CPU_STRIDE, CPPC_DESIRED, CPPC_MINIMUM, CPPC_MAXIMUM,
    CPPC_PERF_LIMITED, CPPC_REF_CTR, CPPC_DEL_CTR, CPPC_GUARANTEED, CPPC_ENABLE,
};

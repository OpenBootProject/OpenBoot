// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_avd_job.h - the node-1 (AVD) decode job of the UMD: the KMD's ABI, AVD.md "B1 node-1 submit format" (stable from 2026-11-26).
 * agx_avd_abi.h in this directory is a verbatim copy of win/gpu/agxkmd/avd/agx_avd_abi.h of a development stream 9cf07584 (the UMD build copies only win/gpu/agxumd);
 * when the two branches meet, check_avd_abi_copy.sh (tests/agxumd_host) compares them. */
#ifndef AGXUMD_AVD_JOB_H
#define AGXUMD_AVD_JOB_H

#include "agx_avd_abi.h"

#define AGXUMD_AVD_JOB_PRIV_MAX AGX_AVD_JOB_PRIV_MAX
typedef char agxumd_avd_job_hdr_32[sizeof(struct agx_avd_job) == AGX_AVD_JOB_HDR_BYTES ? 1 : -1];
typedef char agxumd_avd_h264_64[sizeof(struct agx_avd_h264) == AGX_AVD_H264_HDR_BYTES ? 1 : -1];
typedef char agxumd_avd_hevc_64[sizeof(struct agx_avd_hevc) == 64 ? 1 : -1];
typedef char agxumd_avd_range_16[sizeof(struct agx_avd_range) == 16 ? 1 : -1];
typedef char agxumd_avd_status_64[sizeof(struct agx_avd_status) == 64 ? 1 : -1];

#endif

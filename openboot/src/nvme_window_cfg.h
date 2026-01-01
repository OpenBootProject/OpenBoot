/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
/* PUBLIC TREE: the GUIDs and the digest below are synthetic placeholders that match tests/dbg_host/fixtures/j716s_gpt_raw.bin; replace them with the constants of your own disk (the S1 print of the partitioned disk) before you enable a write window. The window constants for med_window_check (struct med_window_cfg): where Windows Setup may write, and the identity of the disk
 * and of the Apple entries around it. Read from the S1 print of the partitioned disk (`gpt: part`, `gpt: uniq`, `gpt: apple digest`) and
 * checked against the exact GPT bytes by tests/dbg_host/test_nvme_replay.c. Window: ESP first LBA to WinRE last LBA (4096-byte LBAs).
 * The GUIDs are the entries' own byte order. The digest covers the four Apple-set slots outside the window: ISC, APFS container, OBLLLOG,
 * Recovery. */
#ifndef NVME_WINDOW_CFG_H
#define NVME_WINDOW_CFG_H

#define NVME_WINDOW_CFG_SET 1

#define NVME_WINDOW_FIRST 168841977ull
#define NVME_WINDOW_LAST 242083327ull
/* bdc37d87-80b2-4e7a-a799-54e9b399789a */
#define NVME_WINDOW_DISK_GUID {0x87, 0x7d, 0xc3, 0xbd, 0xb2, 0x80, 0x7a, 0x4e, 0xa7, 0x99, 0x54, 0xe9, 0xb3, 0x99, 0x78, 0x9a}
/* 184deb02-559c-4ff4-9451-dc8e645cad76 */
#define NVME_WINDOW_ESP_GUID {0x02, 0xeb, 0x4d, 0x18, 0x9c, 0x55, 0xf4, 0x4f, 0x94, 0x51, 0xdc, 0x8e, 0x64, 0x5c, 0xad, 0x76}
/* ec97bba7-1960-41a8-99df-06694926396f */
#define NVME_WINDOW_WIN_GUID {0xa7, 0xbb, 0x97, 0xec, 0x60, 0x19, 0xa8, 0x41, 0x99, 0xdf, 0x06, 0x69, 0x49, 0x26, 0x39, 0x6f}
/* 3efc2b4d-0b95-476d-a409-00bccde417eb */
#define NVME_WINDOW_MSR_GUID {0x4d, 0x2b, 0xfc, 0x3e, 0x95, 0x0b, 0x6d, 0x47, 0xa4, 0x09, 0x00, 0xbc, 0xcd, 0xe4, 0x17, 0xeb}
/* fe25e3b0-7200-4f5f-a261-2c5d163dbcdd */
#define NVME_WINDOW_WINRE_GUID {0xb0, 0xe3, 0x25, 0xfe, 0x00, 0x72, 0x5f, 0x4f, 0xa2, 0x61, 0x2c, 0x5d, 0x16, 0x3d, 0xbc, 0xdd}
#define NVME_WINDOW_APPLE_DIGEST 0x7131a68du
#define NVME_WINDOW_APPLE_COUNT 4u

/* The scratch window of the native ANS write tests (maintainer decision: the OBLLLOG partition, the lifeline's exFAT log volume): the entry's unique
 * GUID and its exact LBAs, from `gpt: uniq 6` and `gpt: part 6` of the S1 print. An ANS_NATIVE_WINDOW=scratch image publishes this range and nothing else
 * as the write window, and only when the whole-disk audit above passed and the entry is found with exactly these LBAs. */
/* 66157636-63d3-40c0-b613-7d47908757f2 */
#define NVME_WINDOW_SCRATCH_GUID {0x36, 0x76, 0x15, 0x66, 0xd3, 0x63, 0xc0, 0x40, 0xb6, 0x13, 0x7d, 0x47, 0x90, 0x87, 0x57, 0xf2}
#define NVME_WINDOW_SCRATCH_FIRST 0xe779900ull
#define NVME_WINDOW_SCRATCH_LAST 0xe788bffull

#endif

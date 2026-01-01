/** @file
  PC sampler ring that OpenBootAicDxe fills from its interrupt handlers: where
  the main core was when each IRQ/FIQ arrived. Debug aid; a host reads it over
  a debug memory channel (the old pcsample.sh reader is no longer in the tree).

  SPDX-License-Identifier: GPL-2.0-or-later
  SPDX-FileCopyrightText: 2026 Sasha Kot
**/

#ifndef OPENBOOT_PC_SAMPLER_H_
#define OPENBOOT_PC_SAMPLER_H_

#ifdef OPENBOOT_PC_SAMPLER_STANDALONE
#include <stdint.h>
typedef uint64_t UINT64;
typedef uint32_t UINT32;
#else
#include <Uefi.h>
#endif

#define OPENBOOT_PC_SAMPLER_MAGIC    0x4D534350U  // "PCSM"
#define OPENBOOT_PC_SAMPLER_ENTRIES  16

typedef struct {
  UINT64    Elr;
  UINT64    Spsr;
  UINT64    Lr;
  UINT64    Fp;
  UINT64    Sp;
} OPENBOOT_PC_SAMPLE;

// Sample number N is Ring[N % OPENBOOT_PC_SAMPLER_ENTRIES]; Count is
// incremented after the entry is written.
typedef struct {
  UINT32                Magic;
  UINT32                Count;
  OPENBOOT_PC_SAMPLE    Ring[OPENBOOT_PC_SAMPLER_ENTRIES];
} OPENBOOT_PC_SAMPLER;

extern volatile OPENBOOT_PC_SAMPLER  gOpenBootPcSampler;

#endif

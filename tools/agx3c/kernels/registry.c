// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
#include "agx3c_kernels.h"
extern const struct agx3c_kernel agx3c_k01;
extern const struct agx3c_kernel agx3c_k02;
extern const struct agx3c_kernel agx3c_k03;
extern const struct agx3c_kernel agx3c_k04;
extern const struct agx3c_kernel agx3c_k05;
extern const struct agx3c_kernel agx3c_k06;
extern const struct agx3c_kernel agx3c_k07;
extern const struct agx3c_kernel agx3c_k08;
extern const struct agx3c_kernel agx3c_k09;
extern const struct agx3c_kernel agx3c_k10;
extern const struct agx3c_kernel agx3c_k11;
extern const struct agx3c_kernel agx3c_k12;
extern const struct agx3c_kernel agx3c_k13;
extern const struct agx3c_kernel agx3c_k14;
extern const struct agx3c_kernel agx3c_k15;
extern const struct agx3c_kernel agx3c_k16;
extern const struct agx3c_kernel agx3c_k17;
extern const struct agx3c_kernel agx3c_k18;
extern const struct agx3c_kernel agx3c_k19;
extern const struct agx3c_kernel agx3c_k20;
extern const struct agx3c_kernel agx3c_k21;
extern const struct agx3c_kernel agx3c_k22;
extern const struct agx3c_kernel agx3c_k23;
extern const struct agx3c_kernel agx3c_k24;
extern const struct agx3c_kernel agx3c_k25;
extern const struct agx3c_kernel agx3c_k26;
extern const struct agx3c_kernel agx3c_k27;
extern const struct agx3c_kernel agx3c_k28;
extern const struct agx3c_kernel agx3c_k29;
extern const struct agx3c_kernel agx3c_k30;
const struct agx3c_kernel *const agx3c_kernel_table[] = {
   &agx3c_k01,
   &agx3c_k02,
   &agx3c_k03,
   &agx3c_k04,
   &agx3c_k05,
   &agx3c_k06,
   &agx3c_k07,
   &agx3c_k08,
   &agx3c_k09,
   &agx3c_k10,
   &agx3c_k11,
   &agx3c_k12,
   &agx3c_k13,
   &agx3c_k14,
   &agx3c_k15,
   &agx3c_k16,
   &agx3c_k17,
   &agx3c_k18,
   &agx3c_k19,
   &agx3c_k20,
   &agx3c_k21,
   &agx3c_k22,
   &agx3c_k23,
   &agx3c_k24,
   &agx3c_k25,
   &agx3c_k26,
   &agx3c_k27,
   &agx3c_k28,
   &agx3c_k29,
   &agx3c_k30,
};
const unsigned agx3c_kernel_count = 30;

void agx3c_run_ref(const struct agx3c_kernel *k, const uint32_t *in, const uint32_t *in2,
                   uint32_t *out)
{
   struct agx3c_io io = {in, in2, out};
   for (uint32_t i = 0; i < AGX3C_LANES; i++)
      k->ref(&io, i);
}

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* The pure stage-2 abort decoder: the ISS of a guest load/store and the FAR/HPFAR/PAR of the
 * fault become an access description; a stage-1 PAR fault stays the guest's. */
#include "dbg_test.h"
#include "el2_mmio.h"
#include "arm_cpu_regs.h"

#define DABORT_LOWER ((u64)ESR_EC_DABORT_LOWER << ESR_EC_SHIFT)
#define DFSC_S2_TRANS 0x10 /* translation fault, level 0: the synthetic window is unmapped */
#define DFSC_S2_PERM  0x0c /* permission fault, level 1: a tracked page, same decode */

#define POISON_IPA   0x1111111111111111ULL
#define POISON_VALUE 0x2222222222222222ULL

/* EC 0x24 with ISV and a plain load/store syndrome; the DFSC is the caller's business. */
static u64 dab(u8 sas, bool sse, u8 rt, bool sf, bool wnr)
{
    return DABORT_LOWER | ESR_ISS_DABORT_ISV | ((u64)sas << 22) | ((u64)sse << 21) |
           ((u64)(rt & 31) << 16) | ((u64)sf << 15) | ((u64)wnr << 6) | DFSC_S2_TRANS;
}

static void poison(struct el2_mmio_access *a)
{
    a->ipa = POISON_IPA;
    a->value = POISON_VALUE;
    a->size = 9;
    a->rt = 31;
    a->write = true;
    a->sign_extend = true;
    a->wide = true;
}

static void check_untouched(const struct el2_mmio_access *a)
{
    CHECK_EQ(a->ipa, POISON_IPA);
    CHECK_EQ(a->value, POISON_VALUE);
    CHECK_EQ(a->size, 9);
    CHECK_EQ(a->rt, 31);
    CHECK(a->write);
    CHECK(a->sign_extend);
    CHECK(a->wide);
}

TEST(loads_of_each_size_decode) {
    for (u8 sas = 0; sas <= SAS_64B; sas++) {
        struct el2_mmio_access a;

        CHECK(el2_mmio_decode(dab(sas, false, 5, true, false), &a));
        CHECK_EQ(a.size, BIT(sas)); /* 1, 2, 4, 8 bytes */
        CHECK_EQ(a.rt, 5);
        CHECK(!a.write);
        CHECK(a.wide);
        CHECK(!a.sign_extend);
        /* the pure decode knows no translation and no register file: the caller fills these */
        CHECK_EQ(a.ipa, 0);
        CHECK_EQ(a.value, 0);
    }
}

TEST(stores_of_each_size_decode) {
    for (u8 sas = 0; sas <= SAS_64B; sas++) {
        struct el2_mmio_access a;

        /* a permission fault decodes exactly like a translation fault */
        CHECK(el2_mmio_decode((dab(sas, false, 17, true, true) & ~ESR_ISS_DABORT_DFSC) | DFSC_S2_PERM, &a));
        CHECK_EQ(a.size, BIT(sas));
        CHECK_EQ(a.rt, 17);
        CHECK(a.write);
        CHECK(a.wide);
        CHECK(!a.sign_extend);
    }
}

TEST(sf_and_sse_set_the_extension_flags) {
    struct el2_mmio_access a;

    /* LDRSB Xt: byte, sign-extended, 64-bit register */
    CHECK(el2_mmio_decode(dab(0, true, 3, true, false), &a));
    CHECK_EQ(a.size, 1);
    CHECK_EQ(a.rt, 3);
    CHECK(a.sign_extend);
    CHECK(a.wide);
    /* LDRB Wt: byte, zero-extended, 32-bit register */
    CHECK(el2_mmio_decode(dab(0, false, 3, false, false), &a));
    CHECK(!a.sign_extend);
    CHECK(!a.wide);
}

TEST(rt_is_reported_for_any_register) {
    struct el2_mmio_access a;
    const u8 rts[] = { 0, 7, 30, 31 }; /* 31: XZR/WZR, the access still happened */

    for (u64 i = 0; i < sizeof rts / sizeof rts[0]; i++) {
        CHECK(el2_mmio_decode(dab(2, false, rts[i], true, false), &a));
        CHECK_EQ(a.rt, rts[i]);
    }
}

TEST(aborts_without_a_load_store_syndrome_leave_out_untouched) {
    const u64 bad[] = {
        dab(2, false, 5, true, false) & ~ESR_ISS_DABORT_ISV, /* no instruction syndrome */
        (dab(2, false, 5, true, false) & ~ESR_EC) | ((u64)ESR_EC_DABORT << ESR_EC_SHIFT), /* same EL */
        (dab(2, false, 5, true, false) & ~ESR_EC) | ((u64)ESR_EC_MSR << ESR_EC_SHIFT), /* MRS/MSR */
        (dab(2, false, 5, true, false) & ~ESR_EC) | ((u64)ESR_EC_IABORT_LOWER << ESR_EC_SHIFT),
        dab(SAS_64B, false, 5, false, false), /* a doubleword to a 32-bit register: not a form */
        dab(2, false, 5, true, false) | ESR_ISS_DABORT_S1PTR, /* a stage-1 walk's access, not this instruction */
    };
    struct el2_mmio_access a;

    for (u64 i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        poison(&a);
        CHECK(!el2_mmio_decode(bad[i], &a));
        check_untouched(&a); /* the caller must not advance a guest on this alone */
    }
}

TEST(null_out_is_rejected) {
    CHECK(!el2_mmio_decode(dab(2, false, 5, true, false), NULL));
}

TEST(extend_unsigned_narrows_to_the_access_size) {
    CHECK_EQ(el2_mmio_extend(0xdeadbeefcafebabeULL, 1, false, true), 0xbe);
    CHECK_EQ(el2_mmio_extend(0xdeadbeefcafebabeULL, 2, false, true), 0xbabe);
    CHECK_EQ(el2_mmio_extend(0xdeadbeefcafebabeULL, 4, false, true), 0xcafebabe);
    CHECK_EQ(el2_mmio_extend(0xdeadbeefcafebabeULL, 8, false, true), 0xdeadbeefcafebabe);
}

TEST(extend_unsigned_to_a_w_register_keeps_32_bits) {
    CHECK_EQ(el2_mmio_extend(0xffffffffcafebabeULL, 4, false, false), 0xcafebabe);
}

TEST(extend_signed_fills_from_the_sign_bit) {
    CHECK_EQ(el2_mmio_extend(0x80, 1, true, true), 0xffffffffffffff80ULL);
    CHECK_EQ(el2_mmio_extend(0x7f, 1, true, true), 0x7f);
    CHECK_EQ(el2_mmio_extend(0x8000, 2, true, true), 0xffffffffffff8000ULL);
    CHECK_EQ(el2_mmio_extend(0x80000000U, 4, true, true), 0xffffffff80000000ULL);
    /* a full doubleword is already sign-filled: the extension is a no-op */
    CHECK_EQ(el2_mmio_extend(0x8000000000000000ULL, 8, true, true), 0x8000000000000000ULL);
}

TEST(extend_signed_to_a_w_register_keeps_32_bits) {
    CHECK_EQ(el2_mmio_extend(0x80, 1, true, false), 0xffffff80U);
    CHECK_EQ(el2_mmio_extend(0x8000, 2, true, false), 0xffff8000U);
}

TEST(extend_rejects_sizes_that_are_not_an_access_size) {
    CHECK_EQ(el2_mmio_extend(0xff, 0, true, true), 0);
    CHECK_EQ(el2_mmio_extend(0xff, 3, true, true), 0);
    CHECK_EQ(el2_mmio_extend(0xff, 9, true, true), 0);
}

TEST(hpfar_fipa_and_the_far_offset_compose_the_ipa) {
    u64 ipa = 0;

    /* the synthetic GICD window of the M1 plan; the PAR fault status below must be ignored */
    CHECK(el2_mmio_ipa(0xfffff803e2740234ULL, 0x1f0000000ULL, 0x809, &ipa));
    CHECK_EQ(ipa, 0x1f000000234ULL);
    /* HPFAR[3:0] is outside FIPA */
    CHECK(el2_mmio_ipa(0xfffff803e2740234ULL, 0x1f000000fULL, 0x809, &ipa));
    CHECK_EQ(ipa, 0x1f000000234ULL);
}

TEST(zero_hpfar_falls_back_to_par_and_keeps_the_page_offset) {
    u64 ipa = 0;

    /* the el2_par_to_ipa fixture: PAR PA[47:12] with the FAR offset, attributes dropped */
    CHECK(el2_mmio_ipa(0xfffff803e2740afcULL, 0, 0x0000010049300000ULL, &ipa));
    CHECK_EQ(ipa, 0x10049300afcULL);
}

TEST(par_fault_rejects_and_leaves_the_ipa_untouched) {
    u64 ipa = 0x5555aaaa5555aaaaULL;

    CHECK(!el2_mmio_ipa(0x1000, 0, 0x809, &ipa)); /* F with a fault status */
    CHECK(!el2_mmio_ipa(0x1000, 0, 1, &ipa));     /* bare F: the stage-1 walk found nothing */
    CHECK_EQ(ipa, 0x5555aaaa5555aaaaULL);         /* a stage-1 fault belongs to the guest */
}

TEST(a_zero_ipa_from_a_clean_par_is_a_real_ipa) {
    u64 ipa = 0x1234;

    CHECK(el2_mmio_ipa(0, 0, 0, &ipa));
    CHECK_EQ(ipa, 0);
}

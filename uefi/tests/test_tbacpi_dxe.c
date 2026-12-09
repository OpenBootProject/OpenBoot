// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
// Host test of OpenBootTbAcpiDxe (TbAcpiDxe.c + TbAcpiPatch.c + TbAcpiAml.c, OPENBOOT_ACPI_TB FDs): the header check of the compiled-in table (signature,
// OEM table id, length, checksum), the refusal without the SMP / AIC records or without a valid type-23 record, the sentinel patch (every TBN / ATC line
// from the record's block, the HPM line, TBEN, hpm-live, the checksum; a disabled port; refusals that leave the bytes unchanged), a failed install that is
// not fatal and can be retried, exactly one install, the bytes handed to InstallAcpiTable equal to the patched array, and, when iasl is available (IASL env or PATH), that TbAcpi.asl still compiles to the same bytes
// from offset 36 on (-DTBACPI_ASL_PATH names the ASL). Compiled twice by uefi/test.sh: without and with -DOPENBOOT_ACPI_TB_DP. Without: a record with DP_EV /
// DpIntid patches the table exactly as before (sha256 of the patched table typed by hand from the commit before the switch). With: the DP table has one DP
// descriptor per port (616 / 680), a record with a wrong DpIntid, DP_EV on port 1 or on a port without forwarding is refused, a table with 0 or 2 DP
// descriptors is refused, and the plain table is refused (no DP descriptor).

#define _DEFAULT_SOURCE 1
#include <assert.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "TbAcpiDxe.h"

// The table under test: the plain one, or with -DOPENBOOT_ACPI_TB_DP (OPENBOOT_ACPI_TB_DP FDs) the -D OB_TB_DP one.
#ifdef OPENBOOT_ACPI_TB_DP
#define AML    mTbAcpiAmlDp
#define AMLSZ  mTbAcpiAmlDpSize
#else
#define AML    mTbAcpiAml
#define AMLSZ  mTbAcpiAmlSize
#endif

extern int tbacpi_shim_pools;
static int installs, install_calls;
static EFI_STATUS install_result = EFI_SUCCESS;
static UINT8 *installed;
static UINTN installed_size;

static EFI_STATUS EFIAPI install_table(EFI_ACPI_TABLE_PROTOCOL *This, VOID *Buf, UINTN Size, UINTN *Key)
{
    install_calls++;
    if (EFI_ERROR(install_result))
        return install_result;
    installs++;
    free(installed);
    installed = malloc(Size);
    assert(installed != NULL);
    memcpy(installed, Buf, Size);
    installed_size = Size;
    *Key = 0x55;
    return EFI_SUCCESS;
}

static void header_check(void)
{
    UINT8 *t = malloc(AMLSZ);
    EFI_ACPI_DESCRIPTION_HEADER *h = (EFI_ACPI_DESCRIPTION_HEADER *)t;

    assert(t != NULL);
    assert(TbAcpiCheckTable(AML, AMLSZ) == EFI_SUCCESS);
    assert(!memcmp(AML, "SSDT", 4) && !memcmp(AML + 16, "TBACPI  ", 8) && !memcmp(AML + 10, "OPENBT", 6));
    assert(TbAcpiCheckTable(NULL, AMLSZ) == EFI_INVALID_PARAMETER);
    assert(TbAcpiCheckTable(AML, 10) == EFI_INVALID_PARAMETER);
    assert(TbAcpiCheckTable(AML, AMLSZ - 1) == EFI_INVALID_PARAMETER);
    memcpy(t, AML, AMLSZ);
    t[0] = 'D';
    assert(TbAcpiCheckTable(t, AMLSZ) == EFI_INVALID_PARAMETER);
    memcpy(t, AML, AMLSZ);
    h->OemTableId ^= 1;
    assert(TbAcpiCheckTable(t, AMLSZ) == EFI_INVALID_PARAMETER);
    memcpy(t, AML, AMLSZ);
    t[AMLSZ - 1] ^= 0x01;
    assert(TbAcpiCheckTable(t, AMLSZ) == EFI_CRC_ERROR);
    free(t);
    puts("test_tbacpi_dxe: header check OK");
}

static void good_record(OPENBOOT_TB_EXTENSION *r)
{
    memset(r, 0, sizeof *r);
    r->Header.Type = OPENBOOT_EXT_THUNDERBOLT;
    r->Header.Size = sizeof *r;
    r->Version = OPENBOOT_TB_VERSION;
    r->PortCount = OPENBOOT_TB_PORTS;
    for (UINT8 p = 1; p <= 3; p++) {
        OPENBOOT_TB_PORT *q = &r->Port[p - 1];

        q->Port = p;
        q->Flags = OPENBOOT_TB_P_PRESENT;
        q->AcioLines = 25;
        q->CpuLines = 4;
        q->DartLines = 1;
        if (p == 1)
            continue;
        q->Flags |= OPENBOOT_TB_P_ENABLED | OPENBOOT_TB_P_NHI_FWD | OPENBOOT_TB_P_HPM_EV | OPENBOOT_TB_P_PCIE;
        q->IntidBase = 512 + 64 * (p - 1);
        q->HpmIntid = q->IntidBase + 30;
    }
}

/* every Interrupt descriptor value (0x89 06 00 flags 01 dword) in the table body, and DWordConst values of TBEN / hpm-live by name */
static int has_intid(const UINT8 *t, UINTN n, UINT32 v)
{
    for (UINTN o = 36; o + 9 <= n; o++)
        if (t[o] == 0x89 && t[o + 1] == 6 && t[o + 2] == 0 && t[o + 4] == 1 &&
            (UINT32)(t[o + 5] | t[o + 6] << 8 | t[o + 7] << 16 | (UINT32)t[o + 8] << 24) == v)
            return 1;
    return 0;
}

static int sentinels_left(const UINT8 *t, UINTN n)
{
    for (UINTN o = 36; o + 4 <= n; o++)
        if (t[o + 3] == 0x0B && t[o + 2] == 0x7B && (t[o + 1] == 0x02 || t[o + 1] == 0x03 || t[o + 1] == 0xE0 || t[o + 1] == 0xF0))
            return 1;
    return 0;
}

static long name_value(const UINT8 *t, UINTN n, const char *name4)
{
    for (UINTN o = 36; o + 9 <= n; o++)
        if (t[o] == 0x08 && !memcmp(t + o + 1, name4, 4) && t[o + 5] == 0x0C)
            return (long)(t[o + 6] | t[o + 7] << 8 | t[o + 8] << 16 | (UINT32)t[o + 9] << 24);
    return -1;
}

static void patch_rules(void)
{
    OPENBOOT_TB_EXTENSION r;
    TBACPI_PATCH_COUNTS c;
    UINT8 *t = malloc(AMLSZ), *u = malloc(AMLSZ);

    assert(t != NULL && u != NULL);
    good_record(&r);
    assert(TbAcpiRecordCheck(&r) == EFI_SUCCESS);
    memcpy(t, AML, AMLSZ);
    assert(sentinels_left(t, AMLSZ));
    assert(TbAcpiPatch(t, AMLSZ, &r, &c) == EFI_SUCCESS);
    assert(c.Tbn[2] == 31 && c.Tbn[3] == 31 && c.Atc[2] == 5 && c.Atc[3] == 5 && c.En[2] == 1 && c.En[3] == 1 && c.Hpm[2] == 1 && c.Hpm[3] == 1);
    assert(TbAcpiCheckTable(t, AMLSZ) == EFI_SUCCESS);
    assert(!sentinels_left(t, AMLSZ));
    for (UINT32 i = 0; i <= 30; i++)
        assert(has_intid(t, AMLSZ, 576 + i) && has_intid(t, AMLSZ, 640 + i));
    for (UINT32 i = 32; i <= 36; i++)
        assert(has_intid(t, AMLSZ, 576 + i) && has_intid(t, AMLSZ, 640 + i));
    assert(!has_intid(t, AMLSZ, 512) && !has_intid(t, AMLSZ, 541) && !has_intid(t, AMLSZ, 607));
    assert(name_value(t, AMLSZ, "TBEN") == 1);

    /* port 3 without forwarding: hidden (TBEN 0), its lines stay unique in its own block, hpm-live 0 */
    good_record(&r);
    r.Port[2].Flags = OPENBOOT_TB_P_PRESENT | OPENBOOT_TB_P_ENABLED;
    r.Port[2].IntidBase = r.Port[2].HpmIntid = 0;
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_SUCCESS && TbAcpiCheckTable(t, AMLSZ) == EFI_SUCCESS);
    assert(has_intid(t, AMLSZ, 576) && has_intid(t, AMLSZ, 606) && has_intid(t, AMLSZ, 640) && has_intid(t, AMLSZ, 670));
    {
        int en1 = 0;
        long v[2] = {-1, -1};

        for (UINTN o = 36; o + 9 <= AMLSZ; o++)
            if (t[o] == 0x08 && !memcmp(t + o + 1, "TBEN", 4) && t[o + 5] == 0x0C && en1 < 2)
                v[en1++] = (long)(t[o + 6] | t[o + 7] << 8 | t[o + 8] << 16 | (UINT32)t[o + 9] << 24);
        assert(en1 == 2 && v[0] == 1 && v[1] == 0); /* TBN1 then TBN2 */
    }

    /* bad records: nothing written */
    good_record(&r);
    r.Version = 2;
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_UNSUPPORTED && !memcmp(t, AML, AMLSZ));
    good_record(&r);
    r.Port[0].Flags |= OPENBOOT_TB_P_ENABLED; /* port 1 is the debug link */
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    good_record(&r);
    r.Port[1].IntidBase = 600;
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    good_record(&r);
    r.Port[2].HpmIntid = 671;
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    good_record(&r);
    r.Header.Size = 96;
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED && TbAcpiRecordCheck(NULL) == EFI_UNSUPPORTED);

    /* a sentinel count off by one (one TBN2 descriptor renamed out of range): refused, the bytes unchanged */
    good_record(&r);
    memcpy(u, AML, AMLSZ);
    for (UINTN o = 36; o + 9 <= AMLSZ; o++)
        if (u[o] == 0x89 && u[o + 5] == 0x05 && u[o + 6] == 0x03 && u[o + 7] == 0x7B && u[o + 8] == 0x0B) { /* 0x0B7B0305 */
            u[o + 5] = 0x28;                                                                                  /* index 40: no such line */
            break;
        }
    memcpy(t, u, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_NOT_FOUND && !memcmp(t, u, AMLSZ));
    free(t);
    free(u);
    puts("test_tbacpi_dxe: patch rules OK");
}

static void install_rules(void)
{
    EFI_ACPI_TABLE_PROTOCOL acpi;
    OPENBOOT_SMP_EXTENSION smp;
    OPENBOOT_AIC_EXTENSION aic;
    OPENBOOT_TB_EXTENSION tb;
    UINT8 *want = malloc(AMLSZ);
    UINTN key = 7;
    UINT8 bad[64];

    assert(want != NULL);
    good_record(&tb);
    memcpy(want, AML, AMLSZ);
    assert(TbAcpiPatch(want, AMLSZ, &tb, NULL) == EFI_SUCCESS);

    memset(&acpi, 0, sizeof acpi);
    acpi.InstallAcpiTable = install_table;
    memset(&smp, 0, sizeof smp);
    memset(&aic, 0, sizeof aic);
    smp.CpuCount = 18;
    aic.VectorCount = 18;
    // refusals: nothing reaches InstallAcpiTable
    assert(TbAcpiInstall(NULL, &smp, &aic, &tb, AML, AMLSZ, &key) == EFI_INVALID_PARAMETER);
    assert(TbAcpiInstall(&acpi, &smp, &aic, &tb, AML, AMLSZ, NULL) == EFI_INVALID_PARAMETER);
    assert(TbAcpiInstall(&acpi, NULL, &aic, &tb, AML, AMLSZ, &key) == EFI_UNSUPPORTED && key == 0);
    assert(TbAcpiInstall(&acpi, &smp, NULL, &tb, AML, AMLSZ, &key) == EFI_UNSUPPORTED);
    aic.VectorCount = 17;
    assert(TbAcpiInstall(&acpi, &smp, &aic, &tb, AML, AMLSZ, &key) == EFI_UNSUPPORTED);
    aic.VectorCount = 18;
    memset(bad, 0, sizeof bad);
    assert(TbAcpiInstall(&acpi, &smp, &aic, &tb, bad, sizeof bad, &key) == EFI_INVALID_PARAMETER);
    // no record, no table
    assert(TbAcpiInstall(&acpi, &smp, &aic, NULL, AML, AMLSZ, &key) == EFI_UNSUPPORTED && key == 0);
    assert(install_calls == 0);
    // a failed install is returned, not fatal, and a later call may install
    install_result = EFI_OUT_OF_RESOURCES;
    assert(TbAcpiInstall(&acpi, &smp, &aic, &tb, AML, AMLSZ, &key) == EFI_OUT_OF_RESOURCES && key == 0);
    assert(install_calls == 1 && installs == 0);
    install_result = EFI_SUCCESS;
    assert(TbAcpiInstall(&acpi, &smp, &aic, &tb, AML, AMLSZ, &key) == EFI_SUCCESS && key == 0x55);
    assert(installs == 1 && installed_size == AMLSZ && !memcmp(installed, want, AMLSZ));
    assert(TbAcpiCheckTable(installed, installed_size) == EFI_SUCCESS);
    // once only
    assert(TbAcpiInstall(&acpi, &smp, &aic, &tb, AML, AMLSZ, &key) == EFI_ALREADY_STARTED && key == 0);
    assert(installs == 1 && install_calls == 2);
    assert(tbacpi_shim_pools == 0);   // the pool copy handed to InstallAcpiTable is freed, on success and on failure
    free(want);
    puts("test_tbacpi_dxe: install rules OK");
}

static int run(const char *cmd)
{
    return system(cmd);
}

#ifndef OPENBOOT_ACPI_TB_DP
/* sha256 of a buffer as lower-case hex (the patched table is compared with a value typed by hand from the commit before the DP switch) */
static void sha256_hex(const UINT8 *d, UINTN n, char out[65])
{
    static const UINT32 K[64] = {
        0x428a2f98, 0x71374491, 0xb5c0fbcf, 0xe9b5dba5, 0x3956c25b, 0x59f111f1, 0x923f82a4, 0xab1c5ed5, 0xd807aa98, 0x12835b01, 0x243185be, 0x550c7dc3,
        0x72be5d74, 0x80deb1fe, 0x9bdc06a7, 0xc19bf174, 0xe49b69c1, 0xefbe4786, 0x0fc19dc6, 0x240ca1cc, 0x2de92c6f, 0x4a7484aa, 0x5cb0a9dc, 0x76f988da,
        0x983e5152, 0xa831c66d, 0xb00327c8, 0xbf597fc7, 0xc6e00bf3, 0xd5a79147, 0x06ca6351, 0x14292967, 0x27b70a85, 0x2e1b2138, 0x4d2c6dfc, 0x53380d13,
        0x650a7354, 0x766a0abb, 0x81c2c92e, 0x92722c85, 0xa2bfe8a1, 0xa81a664b, 0xc24b8b70, 0xc76c51a3, 0xd192e819, 0xd6990624, 0xf40e3585, 0x106aa070,
        0x19a4c116, 0x1e376c08, 0x2748774c, 0x34b0bcb5, 0x391c0cb3, 0x4ed8aa4a, 0x5b9cca4f, 0x682e6ff3, 0x748f82ee, 0x78a5636f, 0x84c87814, 0x8cc70208,
        0x90befffa, 0xa4506ceb, 0xbef9a3f7, 0xc67178f2};
    UINT32 h[8] = {0x6a09e667, 0xbb67ae85, 0x3c6ef372, 0xa54ff53a, 0x510e527f, 0x9b05688c, 0x1f83d9ab, 0x5be0cd19};
    UINTN total = ((n + 9 + 63) / 64) * 64;
    UINT8 *m = calloc(1, total);

    assert(m != NULL);
    memcpy(m, d, n);
    m[n] = 0x80;
    for (int i = 0; i < 8; i++)
        m[total - 1 - i] = (UINT8)(((UINT64)n * 8) >> (8 * i));
    for (UINTN o = 0; o < total; o += 64) {
        UINT32 w[64], a[8];

        for (int i = 0; i < 16; i++)
            w[i] = (UINT32)m[o + 4 * i] << 24 | (UINT32)m[o + 4 * i + 1] << 16 | (UINT32)m[o + 4 * i + 2] << 8 | m[o + 4 * i + 3];
        for (int i = 16; i < 64; i++) {
#define ROR(x, k) (((x) >> (k)) | ((x) << (32 - (k))))
            UINT32 s0 = ROR(w[i - 15], 7) ^ ROR(w[i - 15], 18) ^ (w[i - 15] >> 3);
            UINT32 s1 = ROR(w[i - 2], 17) ^ ROR(w[i - 2], 19) ^ (w[i - 2] >> 10);

            w[i] = w[i - 16] + s0 + w[i - 7] + s1;
        }
        memcpy(a, h, sizeof a);
        for (int i = 0; i < 64; i++) {
            UINT32 S1 = ROR(a[4], 6) ^ ROR(a[4], 11) ^ ROR(a[4], 25);
            UINT32 ch = (a[4] & a[5]) ^ (~a[4] & a[6]);
            UINT32 t1 = a[7] + S1 + ch + K[i] + w[i];
            UINT32 S0 = ROR(a[0], 2) ^ ROR(a[0], 13) ^ ROR(a[0], 22);
            UINT32 mj = (a[0] & a[1]) ^ (a[0] & a[2]) ^ (a[1] & a[2]);
            UINT32 t2 = S0 + mj;

            a[7] = a[6]; a[6] = a[5]; a[5] = a[4]; a[4] = a[3] + t1; a[3] = a[2]; a[2] = a[1]; a[1] = a[0]; a[0] = t1 + t2;
        }
        for (int i = 0; i < 8; i++)
            h[i] += a[i];
    }
    for (int i = 0; i < 8; i++)
        snprintf(out + 8 * i, 9, "%08x", h[i]);
    free(m);
}

#endif

/* a record that carries the DP event line on ports 2 and 3 (what OB_DCPX images with TB_SVC_PWR produce) */
static void dp_record(OPENBOOT_TB_EXTENSION *r)
{
    good_record(r);
    for (UINT8 p = 2; p <= 3; p++) {
        r->Port[p - 1].Flags |= OPENBOOT_TB_P_DP_EV;
        r->Port[p - 1].DpIntid = r->Port[p - 1].IntidBase + 40;
    }
}

#ifndef OPENBOOT_ACPI_TB_DP
/* without the switch: the plain table patched from a record with DP_EV / DpIntid is byte for byte the table patched from a record without
   them, and equals the value the commit before the switch produced (typed by hand: sha256 of the patched 19234-byte table) */
static void non_dp_identity(void)
{
    static const char golden[] = "a2f0bdde45949bbf1b026af49cdc48cf5e287f740a725ce2acd2dc2f0474353b";
    OPENBOOT_TB_EXTENSION r;
    UINT8 *t = malloc(AMLSZ);
    char hex[65];

    assert(t != NULL && AMLSZ == 19234);
    good_record(&r);
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_SUCCESS);
    sha256_hex(t, AMLSZ, hex);
    assert(!strcmp(hex, golden));
    dp_record(&r);
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_SUCCESS);
    sha256_hex(t, AMLSZ, hex);
    assert(!strcmp(hex, golden));
    /* the plain build does not look at DpIntid at all */
    r.Port[1].DpIntid = 7;
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_SUCCESS);
    sha256_hex(t, AMLSZ, hex);
    assert(!strcmp(hex, golden));
    free(t);
    puts("test_tbacpi_dxe: non-DP build patches as before OK");
}
#else
static void dp_rules(void)
{
    OPENBOOT_TB_EXTENSION r;
    TBACPI_PATCH_COUNTS c;
    UINT8 *t = malloc(AMLSZ), *u = malloc(AMLSZ);

    assert(t != NULL && u != NULL && AMLSZ == 19364);
    /* DP_EV with the right DpIntid: descriptor index 31 = 616 / 680; one DP descriptor per port; the 31 + 5 others as before */
    dp_record(&r);
    assert(TbAcpiRecordCheck(&r) == EFI_SUCCESS);
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, &c) == EFI_SUCCESS);
    assert(c.Dp[2] == 1 && c.Dp[3] == 1 && c.Tbn[2] == 31 && c.Tbn[3] == 31 && c.Atc[2] == 5 && c.Atc[3] == 5);
    assert(has_intid(t, AMLSZ, 616) && has_intid(t, AMLSZ, 680) && !sentinels_left(t, AMLSZ));
    assert(TbAcpiCheckTable(t, AMLSZ) == EFI_SUCCESS);
    /* the DP descriptor is the 32nd interrupt of TBN1 / TBN2: right after the HPM line (606 / 670) */
    {
        UINTN o1 = 0, o2 = 0;

        for (UINTN o = 36; o + 9 <= AMLSZ; o++)
            if (t[o] == 0x89 && t[o + 1] == 6 && t[o + 2] == 0 && t[o + 4] == 1) {
                UINT32 v = (UINT32)(t[o + 5] | t[o + 6] << 8 | t[o + 7] << 16 | (UINT32)t[o + 8] << 24);

                if (v == 606) o1 = o;
                if (v == 670) o2 = o;
            }
        assert(o1 != 0 && o2 != 0);
        assert(t[o1 + 9] == 0x89 && (UINT32)(t[o1 + 14] | t[o1 + 15] << 8) == 616);
        assert(t[o2 + 9] == 0x89 && (UINT32)(t[o2 + 14] | t[o2 + 15] << 8) == 680);
    }
    /* a record without DP_EV (DpIntid 0) still patches: the line is the block's unique +40, never raised */
    good_record(&r);
    memcpy(t, AML, AMLSZ);
    assert(TbAcpiRecordCheck(&r) == EFI_SUCCESS && TbAcpiPatch(t, AMLSZ, &r, &c) == EFI_SUCCESS);
    assert(has_intid(t, AMLSZ, 616) && has_intid(t, AMLSZ, 680));
    /* record refusals */
    dp_record(&r);
    r.Port[1].DpIntid = 617;
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    dp_record(&r);
    r.Port[2].DpIntid = 0;
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    good_record(&r);
    r.Port[1].DpIntid = 616; /* DpIntid without DP_EV */
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    dp_record(&r);
    r.Port[0].Flags |= OPENBOOT_TB_P_DP_EV; /* port 1 never */
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    dp_record(&r);
    r.Port[2].Flags = OPENBOOT_TB_P_PRESENT | OPENBOOT_TB_P_ENABLED | OPENBOOT_TB_P_DP_EV; /* DP_EV on a port without forwarding */
    r.Port[2].IntidBase = r.Port[2].HpmIntid = r.Port[2].DpIntid = 0;
    assert(TbAcpiRecordCheck(&r) == EFI_UNSUPPORTED);
    /* tables with 0 or 2 DP descriptors, and the plain table, are refused and left unchanged */
    dp_record(&r);
    memcpy(u, AML, AMLSZ);
    for (UINTN o = 36; o + 9 <= AMLSZ; o++)
        if (u[o] == 0x89 && u[o + 5] == 0x28 && u[o + 6] == 0x03 && u[o + 7] == 0x7B && u[o + 8] == 0x0B) { /* TBN2 DP sentinel 0x0B7B0328 -> index 0 */
            u[o + 5] = 0x00;
            break;
        }
    memcpy(t, u, AMLSZ);
    assert(memcmp(u, AML, AMLSZ) != 0);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_NOT_FOUND && !memcmp(t, u, AMLSZ));
    memcpy(u, AML, AMLSZ);
    for (UINTN o = 36; o + 9 <= AMLSZ; o++)
        if (u[o] == 0x89 && u[o + 5] == 0x05 && u[o + 6] == 0x02 && u[o + 7] == 0x7B && u[o + 8] == 0x0B) { /* TBN1 index 5 -> a second DP descriptor */
            u[o + 5] = 0x28;
            break;
        }
    memcpy(t, u, AMLSZ);
    assert(TbAcpiPatch(t, AMLSZ, &r, NULL) == EFI_NOT_FOUND && !memcmp(t, u, AMLSZ));
    memcpy(t, mTbAcpiAml, mTbAcpiAmlSize);
    assert(TbAcpiPatch(t, mTbAcpiAmlSize, &r, NULL) == EFI_NOT_FOUND && !memcmp(t, mTbAcpiAml, mTbAcpiAmlSize));
    free(t);
    free(u);
    puts("test_tbacpi_dxe: DP build rules OK");
}
#endif

static int compile_matches(const char *defs, const UINT8 *blob, UINTN blobsz)
{
#if defined(TBACPI_ASL_PATH)
    const char *iasl = getenv("IASL");
    char dir[] = "/tmp/tbacpi-dxe-XXXXXX";
    char cmd[2048], path[1024];
    FILE *f;
    long n;
    UINT8 *src;

    if (iasl == NULL || iasl[0] == 0)
        iasl = "iasl";
    snprintf(cmd, sizeof cmd, "command -v '%s' >/dev/null 2>&1", iasl);
    if (run(cmd) != 0) {
        puts("test_tbacpi_dxe: iasl not found, ASL-vs-blob comparison skipped");
        return 0;
    }
    assert(mkdtemp(dir) != NULL);
    snprintf(cmd, sizeof cmd, "cd '%s' && cp '%s' TbAcpi.asl && '%s' %s TbAcpi.asl >iasl.log 2>&1", dir, TBACPI_ASL_PATH, iasl, defs);
    assert(run(cmd) == 0);
    snprintf(path, sizeof path, "%s/TbAcpi.aml", dir);
    f = fopen(path, "rb");
    assert(f != NULL);
    fseek(f, 0, SEEK_END);
    n = ftell(f);
    fseek(f, 0, SEEK_SET);
    src = malloc((size_t)n);
    assert(src != NULL && fread(src, 1, (size_t)n, f) == (size_t)n);
    fclose(f);
    assert((UINTN)n == blobsz);
    assert(!memcmp(src, blob, 8));
    assert(!memcmp(src + 10, blob + 10, 18));   // OEM id, OEM table id, OEM revision
    assert(!memcmp(src + 36, blob + 36, blobsz - 36));
    free(src);
    snprintf(cmd, sizeof cmd, "rm -rf '%s'", dir);
    run(cmd);
    return 1;
#else
    (void)defs; (void)blob; (void)blobsz;
    puts("test_tbacpi_dxe: TBACPI_ASL_PATH not set, ASL-vs-blob comparison skipped");
    return 0;
#endif
}

static void asl_matches_blob(void)
{
    /* the plain blob is today's ASL without -D, in every build; the DP blob is the same ASL with -D OB_TB_DP */
    if (compile_matches("", mTbAcpiAml, mTbAcpiAmlSize))
        puts("test_tbacpi_dxe: TbAcpi.asl compiles to the blob (offset 36 on) OK");
#ifdef OPENBOOT_ACPI_TB_DP
    if (compile_matches("-D OB_TB_DP", mTbAcpiAmlDp, mTbAcpiAmlDpSize))
        puts("test_tbacpi_dxe: TbAcpi.asl -D OB_TB_DP compiles to the DP blob (offset 36 on) OK");
#endif
}

int main(void)
{
    header_check();
    patch_rules();
#ifdef OPENBOOT_ACPI_TB_DP
    dp_rules();
#else
    non_dp_identity();
#endif
    install_rules();
    asl_matches_blob();
    free(installed);
    puts("OpenBoot TB SSDT DXE tests OK");
    return 0;
}

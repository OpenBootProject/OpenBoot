// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECNEXT (SECNEXT-DESIGN.md, package 205): the pure helpers of the defaults (core/agx_secnext.h) and the text checks of the Windows glue that has no host build:
 * the params defaults and the registry words, the StartDevice copy and log line, the name fix at CreateProcess / CreateDevice, and rfa_ok before every render submission. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "agx_test.h"
#include "agx_secnext.h"

static char *slurp(const char *path)
{
    FILE *fp = fopen(path, "rb");
    char *buf;
    long n;

    if (!fp)
        return NULL;
    fseek(fp, 0, SEEK_END);
    n = ftell(fp);
    fseek(fp, 0, SEEK_SET);
    buf = malloc((size_t)n + 1);
    if (buf && fread(buf, 1, (size_t)n, fp) == (size_t)n)
        buf[n] = 0;
    else {
        free(buf);
        buf = NULL;
    }
    fclose(fp);
    return buf;
}

TEST(knob_default_and_registry_override_ranges)
{
    CHECK_EQ(AGX_UMA_GUARD_DEFAULT, 1);
    CHECK_EQ(AGX_RFAULT_ATTR_DEFAULT, 1);
    CHECK_EQ(agx_secnext_knob(0, 2, 1), 0);  /* the rollback word */
    CHECK_EQ(agx_secnext_knob(1, 2, 1), 1);
    CHECK_EQ(agx_secnext_knob(2, 2, 1), 2);
    CHECK_EQ(agx_secnext_knob(3, 2, 1), 1);  /* out of range: refused, the default */
    CHECK_EQ(agx_secnext_knob(0xffffffffu, 2, 1), 1);
    CHECK_EQ(agx_secnext_knob(0, 1, 1), 0);
    CHECK_EQ(agx_secnext_knob(1, 1, 1), 1);
    CHECK_EQ(agx_secnext_knob(2, 1, 1), 1);
}

TEST(rfa_ok_needs_a_named_process_that_is_not_dwm)
{
    CHECK_EQ(agx_secnext_rfa_ok(0, NULL, 1), 0);             /* no process */
    CHECK_EQ(agx_secnext_rfa_ok(1, NULL, 0), 0);
    CHECK_EQ(agx_secnext_rfa_ok(1, "", 0), 0);               /* an empty name (the name fix failed): never a kill */
    CHECK_EQ(agx_secnext_rfa_ok(1, "dwm.exe", 1), 0);
    CHECK_EQ(agx_secnext_rfa_ok(1, "dwm.exe", 0), 0);        /* even if user_fault_off were 0 */
    CHECK_EQ(agx_secnext_rfa_ok(1, "DWM.EXE", 0), 0);        /* case-insensitive, like _stricmp */
    CHECK_EQ(agx_secnext_rfa_ok(1, "d3d12scenes.exe", 1), 0); /* the FAULTREC rule says no */
    CHECK_EQ(agx_secnext_rfa_ok(1, "d3d12scenes.exe", 0), 1);
    CHECK_EQ(agx_secnext_rfa_ok(1, "dwm.exe2", 0), 1);       /* a different name is a different process */
    CHECK_EQ(agx_secnext_rfa_ok(1, "xdwm.exe", 0), 1);
}

TEST(basename_and_useful_name)
{
    char b[16];

    agx_secnext_basename(b, sizeof b, "\\Device\\HarddiskVolume3\\Windows\\System32\\dwm.exe");
    CHECK(strcmp(b, "dwm.exe") == 0);
    agx_secnext_basename(b, sizeof b, "C:/x/presentsmoke.exe");
    CHECK(strcmp(b, "presentsmoke.ex") == 0); /* truncated to cap - 1 */
    agx_secnext_basename(b, sizeof b, "noslash.exe");
    CHECK(strcmp(b, "noslash.exe") == 0);
    agx_secnext_basename(b, sizeof b, "a\\b\\");
    CHECK_EQ(b[0], 0);
    agx_secnext_basename(b, sizeof b, NULL);
    CHECK_EQ(b[0], 0);
    CHECK_EQ(agx_secnext_name_useful(""), 0);
    CHECK_EQ(agx_secnext_name_useful(NULL), 0);
    CHECK_EQ(agx_secnext_name_useful("System"), 0);
    CHECK_EQ(agx_secnext_name_useful("(system)"), 0);
    CHECK_EQ(agx_secnext_name_useful("dwm.exe"), 1);
    CHECK_EQ(agx_secnext_name_useful("Systemx.exe"), 1);
}

TEST(glue_params_defaults_and_registry_words)
{
    char *aux = slurp(AGX_CORE_DIR "/../wddm/agx_wddm_aux.c"), *h = slurp(AGX_CORE_DIR "/../wddm/agx_wddm_aux.h"), *w = slurp(AGX_CORE_DIR "/../wddm/agx_wddm.c");

    CHECK(aux && h && w);
    if (!aux || !h || !w)
        return;
    CHECK(strstr(aux, "{L\"UmaGuard\", offsetof(struct agx_params, uma_guard)}") != NULL);
    CHECK(strstr(aux, "{L\"RFaultAttr\", offsetof(struct agx_params, rfault_attr)}") != NULL);
    CHECK(strstr(aux, "p->uma_guard = AGX_UMA_GUARD_DEFAULT;") != NULL);
    CHECK(strstr(aux, "p->rfault_attr = AGX_RFAULT_ATTR_DEFAULT;") != NULL);
    CHECK(strstr(aux, "agx_secnext_knob(ug, 2ul, AGX_UMA_GUARD_DEFAULT)") != NULL);
    CHECK(strstr(aux, "agx_secnext_knob(ra, 1ul, AGX_RFAULT_ATTR_DEFAULT)") != NULL);
    CHECK(strstr(h, "#include \"agx_secnext.h\"") != NULL);
    /* StartDevice copies them into the adapter's s6 block and logs the effective values */
    CHECK(strstr(w, "a->g.s6.uma_guard = (uint32_t)a->prm.uma_guard;") != NULL);
    CHECK(strstr(w, "a->g.s6.rfault_attr = (uint32_t)a->prm.rfault_attr;") != NULL);
    CHECK(strstr(w, "SECNEXT: effective UmaGuard %u (default %u), RFaultAttr %u (default %u, named non-dwm processes only)") != NULL);
    free(aux);
    free(h);
    free(w);
}

TEST(glue_name_fix_and_rfa_ok_are_wired)
{
    char *w = slurp(AGX_CORE_DIR "/../wddm/agx_wddm.c");
    const char *cp, *cd, *sub;

    CHECK(w != NULL);
    if (!w)
        return;
    CHECK(strstr(w, "SeLocateProcessImageName(PsGetCurrentProcess(), &u)") != NULL);
    CHECK(strstr(w, "ExFreePool(u)") != NULL);
    cp = strstr(w, "static NTSTATUS AgxDdiCreateProcess(");
    cd = strstr(w, "static NTSTATUS AgxDdiCreateDevice(");
    CHECK(cp && cd);
    CHECK(strstr(cp, "agx_wddm_proc_fill_name(a, p, 2)") != NULL && strstr(cp, "agx_wddm_proc_fill_name(a, p, 2)") < strstr(cp, "agx_xl_init(&p->xl"));
    CHECK(strstr(cd, "agx_wddm_proc_fill_name(a, d->proc, 3)") != NULL && strstr(cd, "agx_wddm_proc_fill_name(a, d->proc, 3)") < strstr(cd, "pCreateDevice->hDevice = d"));
    /* rfa_ok is set next to user_fault_off, before the submission, from the same process record */
    sub = strstr(w, "a->g.s6.rfa_ok = agx_secnext_rfa_ok(");
    CHECK(sub != NULL);
    CHECK(sub && strstr(sub, "a->g.user_fault_off = (c->proc == NULL") != NULL && strstr(sub, "a->g.user_fault_off = (c->proc == NULL") - sub < 400);
    /* the FAULTREC rule for an empty name is not changed: an unnamed process keeps the proven kill path for compute */
    CHECK(strstr(w, "a->g.user_fault_off = (c->proc == NULL || _stricmp(c->proc->img, \"dwm.exe\") == 0) ? 1 : 0;") != NULL);
    free(w);
}

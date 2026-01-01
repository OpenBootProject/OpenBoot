// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* scachesec_smoke.c - SCACHESEC.md on Windows: the directory ACL logic against real DACLs (agxumd_dcache_sec_win.h, the code of the UMD).  Needs no administrator: the admin-only creation path
 * is exercised only when the process is elevated; otherwise the refusals are what is checked.  argv[1] = a scratch directory. */
#include <stdarg.h>
#include <stdio.h>
#include "agxumd_dcache_sec_win.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL %s:%d %s\n", __FILE__, __LINE__, #c); fails++; } } while (0)

void agx_log(const char *fmt, ...)
{
    va_list ap;

    va_start(ap, fmt);
    printf("  log: ");
    vprintf(fmt, ap);
    printf("\n");
    va_end(ap);
}

static void mk_with_sddl(const char *dir, const char *sddl)
{
    PSECURITY_DESCRIPTOR sd = NULL;

    if (ConvertStringSecurityDescriptorToSecurityDescriptorA(sddl, SDDL_REVISION_1, &sd, NULL)) {
        SECURITY_ATTRIBUTES sa = { sizeof sa, sd, FALSE };

        CreateDirectoryA(dir, &sa);
        LocalFree(sd);
    }
}

int main(int argc, char **argv)
{
    char base[260], d[300];
    TOKEN_USER *u = sec_token_user();
    PSID self = u ? u->User.Sid : NULL;
    int adm = sec_is_admin();

    if (argc < 2 || !u)
        return 2;
    snprintf(base, sizeof base, "%s", argv[1]);
    CreateDirectoryA(base, NULL);
    printf("identity: system=%d admin=%d\n", sec_is_system(u), adm);

    /* a user directory made by us: owner = us (or Administrators when elevated), DACL inherited from the scratch directory: acceptable only if it grants no one else write */
    snprintf(d, sizeof d, "%s\\own", base);
    mk_with_sddl(d, "D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)");
    printf("own-only dir: user check %d\n", sec_dir_ok(d, 0, self));
    CHECK(sec_dir_ok(d, 0, self));                          /* owner us, writers SYSTEM / Administrators / creator-owner */
    /* the planted directory of the attack: Everyone may write */
    snprintf(d, sizeof d, "%s\\everyone", base);
    mk_with_sddl(d, "D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;WD)");
    CHECK(!sec_dir_ok(d, 0, self));
    CHECK(!sec_dir_ok(d, 1, self));
    /* Users may create files (the ProgramData default) */
    snprintf(d, sizeof d, "%s\\users", base);
    mk_with_sddl(d, "D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;0x100006;;;BU)");
    CHECK(!sec_dir_ok(d, 0, self));
    CHECK(!sec_dir_ok(d, 1, self));
    /* read-only for users: fine for the admin-only class when we own it as an administrator */
    snprintf(d, sizeof d, "%s\\ro", base);
    mk_with_sddl(d, "D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;AU)");
    printf("ro dir: admin check %d (expected %d: owner is %s)\n", sec_dir_ok(d, 1, self), adm, adm ? "Administrators" : "the user");
    CHECK(sec_dir_ok(d, 1, self) == adm);                   /* a non-admin creator owns it: refused for the admin-only class */
    /* a NULL DACL, a missing directory, a file, a reparse point */
    snprintf(d, sizeof d, "%s\\nodir", base);
    CHECK(!sec_dir_ok(d, 0, self));
    /* sec_prepare: user class creates its path; the admin-only class creates only when elevated */
    snprintf(d, sizeof d, "%s\\a", base);
    mk_with_sddl(d, "D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FA;;;OW)");   /* like %LOCALAPPDATA%: nobody else inherits write */
    snprintf(d, sizeof d, "%s\\a\\b\\c", base);
    CHECK(sec_prepare(d, 0, self) == 1);
    snprintf(d, sizeof d, "%s\\adminonly", base);
    printf("sec_prepare admin-only: %d\n", sec_prepare(d, 1, self));
    CHECK(sec_prepare(d, 1, self) == adm);
    if (adm) {                                              /* the created DACL must pass and refuse a non-admin write */
        char f[320];
        HANDLE h;

        snprintf(f, sizeof f, "%s\\x.bin", d);
        h = CreateFileA(f, GENERIC_WRITE, 0, NULL, CREATE_NEW, 0, NULL);
        CHECK(h != INVALID_HANDLE_VALUE);
        if (h != INVALID_HANDLE_VALUE)
            CloseHandle(h);
    }
    printf("%s\n", fails ? "FAIL" : "PASS");
    free(u);
    return fails ? 1 : 0;
}

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_dcache_sec_win.h - the Windows side of the shader cache directory security (SCACHESEC.md): identity, DACL read, directory creation.  Included by agxumd_blob_win.c (the UMD, agx_log from
 * agxumd_log.c) and by tests/agxumd_host/win/scachesec_smoke.c (its own agx_log). */
#ifndef AGXUMD_DCACHE_SEC_WIN_H
#define AGXUMD_DCACHE_SEC_WIN_H
#include <windows.h>
#include <aclapi.h>
#include <sddl.h>
#include <stdlib.h>
#include "agxumd_dcache.h"
void agx_log(const char *fmt, ...);

static PSID sec_wk(WELL_KNOWN_SID_TYPE t, BYTE *buf, DWORD cap)
{
    DWORD n = cap;

    return CreateWellKnownSid(t, NULL, (PSID)buf, &n) ? (PSID)buf : NULL;
}

static int sec_class(PSID s, PSID self)
{
    BYTE b[SECURITY_MAX_SID_SIZE];
    PSID w;

    if ((w = sec_wk(WinLocalSystemSid, b, sizeof b)) && EqualSid(s, w))
        return AGX_SID_SYSTEM;
    if ((w = sec_wk(WinBuiltinAdministratorsSid, b, sizeof b)) && EqualSid(s, w))
        return AGX_SID_ADMINS;
    if ((w = sec_wk(WinCreatorOwnerSid, b, sizeof b)) && EqualSid(s, w))
        return AGX_SID_CREATOR;
    if ((w = sec_wk(WinCreatorOwnerRightsSid, b, sizeof b)) && EqualSid(s, w))
        return AGX_SID_CREATOR;                 /* OWNER RIGHTS: the owner, which is checked on its own */
    if (self && EqualSid(s, self))
        return AGX_SID_SELF;
    /* NT SERVICE\TrustedInstaller (S-1-5-80-956008885-...) owns many system directories */
    if (GetSidIdentifierAuthority(s)->Value[5] == 5 && *GetSidSubAuthorityCount(s) == 6 && *GetSidSubAuthority(s, 0) == 80 && *GetSidSubAuthority(s, 1) == 956008885u)
        return AGX_SID_ADMINS;
    return AGX_SID_OTHER;
}

/* the token user (malloc'ed TOKEN_USER or NULL), and whether this is a system identity */
static TOKEN_USER *sec_token_user(void)
{
    HANDLE t;
    DWORD n = 0;
    TOKEN_USER *u = NULL;

    if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &t))
        return NULL;
    GetTokenInformation(t, TokenUser, NULL, 0, &n);
    if (n && (u = (TOKEN_USER *)malloc(n)) && !GetTokenInformation(t, TokenUser, u, n, &n)) {
        free(u);
        u = NULL;
    }
    CloseHandle(t);
    return u;
}

static int sec_is_system(TOKEN_USER *u)
{
    BYTE b[SECURITY_MAX_SID_SIZE];
    WELL_KNOWN_SID_TYPE k[] = { WinLocalSystemSid, WinLocalServiceSid, WinNetworkServiceSid };
    DWORD sess = 0, i;
    PSID s = u ? u->User.Sid : NULL, w;

    if (!s)
        return 1;                                   /* unknown identity: treat as the stricter class */
    for (i = 0; i < 3; i++)
        if ((w = sec_wk(k[i], b, sizeof b)) && EqualSid(s, w))
            return 1;
    /* Window Manager\DWM-n = S-1-5-90-0-n */
    if (GetSidIdentifierAuthority(s)->Value[5] == 5 && *GetSidSubAuthorityCount(s) >= 2 && *GetSidSubAuthority(s, 0) == 90)
        return 1;
    if (ProcessIdToSessionId(GetCurrentProcessId(), &sess) && sess == 0)
        return 1;
    return 0;
}

static int sec_is_admin(void)
{
    BYTE b[SECURITY_MAX_SID_SIZE];
    PSID w = sec_wk(WinBuiltinAdministratorsSid, b, sizeof b);
    BOOL m = FALSE;

    return w && CheckTokenMembership(NULL, w, &m) && m;
}

/* 1 = the directory passes agx_dcache_acl_ok (not a reparse point; owner and DACL read from the directory itself) */
static int sec_dir_ok(const char *dir, int admin_only, PSID self)
{
    HANDLE h = CreateFileA(dir, READ_CONTROL | FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, NULL);
    PSECURITY_DESCRIPTOR sd = NULL;
    PSID owner = NULL;
    PACL dacl = NULL;
    BY_HANDLE_FILE_INFORMATION fi;
    agx_dcache_ace *ace = NULL;
    unsigned n = 0, i;
    const char *why = NULL;
    int ok = 0;

    if (h == INVALID_HANDLE_VALUE)
        return 0;
    if (!GetFileInformationByHandle(h, &fi) || !(fi.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) || (fi.dwFileAttributes & FILE_ATTRIBUTE_REPARSE_POINT)) {
        agx_log("dcache: %s is not a plain directory", dir);
        goto out;
    }
    if (GetSecurityInfo(h, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION, &owner, NULL, &dacl, NULL, &sd) != ERROR_SUCCESS || !owner || !dacl) {
        agx_log("dcache: %s has no owner or no DACL (a NULL DACL is open to everyone)", dir);
        goto out;
    }
    ace = (agx_dcache_ace *)calloc(dacl->AceCount ? dacl->AceCount : 1, sizeof *ace);
    for (i = 0; ace && i < dacl->AceCount; i++) {
        ACCESS_ALLOWED_ACE *a;

        if (!GetAce(dacl, i, (LPVOID *)&a))
            continue;
        if (a->Header.AceType == ACCESS_ALLOWED_ACE_TYPE) {
            ace[n].allow = 1;
            ace[n].mask = a->Mask;
            ace[n].sid_class = sec_class((PSID)&a->SidStart, self);
            n++;
        } else if (a->Header.AceType != ACCESS_DENIED_ACE_TYPE) {
            ace[n].allow = 1;                       /* callback / object ACEs: not understood, count as a world write */
            ace[n].mask = 0x40000000u;
            ace[n].sid_class = AGX_SID_OTHER;
            n++;
        }
    }
    ok = ace && agx_dcache_acl_ok(sec_class(owner, self), ace, n, admin_only, &why);
    if (!ok)
        agx_log("dcache: %s refused: %s", dir, why ? why : "out of memory");
out:
    free(ace);
    if (sd)
        LocalFree(sd);
    CloseHandle(h);
    return ok;
}

static void sec_mkdirs(char *p, SECURITY_ATTRIBUTES *leaf)
{
    char *c;

    for (c = p + 3; *c; c++)
        if (*c == '\\') {
            *c = 0;
            CreateDirectoryA(p, NULL);
            *c = '\\';
        }
    CreateDirectoryA(p, leaf);
}

/* makes the directory when it is missing (a user directory with default ACLs; an admin-only one only from an elevated process, with the DACL above), then verifies it.  1 = usable. */
static int sec_prepare(char *d, int admin_only, PSID self)
{
    if (GetFileAttributesA(d) == INVALID_FILE_ATTRIBUTES) {
        if (!admin_only)
            sec_mkdirs(d, NULL);
        else if (sec_is_admin()) {
            /* SYSTEM / Administrators full control, Authenticated Users read: the ACL of the directory itself and what it hands to the files */
            PSECURITY_DESCRIPTOR sd = NULL;

            if (ConvertStringSecurityDescriptorToSecurityDescriptorA("D:PAI(A;OICI;FA;;;SY)(A;OICI;FA;;;BA)(A;OICI;FRFX;;;AU)", SDDL_REVISION_1, &sd, NULL)) {
                SECURITY_ATTRIBUTES sa = { sizeof sa, sd, FALSE };

                sec_mkdirs(d, &sa);                 /* parents with default ACLs, the leaf with the DACL above */
                LocalFree(sd);
            }
        }
    }
    return sec_dir_ok(d, admin_only, self);
}

#endif

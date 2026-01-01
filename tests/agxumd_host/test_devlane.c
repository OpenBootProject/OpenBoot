// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* agxumd_devlane.h: the dev lane's forward decision (DEVLANE.md).  The lane loads a dev UMD build in a process, so every refusal case is pinned. */
#include <string.h>
#include "agx_test.h"
#include "agxumd_devlane.h"

static const char LIST[] = "d3d11tests.exe\0wine_*\0dwm.exe\0\0";   /* a list that wrongly names dwm.exe: the deny list wins */
static const char DEV[] = "C:\\agx\\dev\\r1\\agxumd.dll";

static agx_devlane_in base(const char *exe)
{
    agx_devlane_in in;

    memset(&in, 0, sizeof in);
    in.dev_path = DEV;
    in.allow_multisz = LIST;
    in.exe_name = exe;
    in.session_id = 1;
    in.run_reg = "r42";
    in.run_env = "r42";
    return in;
}

TEST(devlane_forwards_an_allow_listed_test_exe)
{
    agx_devlane_in in = base("d3d11tests.exe");

    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_FORWARD);
    in.exe_name = "D3D11TESTS.EXE";                       /* case-insensitive */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_FORWARD);
    in.exe_name = "wine_blend_test.exe";                   /* "prefix*" entry */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_FORWARD);
    in.session_id = 2;
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_FORWARD);
}

TEST(devlane_value_absent_or_empty_changes_nothing)
{
    agx_devlane_in in = base("d3d11tests.exe");

    in.dev_path = NULL;
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_VALUE);
    in.dev_path = "";
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_VALUE);
}

TEST(devlane_never_forwards_dwm_or_system_processes_even_when_listed)
{
    static const char *const bad[] = { "dwm.exe", "DWM.exe", "dwm2.exe", "svchost.exe", "csrss.exe", "winlogon.exe", "services.exe", "explorer.exe", "LogonUI.exe", "lsass.exe", "sihost.exe" };
    size_t i;
    agx_devlane_in in = base("dwm.exe");

    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_DENIED_EXE);   /* LIST names dwm.exe */
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        in = base(bad[i]);
        in.allow_multisz = "*\0\0";                       /* even a catch-all entry */
        CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_DENIED_EXE);
    }
    in = base(NULL);
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_DENIED_EXE);   /* unknown image name */
}

TEST(devlane_never_forwards_in_session_0_or_unknown_session)
{
    agx_devlane_in in = base("d3d11tests.exe");

    in.session_id = 0;
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_SESSION0);
    in.session_id = -1;
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_SESSION0);
}

TEST(devlane_needs_the_allow_list_and_the_exe_on_it)
{
    agx_devlane_in in = base("d3d11tests.exe");

    in.allow_multisz = NULL;                              /* absent list = every process for the adapter gate, never for the lane */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_ALLOWLIST);
    in = base("notepad.exe");
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NOT_LISTED);
    in = base("d3d11tests2.exe");                          /* exact entry, not a prefix */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NOT_LISTED);
    in = base("wine");                                     /* shorter than the prefix */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NOT_LISTED);
    in.allow_multisz = "\0";                               /* empty list */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NOT_LISTED);
}

TEST(devlane_does_not_forward_twice)
{
    agx_devlane_in in = base("d3d11tests.exe");

    in.is_dev_dll = 1;                                     /* the dev DLL itself reads the same registry value */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_TWICE);
    in.is_dev_dll = 0;
    in.forward_marker = 1;                                 /* a forward is under way in this process */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_TWICE);
}

TEST(devlane_wants_an_absolute_path)
{
    static const char *const ok[] = { "C:\\a.dll", "c:/a.dll", "\\\\host\\share\\a.dll" };
    static const char *const bad[] = { "agxumd.dll", "..\\agxumd.dll", "C:agxumd.dll", "C:\\", "\\\\", "\\rooted.dll", "%TEMP%\\a.dll" };
    size_t i;
    agx_devlane_in in = base("d3d11tests.exe");

    for (i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        in.dev_path = ok[i];
        CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_FORWARD);
    }
    for (i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        in.dev_path = bad[i];
        CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_BAD_PATH);
    }
}

TEST(devlane_needs_the_per_process_run_opt_in)
{
    agx_devlane_in in = base("d3d11tests.exe");

    in.run_env = NULL;                                     /* another run: no env */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_OPTIN);
    in.run_env = "r41";                                    /* a stale run id */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_OPTIN);
    in.run_env = "r42"; in.run_reg = NULL;                 /* hwtry has not written DevUmdRun */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_OPTIN);
    in.run_reg = ""; in.run_env = "";
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_NO_OPTIN);
    in = base("dwm.exe");                                  /* a matching opt-in does not override the deny list */
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_DENIED_EXE);
    in = base("d3d11tests.exe"); in.session_id = 0;
    CHECK_EQ(agx_devlane_decide(&in), AGX_DEVLANE_SESSION0);
}

/* DEVLANEFIX: a process that opens the adapter twice (d3d11_test.exe: a probe device, then the test's own) is forwarded both times, because the marker lives only while the forwarded call is under way */
TEST(devlane_every_open_of_a_process_forwards)
{
    agx_devlane_in in = base("d3d11tests.exe");
    int marker = 0, open, forwarded = 0;

    for (open = 0; open < 3; open++) {
        in.forward_marker = marker;
        if (agx_devlane_decide(&in) != AGX_DEVLANE_FORWARD)
            break;
        forwarded++;
        marker = agx_devlane_marker_during_call();
        {   /* inside the call: the dev DLL (is_dev_dll) or a re-entry under the marker never forwards again */
            agx_devlane_in inner = in;

            inner.forward_marker = marker;
            CHECK_EQ(agx_devlane_decide(&inner), AGX_DEVLANE_TWICE);
            inner.forward_marker = 0; inner.is_dev_dll = 1;
            CHECK_EQ(agx_devlane_decide(&inner), AGX_DEVLANE_TWICE);
        }
        marker = agx_devlane_marker_after_call();
    }
    CHECK_EQ(forwarded, 3);
    CHECK_EQ(marker, 0);
}

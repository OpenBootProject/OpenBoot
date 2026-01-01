// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* ob_cmdline.h: the ob.* tokens of the boot command line. */
#include "dbg_test.h"
#include "ob_cmdline.h"

TEST(cmdline_get) {
    char v[16];
    CHECK(ob_cmdline_get("-v ob.fd=staged ob.target=removable", "ob.fd", v, sizeof v)); CHECK_STR(v, "staged");
    CHECK(ob_cmdline_get("-v ob.fd=staged ob.target=removable", "ob.target", v, sizeof v)); CHECK_STR(v, "removable");
    CHECK(!ob_cmdline_get("xob.fd=staged ob.fdx=1", "ob.fd", v, sizeof v));
    CHECK(!ob_cmdline_get("", "ob.fd", v, sizeof v));
    CHECK(!ob_cmdline_get("ob.fd=averyveryverylongvalue", "ob.fd", v, 8));       /* does not fit: absent, not truncated */
}

TEST(cmdline_any) {
    CHECK(ob_cmdline_any("-v ob.fd=staged"));
    CHECK(ob_cmdline_any("ob.boot=menu"));
    CHECK(!ob_cmdline_any("-v xob.fd=1"));
    CHECK(!ob_cmdline_any("-v ob"));
    CHECK(!ob_cmdline_any(""));
}

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* SECFIX1 F6: is a security descriptor "admin only"? Pure logic over a self-relative SECURITY_DESCRIPTOR blob (what ZwQuerySecurityObject returns for OWNER + DACL), no Windows headers, host-tested.
 * Same rule as SCACHESEC's agx_dcache_acl_ok (win/gpu/agxumd/agxumd_dcache.c) for the admin-only class: the owner is SYSTEM / Administrators / TrustedInstaller, the DACL is present, and no allow ACE
 * (inherit-only ones count too: they become the ACL of the files) gives a write-like right to any other principal than SYSTEM / Administrators / TrustedInstaller / CREATOR OWNER.
 * Anything it cannot parse (truncated blob, unknown ACE type, NULL DACL, absolute-form descriptor) is refused. */
#ifndef AGX_SDCHECK_H
#define AGX_SDCHECK_H
#include <stddef.h>
#include <stdint.h>

/* 1 = admin only; 0 = refused, *why (when not NULL) names the first reason (a string literal) */
int agx_sd_admin_only(const uint8_t *sd, size_t len, const char **why);

#endif

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
/* PCD value shim for host builds of the real edk2 secure-boot TUs
 * (AuthVariableLib, VariablePolicyLib): no AutoGen exists on the host, so
 * the boolean PCD expansions are pinned here. PcdRequireSelfSignedPk FALSE
 * keeps the setup-mode enrollment semantics of the firmware build;
 * PcdAllowVariablePolicyEnforcementDisable FALSE keeps the policy engine
 * un-disableable, as in the OpenBootPkg DSC (the default). */
#define _PCD_GET_MODE_BOOL_PcdRequireSelfSignedPk                    (FALSE)
#define _PCD_GET_MODE_BOOL_PcdAllowVariablePolicyEnforcementDisable  (FALSE)

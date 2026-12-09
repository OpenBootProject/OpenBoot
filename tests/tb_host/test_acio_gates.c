/* SPDX-License-Identifier: GPL-2.0-or-later */
/* SPDX-FileCopyrightText: 2026 Sasha Kot */
// TB_SOURCES: tb_acio_gates.c
/* Table tests for acio_gates. Expected gate ids are hand-read from the M5 ADT (acio0/1/2 clock-gates / power-gates) and the observed behaviour of the power-domain enable /
 * setARMIODevicePowerState, never produced by the code under test. */
#include <stdio.h>
#include "tb_acio_gates.h"
#include "tbcore_ops.h"

static int fails;
#define CHECK(c) do { if (!(c)) { printf("FAIL line %d: %s\n", __LINE__, #c); fails++; } } while (0)

struct node { const char *name; uint32_t cg[5]; unsigned npg; uint32_t cio, pcie, usb, auss; };

int main(void)
{
	/* clock-gates = 5 words (the fifth is CIOn_RECONFIG_V), power-gates = 4 words on all three nodes.
	 * Expected: d0 -> CIO (cg), d1 -> PCIE (cg), d2 -> USB (cg), d4 -> AUSS (cg). */
	static const struct node n[] = {
		{ "acio0", { 0x5f, 0x46, 0x5d, 0x5e, 0x259 }, 4, 0x46, 0x5d, 0x5e, 0x5f },
		{ "acio1", { 0x62, 0x48, 0x60, 0x61, 0x25a }, 4, 0x48, 0x60, 0x61, 0x62 },
		{ "acio2", { 0x77, 0x53, 0x75, 0x76, 0x25b }, 4, 0x53, 0x75, 0x76, 0x77 },
	};
	unsigned i;
	uint32_t id;
	for (i = 0; i < sizeof n / sizeof n[0]; i++) {
		const struct node *p = &n[i];
		id = 0; CHECK(acio_d_gate_id(p->cg, 5, p->npg, ACIO_D_CIO, &id) == TB_OK && id == p->cio);
		id = 0; CHECK(acio_d_gate_id(p->cg, 5, p->npg, ACIO_D_PCIE, &id) == TB_OK && id == p->pcie);
		id = 0; CHECK(acio_d_gate_id(p->cg, 5, p->npg, ACIO_D_USB, &id) == TB_OK && id == p->usb);
		id = 0; CHECK(acio_d_gate_id(p->cg, 5, p->npg, ACIO_D_AUSS, &id) == TB_OK && id == p->auss);
		/* domains: 0 PCIe, 2 USB, 3 AUSS reach the same gates; domain 1 reaches none */
		id = 0; CHECK(acio_domain_gate_id(p->cg, 5, p->npg, ACIO_DOM_PCIE, &id) == TB_OK && id == p->pcie);
		id = 0; CHECK(acio_domain_gate_id(p->cg, 5, p->npg, ACIO_DOM_USB, &id) == TB_OK && id == p->usb);
		id = 0; CHECK(acio_domain_gate_id(p->cg, 5, p->npg, ACIO_DOM_AUSS, &id) == TB_OK && id == p->auss);
		CHECK(acio_domain_gate_id(p->cg, 5, p->npg, ACIO_DOM_NOGATE, &id) == TB_ERR_INVAL);
		CHECK(acio_domain_gate_id(p->cg, 5, p->npg, 4, &id) == TB_ERR_INVAL);
	}
	/* no remap with 3 or fewer power-gates (index = d; d == 4 reaches the fifth clock gate) */
	CHECK(acio_d_to_clock_index(1, 3, 5) == 1);
	CHECK(acio_d_to_clock_index(4, 3, 5) == 4);
	CHECK(acio_d_to_clock_index(4, 3, 4) == -1);
	/* remap with 4: d 0..3 -> 1..4, d 4 -> 0 */
	CHECK(acio_d_to_clock_index(0, 4, 5) == 1);
	CHECK(acio_d_to_clock_index(3, 4, 5) == 4);
	CHECK(acio_d_to_clock_index(4, 4, 5) == 0);
	CHECK(acio_d_to_clock_index(3, 4, 4) == -1);
	CHECK(acio_d_gate_id(0, 5, 4, 1, &id) == TB_ERR_INVAL);
	if (fails) { printf("test_acio_gates: %d FAILED\n", fails); return 1; }
	printf("test_acio_gates: ok\n");
	return 0;
}

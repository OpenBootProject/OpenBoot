#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
# SPDX-FileCopyrightText: 2026 Sasha Kot
# vGIC M1: the pure model (vgic.o), the MMIO/abort decoder (el2_mmio.o), the EL2
# vGIC layer (el2_vgic.o) and the forwarder table (usbpt_irq.o) are linked into the default OpenBoot image — not gated
# behind an opt-in flag that nothing sets. Each object must appear as an
# unconditional entry of the OBJECTS list in openboot/Makefile.
set -u
root=$(cd "$(dirname "$0")/../.." && pwd)
mk=$root/openboot/Makefile
rc=0
for o in vgic.o el2_mmio.o el2_vgic.o usbpt_irq.o; do
    if ! grep -qE "(^|[[:space:]])${o%\.o}\.o(\$|[[:space:]]|\\\\)" "$mk"; then
        echo "check_vgic_link: $o is not an unconditional object in openboot/Makefile" >&2
        rc=1
    fi
done
if [ "$rc" -eq 0 ]; then
    echo "check_vgic_link: vgic.o, el2_mmio.o, el2_vgic.o and usbpt_irq.o are linked by default"
fi
exit "$rc"

// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; the captured store kernel (cap-store): out[0] = 0x12345678
ldimm r0, 0x12345678
stdev.8 [u0 + #0], r0
end

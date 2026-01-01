// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; the captured iota kernel (cap-iota): out[tid] = tid
rld r0, sr23
stdev.8 [u0 + r0], r0
end

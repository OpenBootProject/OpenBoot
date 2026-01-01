// SPDX-License-Identifier: GPL-2.0-or-later
// SPDX-FileCopyrightText: 2026 Sasha Kot
; the captured copy kernel (cap-copy): out[tid] = in[tid]; u0:u1 = in, u2:u3 = out
rld r1, sr23
lddev.14 r0, [u0 + r1]
stdev.10 [u2 + r1], r0
end

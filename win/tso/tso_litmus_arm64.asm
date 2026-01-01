; Exact ARM64 litmus instructions. All pointers are supplied by tso_litmus.c.
; MP loads return rY in bit 0 and rX in bit 1; SB returns its one load in bit 0.

    AREA |.text|, CODE, READONLY, ALIGN=4

    EXPORT tso_mp_store
tso_mp_store
    mov w8, #1
    str w8, [x0]
    str w8, [x1]
    mov x0, #0
    ret

    EXPORT tso_mp_load
tso_mp_load
    ldr w8, [x0]
    ldr w9, [x1]
    orr x0, x8, x9, lsl #1
    ret

    EXPORT tso_mp_ordered_load
tso_mp_ordered_load
    ldr w8, [x0]
    isb
    ldr w9, [x1]
    orr x0, x8, x9, lsl #1
    ret

    EXPORT tso_sb_relaxed
tso_sb_relaxed
    mov w9, #1
    str w9, [x0]
    ldr w0, [x1]
    ret

    EXPORT tso_sb_fenced
tso_sb_fenced
    mov w9, #1
    str w9, [x0]
    dmb ish
    ldr w0, [x1]
    ret

    EXPORT tso_sb_locked
tso_sb_locked
    mov w9, #1
    str w9, [x0]
    mov w10, #1
tso_sb_locked_rmw
    ldaxr w11, [x2]
    add w11, w11, w10
    stlxr w12, w11, [x2]
    cbnz w12, tso_sb_locked_rmw
    ldr w0, [x1]
    ret

    END

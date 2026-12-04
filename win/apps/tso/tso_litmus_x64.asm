; Exact x64 litmus instructions. All pointers are supplied by tso_litmus.c.
; MP loads return rY in bit 0 and rX in bit 1; SB returns its one load in bit 0.

option casemap:none
.code

align 16
tso_mp_store proc
    mov dword ptr [rcx], 1
    mov dword ptr [rdx], 1
    xor eax, eax
    ret
tso_mp_store endp

align 16
tso_mp_load proc
    mov eax, dword ptr [rcx]
    mov r8d, dword ptr [rdx]
    shl r8, 1
    or rax, r8
    ret
tso_mp_load endp

align 16
tso_mp_ordered_load proc
    mov eax, dword ptr [rcx]
    lfence
    mov r8d, dword ptr [rdx]
    shl r8, 1
    or rax, r8
    ret
tso_mp_ordered_load endp

align 16
tso_sb_relaxed proc
    mov dword ptr [rcx], 1
    mov eax, dword ptr [rdx]
    ret
tso_sb_relaxed endp

align 16
tso_sb_fenced proc
    mov dword ptr [rcx], 1
    mfence
    mov eax, dword ptr [rdx]
    ret
tso_sb_fenced endp

align 16
tso_sb_locked proc
    mov dword ptr [rcx], 1
    lock add dword ptr [r8], 1
    mov eax, dword ptr [rdx]
    ret
tso_sb_locked endp

end

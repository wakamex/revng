#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A function may read its result again before returning it: Warcraft III's
# integer square root, whose instructions `isqrt` copies, computes each
# estimate in eax and copies it to r8d, so the write of eax that reaches the
# return is read again along the way. The callee still produces eax, and the
# caller reading it after the call makes it the return value: `start` stores
# the square root, not the 5 it had put in eax before the call, directly or
# through a variable it also returns, as the entry point leaves it in eax.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: segment_{{[0-9]+}}.offset_0 = {{(function_0x[0-9a-f]+_Code_x86_64\(100ULL\)|var_[0-9]+)}};

    .intel_syntax noprefix
    .text
    .globl start
start:
    push r12
    sub rsp, 32
    mov eax, 5
    mov ecx, 100
    call isqrt
    mov r12d, eax
    mov dword ptr [rip + sink], r12d
    add rsp, 32
    pop r12
    ret
    .globl isqrt
isqrt:
    mov r10d, ecx
    cmp ecx, 0xff
    ja 3f
    mov eax, 0xaaaaaaab
    mul r10d
    mov r8d, edx
    shr r8d, 3
    inc r8d
    jmp 1f
3:
    cmp r10d, 0xffff
    ja 4f
    mov eax, 0x51eb851f
    mul r10d
    mov r8d, edx
    shr r8d, 6
    add r8d, 0x15
    jmp 1f
4:
    mov eax, 0x39acc69d
    mov r8d, r10d
    mul r10d
    sub r8d, edx
    shr r8d, 1
    add r8d, edx
    shr r8d, 0xe
    add r8d, 0x1bc
1:
    xor edx, edx
    mov eax, r10d
    div r8d
    mov r9d, eax
    mov eax, r8d
    sub eax, r9d
    cdq
    sub eax, edx
    sar eax, 1
    mov ecx, eax
    lea eax, [r9 + r8]
    cdq
    sub eax, edx
    sar eax, 1
    mov r8d, eax
    test ecx, ecx
    jne 1b
    ret
    .data
sink:
    .long 0

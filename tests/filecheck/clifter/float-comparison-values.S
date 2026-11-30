#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A value computed from the flags of a float comparison that takes two values
# is a select on the comparison of the floats that tells them apart: the carry
# flag of ucomisd a, b, set for less and unordered, shifted into the sign bit,
# as compilers convert a float to an unsigned 64-bit integer, is
# `b <= a ? 0 : 0x8000000000000000`. A value compared with itself is equal to
# it unless it is a NaN, so setnp after ucomisd a, a is `a == a`.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(struct
# CHECK-NEXT: argument_0->offset_16{{.*}} = argument_0->offset_8 <= argument_0->offset_0 ? 0UL : 0x8000000000000000UL;
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(struct
# CHECK-NEXT: argument_0->offset_24 = [[X:argument_0->offset_0[.a-z0-9_]*]] == [[X]];

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + data]
    call carry
    call nan
    mov eax, 60
    xor edi, edi
    syscall

carry:
    movsd xmm0, qword ptr [rdi]
    ucomisd xmm0, qword ptr [rdi + 8]
    setb al
    movzx eax, al
    shl rax, 63
    mov qword ptr [rdi + 16], rax
    ret

nan:
    movsd xmm0, qword ptr [rdi]
    ucomisd xmm0, xmm0
    setnp al
    mov byte ptr [rdi + 24], al
    ret

    .data
data:
    .zero 32

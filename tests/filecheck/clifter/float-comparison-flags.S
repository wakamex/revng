#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# x86's ucomisd and comiss set the flags from a comparison of two floats, and a
# conditional jump tests a mask of them. The C read
# `(generic8_t) lookup_comis_eflags(float64_compare_quiet(a, b) + 1) & 0x41`
# for `a > b`. Each such test is now the comparison of the floats it amounts
# to, exact for unordered operands: ja after ucomisd a, b is `b < a`, jae is
# `b <= a`, jp and jne together are `a == b`, and comiss b, a then ja is
# `a < b`.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: void function_0x4000d4_Code_x86_64(
# CHECK-NEXT: argument_0->offset_16 = argument_0->offset_8 < argument_0->offset_0 ?
# CHECK: void function_0x4000ef_Code_x86_64(
# CHECK-NEXT: argument_0->offset_20 = argument_0->offset_0.offset_8 <= argument_0->offset_0.offset_0 ?
# CHECK: void function_0x40010a_Code_x86_64(
# CHECK-NEXT: argument_0->offset_24 = argument_0->offset_0.offset_0.offset_0 == argument_0->offset_0.offset_0.offset_8 ?
# CHECK: void function_0x400127_Code_x86_64(
# CHECK-NEXT: argument_0->offset_28 = argument_0->offset_32 < argument_0->offset_36 ?

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + data]
    call gt
    call ge
    call eq
    call ltf
    mov eax, 60
    xor edi, edi
    syscall

# a > b: ucomisd a, b; ja
gt:
    movsd xmm0, qword ptr [rdi]
    ucomisd xmm0, qword ptr [rdi + 8]
    ja 1f
    mov dword ptr [rdi + 16], 1
    ret
1:  mov dword ptr [rdi + 16], 2
    ret

# a >= b: ucomisd a, b; jae
ge:
    movsd xmm0, qword ptr [rdi]
    ucomisd xmm0, qword ptr [rdi + 8]
    jae 1f
    mov dword ptr [rdi + 20], 1
    ret
1:  mov dword ptr [rdi + 20], 2
    ret

# a == b: ucomisd a, b; jp/jne
eq:
    movsd xmm0, qword ptr [rdi]
    ucomisd xmm0, qword ptr [rdi + 8]
    jp 1f
    jne 1f
    mov dword ptr [rdi + 24], 1
    ret
1:  mov dword ptr [rdi + 24], 2
    ret

# float a < b: comiss b, a; ja
ltf:
    movss xmm0, dword ptr [rdi + 32]
    movss xmm1, dword ptr [rdi + 36]
    comiss xmm1, xmm0
    ja 1f
    mov dword ptr [rdi + 28], 1
    ret
1:  mov dword ptr [rdi + 28], 2
    ret

    .data
data:
    .zero 40

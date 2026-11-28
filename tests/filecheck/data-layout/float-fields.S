#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# rev.ng lifts SSE arithmetic to soft-float operations such as float32_mul, so
# a struct field read only as a float operand used to get a generic32_t type,
# and every read of it went through bit_cast(float32_t, ...). A field that a
# load passes to, or a store takes from, a soft-float operation of its size is
# now a float32_t or float64_t, unless an access also feeds or comes from
# integer arithmetic or a comparison, as when code masks a float's exponent.
# A float field also gets no union with a pointer, which a field of pointer
# size whose value may be a pointer gets.
#
# `scale` reads two floats and a double from its argument and stores their
# products; `bits` masks the exponent of one float field, which stays an
# integer.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file --analyses=parse-binary,import-prototypes-from-db,detect-abi,detect-stack-size,analyze-data-layout,convert-functions-to-cabi %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: bit_cast
# CHECK: float32_t var_0 = argument_0->offset_0 * argument_0->offset_4;
# CHECK-NOT: bit_cast
# CHECK: argument_0->offset_16 * argument_0->offset_24;
# CHECK-NOT: bit_cast
# CHECK: argument_0->offset_40 & 0x7F800000U;
# CHECK-NOT: bit_cast

    .intel_syntax noprefix
    .text
    .globl start
start:
    lea rcx, [rip + data]
    call scale
    lea rcx, [rip + data]
    call bits
    ret

scale:
    movss xmm0, dword ptr [rcx]
    mulss xmm0, dword ptr [rcx + 4]
    movss dword ptr [rcx + 8], xmm0
    movsd xmm1, qword ptr [rcx + 16]
    mulsd xmm1, qword ptr [rcx + 24]
    movsd qword ptr [rcx + 32], xmm1
    ret

bits:
    mov eax, dword ptr [rcx + 40]
    and eax, 0x7f800000
    ret

    .data
data:
    .zero 48

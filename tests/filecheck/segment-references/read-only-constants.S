#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A constant the compiler keeps in read-only data, such as a float operand,
# was printed as a read of that data, for example
# `bit_cast(float64_t, *((generic64_t *) &segment_1 + 0x2ULL))`, and the value
# was visible only in the binary. A scalar read from a fixed place in a
# read-only segment is now the literal the binary holds there: `scale`
# multiplies by 0.9, by -2.5 and by infinity and adds 1000, all four read from
# .rodata. A float prints with the fewest digits that read back as the same
# value, and an infinity as INFINITY.
# A pointer-sized integer whose value is an address in a segment, such as
# `table`'s entry, stays a read, as it is more likely a relocated pointer.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: void function_0x4000c5_Code_x86_64(
# CHECK-NEXT: argument_0->offset_0 * 0.9;
# CHECK-NEXT: var_0 * -2.5;
# CHECK-NEXT: var_1 * INFINITY;
# CHECK: 1000U + argument_0->offset_16;
# CHECK-NEXT: = *((generic64_t *) &segment_0.rodata + 4UL);

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + data]
    call scale
    mov eax, 60
    xor edi, edi
    syscall

scale:
    movsd xmm0, qword ptr [rdi]
    mulsd xmm0, qword ptr [rip + ninety]
    mulsd xmm0, qword ptr [rip + minus]
    mulsd xmm0, qword ptr [rip + infinity]
    movsd qword ptr [rdi + 8], xmm0
    mov eax, dword ptr [rip + limit]
    add eax, dword ptr [rdi + 16]
    mov dword ptr [rdi + 20], eax
    mov rax, qword ptr [rip + table]
    mov qword ptr [rdi + 24], rax
    ret

    .section .rodata
    .p2align 3
ninety:
    .double 0.9
minus:
    .double -2.5
infinity:
    .quad 0x7ff0000000000000
limit:
    .long 1000
    .p2align 3
table:
    .quad scale

    .data
data:
    .zero 32

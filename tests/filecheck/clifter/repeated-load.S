#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `row_byte` reads one byte of a 344-byte row, at rows[index].field, and uses
# it twice. The address takes several instructions to compute, so the
# byte gets a variable of its own and the address is printed once.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-LABEL: function_0x{{[0-9a-f]+}}_Code_x86_64({{[a-z_0-9]+}} *argument_0, generic64_t argument_1) {
# CHECK: 344
# CHECK-NOT: 344
# CHECK: return

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + rows]
    mov rsi, 1
    call row_byte
    mov edi, eax
    mov eax, 60
    syscall

row_byte:
    imul rsi, rsi, 344
    movzx eax, byte ptr [rdi + rsi + 0x48]
    mov ecx, eax
    imul ecx, eax
    add ecx, eax
    shl eax, 3
    add eax, ecx
    ret

    .data
rows:
    .zero 688

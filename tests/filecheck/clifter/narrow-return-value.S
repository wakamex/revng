#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `is_five` sets the low byte of rax to whether its argument is 5 and leaves
# the rest of rax as the argument's, as compilers return a bool, and its only
# caller tests that byte alone. The return value is 8 bits wide, so the C
# keeps no merge of the flag into the argument's other bits.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: -0x100
# CHECK: {{u?int8_t|generic8_t|bool}} function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0) {
# CHECK-NOT: -0x100

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    mov rdi, 5
    call check
    mov edi, eax
    mov eax, 60
    syscall

check:
    call is_five
    test al, al
    je no
    mov eax, 1
    ret
no:
    xor eax, eax
    ret

is_five:
    mov rax, rdi
    cmp rdi, 5
    sete al
    ret

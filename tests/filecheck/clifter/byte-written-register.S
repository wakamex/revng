#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# setb writes only bl, so the lifted code keeps rbx's other bytes beside the
# flag, and rbx held a pointer before the loop: the C read
# `var = var & -0x100 | flag`, as if the flag were derived from the pointer.
# Only the low byte is ever read, so the upper bits are dropped (bdce) and the
# flag is stored as it is.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(
# CHECK-NOT: & -0x100
# CHECK: }

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + data]
    mov esi, 3
    lea rdx, [rip + marks]
    call fill
    mov eax, 60
    xor edi, edi
    syscall

fill:
    push rbx
    mov rbx, rdi
    xor ecx, ecx
1:  cmp rcx, rsi
    setb bl
    mov byte ptr [rdx + rcx], bl
    inc rcx
    cmp rcx, 8
    jne 1b
    pop rbx
    ret

    .data
data:
    .zero 8
marks:
    .zero 8

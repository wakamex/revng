#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A read through the address of a function, here of its first bytes, is not a
# read of a global variable: emit-read-only-constants leaves it a read instead
# of asserting on the cast to a global variable (shuf from Ubuntu 22.04
# crashed on this).
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(
# CHECK-NEXT: = *{{.*}}function_0x{{[0-9a-f]+}}_Code_x86_64

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + data]
    call peek
    mov eax, 60
    xor edi, edi
    syscall

peek:
    mov eax, dword ptr [rip + target]
    mov dword ptr [rdi], eax
    ret

target:
    ret

    .data
data:
    .zero 8

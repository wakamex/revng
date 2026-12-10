#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A helper that can raise a guest exception, as a division or an atomic can
# fault, counted every register the exception's delivery writes as written by
# the helper, though the delivery never returns to the next instruction. So a
# function dividing clobbered every callee-saved register for its callers: `f`
# lost rbp across its call to `d`, could not tell where its epilogue left the
# stack pointer, and it and `start` became noreturn.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK-NOT: _NORETURN
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(void) {
# CHECK-NEXT: function_0x{{[0-9a-f]+}}_Code_x86_64();
# CHECK-NEXT: }
# CHECK-NOT: _NORETURN

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    call f
    add rsp, 40
    ret

    .globl f
f:
    push rbp
    sub rsp, 0x30
    lea rbp, [rsp + 0x20]
    mov dword ptr [rbp], 7
    mov dword ptr [rbp + 4], 2
    mov rcx, rbp
    call d
    lea rsp, [rbp + 0x10]
    pop rbp
    ret

    .globl d
d:
    sub rsp, 0x28
    mov eax, dword ptr [rcx]
    xor edx, edx
    div dword ptr [rcx + 4]
    add rsp, 0x28
    ret

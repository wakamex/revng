#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# An indirect call's prototype is built at its call site before stack sizes
# are known, so it had register arguments only: `start`'s call through a
# vtable passed 4 of its 6 arguments, and the stores of the other two stayed
# as writes to the caller's frame. The call's stack arguments are now what
# the caller stores, before it, to consecutive slots past the home space and
# never reads: 5 and 6, while 77, read back after the call, is a local.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(void) {
# CHECK: *) {{.*}})(1ULL, 2ULL, 3ULL, 4ULL, 5ULL, 6ULL);

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 56
    lea rcx, [rip + object]
    mov rax, qword ptr [rcx]
    mov ecx, 1
    mov edx, 2
    mov r8d, 3
    mov r9d, 4
    mov qword ptr [rsp + 32], 5
    mov qword ptr [rsp + 40], 6
    mov qword ptr [rsp + 48], 77
    call qword ptr [rax + 8]
    add rax, qword ptr [rsp + 48]
    add rsp, 56
    ret

    .globl six
six:
    lea rax, [rcx + rdx]
    add rax, r8
    add rax, r9
    add rax, qword ptr [rsp + 40]
    add rax, qword ptr [rsp + 48]
    ret

    .data
    .p2align 3
object:
    .quad vtable
    .section .rdata,"dr"
    .p2align 3
vtable:
    .quad six
    .quad six

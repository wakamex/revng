#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# After a stack allocation sized at run time, as MSVC's _alloca does with
# `sub rsp, rcx`, the stack pointer's distance from the function's entry is
# not a constant, so a call's stack arguments cannot be placed in the caller's
# frame. They are read from where the caller left them, above the stack
# pointer at the call, instead of being left uninitialized behind a
# revng_abort: `start` stores 5 as `five`'s fifth argument, and the call
# passes it.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK-NOT: Ignoring stack arguments for this call site
# CHECK: [[ARG:var_[0-9]+]].member_0 = 5ULL
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(1ULL, 2ULL, 3ULL, 4ULL, [[ARG]])

    .intel_syntax noprefix
    .text
    .globl start
start:
    push rbp
    mov rbp, rsp
    sub rsp, 64
    and rcx, 0xff0
    sub rsp, rcx
    mov qword ptr [rsp + 32], 5
    mov ecx, 1
    mov edx, 2
    mov r8d, 3
    mov r9d, 4
    call five
    mov rsp, rbp
    pop rbp
    ret
    .globl five
five:
    lea rax, [rcx + 2 * rdx]
    lea rdx, [r8 + 2 * r8]
    add rax, rdx
    lea rax, [rax + 4 * r9]
    mov rdx, qword ptr [rsp + 40]
    lea rdx, [rdx + 4 * rdx]
    add rax, rdx
    ret

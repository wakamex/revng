#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# MSVC's Control Flow Guard makes an indirect call a call through
# `__guard_dispatch_icall_fptr`, a read-only pointer to `jmp rax`, with the
# real target in `rax`. A call reaching such a thunk is a call through the
# register it jumps through: `start` calls `target` with 7 and 5, and `apply`
# calls the function pointer it is given with its second argument, which is
# still in `rdx` too. Before, both looked like calls to a
# function taking nothing, and the arguments and the target were lost.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: (7ULL, 5ULL
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0, generic64_t argument_1) {
# CHECK-NEXT: (({{[a-z_0-9]+}} *) argument_0)(argument_1, argument_1);

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    mov ecx, 7
    mov edx, 5
    lea rax, [rip + target]
    call qword ptr [rip + guard_fptr]
    lea rcx, [rip + target]
    mov edx, 9
    call apply
    add rsp, 40
    ret
    .globl target
target:
    lea eax, [rcx + 2 * rdx]
    ret
    .globl apply
apply:
    sub rsp, 40
    mov rax, rcx
    mov rcx, rdx
    call qword ptr [rip + guard_fptr]
    add rsp, 40
    ret
    .globl dispatch
dispatch:
    jmp rax
    .section .rdata,"dr"
    .p2align 3
guard_fptr:
    .quad dispatch

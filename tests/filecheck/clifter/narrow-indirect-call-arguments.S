#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `caller` calls through the function pointer it receives, passing its third
# argument and, as the second, the flag 1 set with `mov dl, 1`, which keeps
# the other bits of rdx from caller's own second argument, as compilers pass a
# bool. The call has no callee to read the argument's width from, but setting
# only the low byte is what a compiler does for an argument of at most 8 bits,
# so the call-site prototype's second argument is 8 bits wide and the C passes
# 1 instead of `argument_1 & ~0xFFULL | 0x1ULL`.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: ~0xFF
# CHECK: *) argument_0)(argument_2, 1
# CHECK-NOT: ~0xFF

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    lea rcx, [rip + target]
    mov rdx, 7
    mov r8, 9
    call caller
    add rsp, 40
    ret

caller:
    sub rsp, 40
    mov rax, rcx
    mov rcx, r8
    mov dl, 1
    call rax
    add rsp, 40
    ret

target:
    movzx eax, dl
    add rax, rcx
    ret

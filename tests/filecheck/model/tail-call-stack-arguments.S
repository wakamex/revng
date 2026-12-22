#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# When a function overwrites one incoming stack argument and tail-calls a
# callee taking more stack arguments, DetectStackSize must propagate the
# callee's stack arguments size back into the caller's prototype, and
# SegregateStackAccesses must seed the call site's overlapping stack argument
# storage from the caller's incoming stack arguments so untouched arguments
# are forwarded instead of passed as undef.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:wrapper_tail /export:callee10 /export:wrapper_tail /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK-LABEL: wrapper_tail(
# CHECK-SAME: argument_9)
# CHECK-NOT: undef(
# CHECK: callee10(argument_0, argument_1, 3ULL, 4ULL, {{.*}}, argument_5, argument_6, argument_7, argument_8, argument_9)

    .intel_syntax noprefix
    .text

    .p2align 4
    .globl callee10
callee10:
    mov eax, ecx
    add eax, edx
    add eax, r8d
    add eax, r9d
    add eax, dword ptr [rsp + 0x28]
    add eax, dword ptr [rsp + 0x30]
    add eax, dword ptr [rsp + 0x38]
    add eax, dword ptr [rsp + 0x40]
    add eax, dword ptr [rsp + 0x48]
    add eax, dword ptr [rsp + 0x50]
    ret

    .p2align 4
helper:
    mov eax, ecx
    xor eax, 1
    ret

    .p2align 4
    .globl wrapper_tail
wrapper_tail:
    push rbx
    push rsi
    sub rsp, 0x38
    mov rbx, rcx
    mov rsi, rdx
    call helper
    mov dword ptr [rsp + 0x70], eax
    mov rcx, rbx
    mov rdx, rsi
    mov r8d, 3
    mov r9d, 4
    add rsp, 0x38
    pop rsi
    pop rbx
    jmp callee10

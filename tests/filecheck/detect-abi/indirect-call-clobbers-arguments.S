#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# An indirect call site registered during detect-abi must carry the default
# ABI's clobbered registers rather than an empty summary. Without clobbers on
# the indirect call, registers written before it that are also read by a
# subsequent call (here r8 and r9 read by callee4 without reloading) appeared
# preserved across the indirect call and were dropped from its prototype.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:caller /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: ((cabifunction_{{.*}} *) *(generic64_t *) ({{.+}} + 0x10LL))({{[^,]+}}, {{[^,]+}}, {{[^,]+}}, {{[^,]+}});

    .intel_syntax noprefix
    .text

    .p2align 4
callee4:
    mov eax, dword ptr [r8]
    add eax, dword ptr [r9]
    add eax, dword ptr [rcx]
    add eax, dword ptr [rdx]
    ret

    .p2align 4
    .globl caller
caller:
    push rbx
    push rsi
    push rdi
    push rbp
    sub rsp, 0x48
    mov rsi, rcx
    mov rdi, rdx
    mov rbx, qword ptr [rsi + 0x10]
    mov rbp, qword ptr [rsi + 0x18]
    mov ecx, dword ptr [rsi + 0x20]
    lea r8, [rsp + 0x30]
    mov r10, qword ptr [rbx]
    mov r9, rbp
    mov dword ptr [rsp + 0x30], ecx
    mov rdx, rdi
    mov rcx, rbx
    call qword ptr [r10 + 0x10]
    mov rdx, rbx
    mov rcx, rdi
    call callee4
    add rsp, 0x48
    pop rbp
    pop rdi
    pop rsi
    pop rbx
    ret

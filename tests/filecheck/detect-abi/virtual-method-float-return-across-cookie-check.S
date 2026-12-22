#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A virtual method with an MSVC /GS stack-cookie frame writes and reads rax in
# its prologue, computes a float result in xmm0 (never read again), and then
# calls __security_check_cookie. Because the cookie check clobbers both rax and
# xmm0 under the Microsoft x64 ABI and the method has no visible callers,
# DetectABI previously fell back to rax from LeftWrittenRegisters and discarded
# xmm0. When xmm0 has an unread write reaching exit while rax does not,
# DetectABI now returns xmm0 instead.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: float{{32|64}}_t function_0x{{[0-9a-f]+}}_Code_x86_64(
# CHECK: * segment_{{[0-9]+}}.offset_{{28|0x1C}}
# CHECK: return var_

    .intel_syntax noprefix
    .text

    .p2align 4
    .globl start
start:
    sub rsp, 40
    lea rcx, [rip + obj]
    mov rax, qword ptr [rcx]
    lea rdx, [rip + val]
    call qword ptr [rax]
    movss dword ptr [rip + sink], xmm0
    add rsp, 40
    ret

    .p2align 4
method_float:
    push rbx
    sub rsp, 0x30
    mov rax, qword ptr [rip + cookie]
    xor rax, rsp
    mov qword ptr [rsp + 0x28], rax
    mov ebx, dword ptr [rdx]
    movzx eax, bl
    mov ecx, dword ptr [rcx + 8]
    sub ecx, eax
    imul ecx, ecx
    movd xmm0, ecx
    cvtdq2ps xmm0, xmm0
    mulss xmm0, dword ptr [rip + scale]
    mov rcx, qword ptr [rsp + 0x28]
    xor rcx, rsp
    call check_cookie
    add rsp, 0x30
    pop rbx
    ret

    .p2align 4
check_cookie:
    cmp rcx, qword ptr [rip + cookie]
    jne .Lfail
    ret
.Lfail:
    mov ecx, 2
    int 0x29
    int3

    .data
    .p2align 3
obj: .quad vtable
vtable: .quad method_float
cookie: .quad 0x2b992ddfa232
val: .long 7
scale: .float 0.0039369473
sink: .long 0

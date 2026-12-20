#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# Under the Microsoft x64 ABI a function returns in rax or in xmm0, never in
# both. `flagged` leaves a copy in xmm0 and returns in rax, which three calls
# read; `leaky` seems to pass the leftover xmm0 on to `start`. One such caller
# does not make `flagged` return both.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: artificial_struct

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    lea rcx, [rip + data]
    call leaky
    movsd qword ptr [rip + result], xmm0
    lea rcx, [rip + data]
    call reader
    mov dword ptr [rip + data], eax
    add rsp, 40
    ret

    .p2align 4
leaky:
    sub rsp, 40
    call flagged
    add rsp, 40
    ret

    .p2align 4
reader:
    push rbx
    sub rsp, 32
    mov rbx, rcx
    call flagged
    mov dword ptr [rbx + 32], eax
    mov rcx, rbx
    call flagged
    mov dword ptr [rbx + 36], eax
    mov rcx, rbx
    call flagged
    add eax, 1
    add rsp, 32
    pop rbx
    ret

    .p2align 4
flagged:
    movsd xmm0, qword ptr [rcx]
    movsd qword ptr [rcx + 8], xmm0
    mov eax, dword ptr [rcx + 16]
    ret

    .data
data:
    .zero 64
result:
    .quad 0

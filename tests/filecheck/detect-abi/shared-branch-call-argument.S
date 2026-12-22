#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# When a compiler hoists an argument setup (mov rcx, rsi) above a branch whose
# two arms call a virtual method and a direct function taking rcx, the direct
# call's VirtualRead of rcx used to mark the hoisted write as consumed at the
# function sink, dropping rcx from the indirect call's prototype.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:test_vcall_rcx /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: ((cabifunction_{{.*}} *) {{.*}}->offset_272)({{.+}});

    .intel_syntax noprefix
    .text

    .globl helper_direct
helper_direct:
    mov eax, dword ptr [rcx + 0x10]
    add eax, dword ptr [rdx]
    ret

    .p2align 4
    .globl test_vcall_rcx
test_vcall_rcx:
    push rbx
    push rsi
    push rdi
    sub rsp, 0x20
    mov rdi, rcx
    mov rsi, qword ptr [rcx + 0x68]
    mov ecx, dword ptr [rdi + 0x38]
    shr ecx, 0xa
    test cl, 1
    mov rcx, rsi
    jne .Lelse
    and dword ptr [rsi + 0x1cc], 0xffffffdf
    mov rdx, qword ptr [rsi]
    call qword ptr [rdx + 0x110]
    jmp .Ldone
.Lelse:
    and dword ptr [rsi + 0x1cc], 0xfffff7ff
    lea rdx, [rip + global_val]
    call helper_direct
.Ldone:
    add rsp, 0x20
    pop rdi
    pop rsi
    pop rbx
    ret

    .data
global_val:
    .long 42

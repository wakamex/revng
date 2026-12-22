#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# Indirect tail-call thunks (`jmp qword ptr [rip + slot]`) do not read or write
# argument registers in their own instructions. When their indirect call site is
# reached with no prior call, they can consume untouched general purpose
# argument registers written by direct callers and forward those arguments to
# the indirect tail call, without pulling in unrelated registers (such as rdx in
# caller_b or r8 written before an earlier indirect call).
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:caller_a /export:caller_b /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: void [[ENTER:function_0x[0-9a-f]+_Code_x86_64]](generic64_t argument_0) {
# CHECK-NEXT: ((cabifunction_{{.*}} *) *(generic64_t *) &segment_2.offset_0)(argument_0);
# CHECK: void [[LEAVE:function_0x[0-9a-f]+_Code_x86_64]](generic64_t argument_0) {
# CHECK-NEXT: ((cabifunction_{{.*}} *) *(generic64_t *) &segment_2.offset_8)(argument_0);
# CHECK: generic64_t function_0x{{[0-9a-f]+}}_Code_x86_64({{.+}} *argument_0) {
# CHECK-NEXT: [[ENTER]]((generic64_t) argument_0);
# CHECK: [[LEAVE]]((generic64_t) argument_0);
# CHECK: generic64_t caller_b({{.+}} *argument_0, {{.+}} *argument_1) {
# CHECK: [[ENTER]]((generic64_t) ((generic8_t *) argument_0 + 0x490LL));
# CHECK: [[LEAVE]]((generic64_t) ((generic8_t *) argument_0 + 0x490LL));

    .intel_syntax noprefix

    .section .rdata,"dr"
    .p2align 3
slot_enter:
    .quad 0x123456789abc
slot_leave:
    .quad 0x123456789abd

    .text
    .p2align 4
thunk_enter:
    jmp qword ptr [rip + slot_enter]

    .p2align 4
thunk_leave:
    jmp qword ptr [rip + slot_leave]

    .p2align 4
    .globl caller_a
caller_a:
    push rbx
    sub rsp, 0x20
    mov rbx, rcx
    mov qword ptr [rsp + 0x30], rcx
    call thunk_enter
    mov eax, dword ptr [rbx + 0x18]
    dec eax
    mov dword ptr [rbx + 0x18], eax
    mov rcx, rbx
    call thunk_leave
    add rsp, 0x20
    pop rbx
    ret

    .p2align 4
    .globl caller_b
caller_b:
    push rbx
    push rdi
    sub rsp, 0x28
    mov rdi, rdx
    mov rbx, rcx
    mov qword ptr [rdx], 0
    add rcx, 0x490
    call thunk_enter
    mov r10, qword ptr [rbx]
    mov r8d, dword ptr [rbx + 0x20]
    mov rcx, rbx
    call qword ptr [r10 + 0x8]
    mov eax, dword ptr [rbx + 0x18]
    mov dword ptr [rdi], eax
    lea rcx, [rbx + 0x490]
    call thunk_leave
    add rsp, 0x28
    pop rdi
    pop rbx
    ret

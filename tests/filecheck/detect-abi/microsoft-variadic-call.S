#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# Under the Microsoft x64 ABI, a variadic function such as SStrPrintf or
# TIFFErrorExt spills trailing general-purpose argument registers into their
# home-space slots ([sp0 + 0x18], [sp0 + 0x20]) and takes the address of the
# first variadic home slot as va_list. DetectABI::findVariadicRegisters now
# recognizes this pattern so the variadic register (r9) is excluded from the
# callee's fixed prototype and added per call site, and DetectStackSize runs
# recordStoredStackArguments on direct calls with per-callsite prototypes
# (with the exclusive upper bound +1 so 8-byte stack arguments fit).
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:call_3args /export:call_3args /export:call_5args /export:win_varargs /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK-LABEL: generic64_t win_varargs(generic64_t argument_0, generic64_t argument_1, generic64_t argument_2) {
# CHECK-LABEL: call_5args(void) {
# CHECK: (11ULL, 22ULL, 33ULL, 44ULL, 55ULL);
# CHECK-LABEL: call_3args(void) {
# CHECK: win_varargs(11ULL, 22ULL, 33ULL);

    .intel_syntax noprefix
    .text

    .p2align 4
vfmt_impl:
    mov rax, qword ptr [r9]
    add rax, qword ptr [r9 + 8]
    add rax, rcx
    add rax, rdx
    add rax, r8
    ret

    .p2align 4
    .globl win_varargs
win_varargs:
    mov qword ptr [rsp + 0x18], r8
    mov qword ptr [rsp + 0x20], r9
    sub rsp, 0x28
    lea r9, [rsp + 0x48]
    call vfmt_impl
    add rsp, 0x28
    ret

    .p2align 4
    .globl call_5args
call_5args:
    sub rsp, 0x38
    mov qword ptr [rsp + 0x20], 55
    mov r9d, 44
    mov r8d, 33
    mov edx, 22
    mov ecx, 11
    call win_varargs
    add rsp, 0x38
    ret

    .p2align 4
    .globl call_3args
call_3args:
    sub rsp, 0x28
    mov r8d, 33
    mov edx, 22
    mov ecx, 11
    call win_varargs
    add rsp, 0x28
    ret

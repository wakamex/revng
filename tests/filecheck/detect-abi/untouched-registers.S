#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A function that calls nothing and never touches rax, rcx, rdx or r8 to r11
# leaves them as they were, but no caller relies on that, as the ABI lets a
# callee clobber them: `set_flag` gets a C prototype. The stack probe, which
# reads the frame size in rax and leaves it there, keeps its raw one, which
# detect-abi/stack-probe-preserves-registers.S tests.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: function_0x140001000_Code_x86_64(void) {
# CHECK: _ABI(Microsoft_x86_64)
# CHECK-NEXT: void function_0x140001010_Code_x86_64(void) {

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    call set_flag
    add rsp, 40
    ret

    .p2align 4
    .globl set_flag
set_flag:
    mov dword ptr [rip + flag], 1
    ret

    .data
flag:
    .long 0

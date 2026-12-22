#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A function that pushes a temporary value below the stack depth used at its
# call sites accesses offsets strictly deeper than every call site's frame
# depth. DetectStackSize used to ignore MaxStackSize whenever any call site
# existed, leaving the stack frame too small and emitting an out-of-bounds
# write `*(generic64_t *) ((generic8_t *) &stack - 8LL) = ...`. Ignoring dead
# stack-offset markers (such as deleted return-address undef stores) and
# widening the frame to MaxStackSize when it exceeds the deepest call site
# keeps the write inside `stack`.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:test_below_stack /export:test_below_stack /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK-LABEL: test_below_stack(
# CHECK-NOT: &stack -
# CHECK: stack.offset_0 =

    .intel_syntax noprefix
    .text

    .p2align 4
leaf_work:
    lea rax, [rcx + 7]
    ret

    .p2align 4
    .globl test_below_stack
test_below_stack:
    push rbx
    push rsi
    sub rsp, 0x48
    mov rbx, rcx
    mov qword ptr [rsp + 0x28], rdx
    call leaf_work
    push rax
    mov rsi, qword ptr [rsp]
    pop rdx
    add rax, qword ptr [rsp + 0x28]
    add rax, rsi
    add rsp, 0x48
    pop rsi
    pop rbx
    ret

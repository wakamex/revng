#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# MSVC dispatches a switch through two tables: a byte index loaded from one,
# then the target's offset from the image base loaded from another, indexed by
# that byte. In a leaf function, which has no unwind information for the
# table reading fallback to use, the jump's targets took two loads to find and
# the analysis followed one, so the jump became a call through the computed
# address. A jump's target is now followed through two loads, a call's still
# through one: `classify` switches over its four targets, and calls nothing.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(generic8_t argument_0) {
# CHECK-NOT: cabifunction
# CHECK: switch
# CHECK-NOT: cabifunction
# CHECK: return

    .intel_syntax noprefix
    .text
    .globl start
    .seh_proc start
start:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    mov ecx, 57
    call classify
    mov dword ptr [rip + sink], eax
    add rsp, 40
    ret
    .seh_endproc
    .globl classify
classify:
    movzx eax, cl
    add eax, -57
    cmp eax, 5
    ja 9f
    lea rdx, [rip + __ImageBase]
    cdqe
    movzx eax, byte ptr [rdx + rax + index@IMGREL]
    mov ecx, dword ptr [rdx + rax*4 + targets@IMGREL]
    add rcx, rdx
    jmp rcx
1:
    mov eax, 5
    ret
2:
    mov eax, 6
    ret
3:
    mov eax, 8
    ret
9:
    mov eax, 1
    ret
    .p2align 2
targets:
    .long 1b@IMGREL
    .long 2b@IMGREL
    .long 3b@IMGREL
    .long 9b@IMGREL
index:
    .byte 0, 1, 2, 3, 1, 0
    .data
sink:
    .long 0

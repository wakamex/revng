#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `fill` is a leaf, as MSVC's memset is: it has no unwind entry, so it lies in
# a gap between the functions `.pdata` describes. Its switch reads a table of
# offsets from the image base, and `before`, a chunk ahead of it, jumps into
# the table lookup with a size it has not bounded, so value analysis gives the
# jump no destinations. The table is read from the dispatch instructions, with
# the gap standing in for the function's range: its four entries lead into
# `fill`, and the jump is a switch, not a call through a pointer.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: rawfunction_{{[0-9]+}} *)
# CHECK: switch (
# CHECK-NOT: rawfunction_{{[0-9]+}} *)

    .intel_syntax noprefix
    .text
    .globl start
    .seh_proc start
start:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    lea rcx, [rsp + 16]
    mov edx, 7
    mov r8d, 3
    call fill
    call after
    add rsp, 40
    ret
    .seh_endproc

before:
    test r8, r8
    jnz lookup
    mov rax, rcx
    ret

fill:
    movzx edx, dl
    cmp r8, 3
    ja big
lookup:
    lea r9, [rip + __ImageBase]
    mov eax, dword ptr [r9 + r8*4 + table@IMGREL]
    add r9, rax
    mov rax, rcx
    jmp r9
case0:
    ret
case1:
    mov byte ptr [rcx], dl
    ret
case2:
    mov word ptr [rcx], dx
    ret
case3:
    mov word ptr [rcx], dx
    mov byte ptr [rcx + 2], dl
    ret
big:
    test byte ptr [rip + fill_features], 2
    jnz before
    mov rax, rcx
    ret

    .globl after
    .seh_proc after
after:
    sub rsp, 40
    .seh_stackalloc 40
    .seh_endprologue
    xor eax, eax
    add rsp, 40
    ret
    .seh_endproc

    .data
fill_features:
    .long 2

    .section .rdata,"dr"
    .p2align 2
table:
    .long case0@IMGREL
    .long case1@IMGREL
    .long case2@IMGREL
    .long case3@IMGREL

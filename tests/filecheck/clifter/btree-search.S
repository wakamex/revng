#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A search in a Rust BTreeMap with 64-bit keys, as hl-node's
# hip3_asset_at_open_interest_cap compiles it: in each node from the root down,
# scan the keys, counted at 0x62, from 8, until one is not less than the key;
# an equal one is found, else go down the edge before it, from 0x68, or stop
# at a leaf. It is one call to btree_search_u64, and no loop is left.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# The found branch reads the key's address from the node and index the call
# returns, which it names found, node, height and index.
#
# CHECK-LABEL: function_0x{{[0-9a-f]+}}_Code_x86_64(struct_{{[0-9]+}} *argument_0, generic64_t argument_1) {
# CHECK-NOT: while
# CHECK: [[R:var_[0-9]+]] = btree_search_u64({{.*}}, argument_1, 98UL, 8UL, 104UL);
# CHECK-NEXT: if ([[R]].found)
# CHECK-NEXT: var_{{[0-9]+}} = ([[R]].index << 3UL) + [[R]].node + 8UL;
# CHECK-NOT: while
# CHECK: return

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    lea rdi, [rip + map]
    mov rsi, 5
    call find
    mov edi, eax
    mov eax, 60
    syscall

# The address of the key equal to rsi in the map at rdi, or 0
find:
    mov rax, qword ptr [rdi]
    test rax, rax
    je not_found
    mov rcx, qword ptr [rdi + 8]
node:
    movzx edi, word ptr [rax + 0x62]
    mov r8d, edi
    shl r8d, 3
    mov rdx, -1
scan:
    test r8, r8
    je at_end
    cmp rsi, qword ptr [rax + rdx * 8 + 0x10]
    seta r9b
    sbb r9b, 0
    inc rdx
    add r8, -8
    cmp r9b, 1
    je scan
    movzx edi, r9b
    test edi, edi
    jne descend
    jmp found
at_end:
    mov rdx, rdi
descend:
    sub rcx, 1
    jb not_found
    mov rax, qword ptr [rax + rdx * 8 + 0x68]
    jmp node
found:
    lea rax, [rax + rdx * 8 + 8]
    ret
not_found:
    xor eax, eax
    ret

    .data
map:
    .zero 16

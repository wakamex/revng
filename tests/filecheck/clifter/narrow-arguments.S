#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `caller` merges a flag into the low byte of rax, keeping its argument's
# other bits, as compilers set a bool, and passes the register twice: as the
# second argument of `pass`, which passes it on to `sink`, which never reads
# it, and as the only argument of `low_byte`, which reads its low byte. The
# unread trailing argument is dropped from `pass` and `sink`, and
# `low_byte`'s argument is 8 bits wide, so the C keeps no merge.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: -0x100
# CHECK-DAG: function_0x{{[0-9a-f]+}}_Code_x86_64({{u?int8_t|generic8_t}} argument_0) {
# CHECK-DAG: [[PASS:function_0x[0-9a-f]+_Code_x86_64]](argument_0);
# CHECK-DAG: {{[a-z0-9_]+}} [[PASS]](generic64_t argument_0) {
# CHECK-NOT: -0x100

    .intel_syntax noprefix
    .text
    .globl _start
_start:
    mov rdi, 3
    call caller
    mov edi, eax
    mov eax, 60
    syscall

caller:
    push rbx
    mov rax, rdi
    cmp rdi, 3
    sete al
    mov rbx, rax
    mov rsi, rax
    call pass
    mov rdi, rbx
    call low_byte
    pop rbx
    ret

pass:
    call sink
    ret

sink:
    lea rax, [rdi + 1]
    ret

low_byte:
    movzx eax, dil
    ret

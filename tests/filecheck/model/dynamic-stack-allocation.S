#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# MSVC's _alloca moves the stack pointer down by a multiple of 16 known only at
# run time, then addresses the new space from the moved stack pointer. Those
# addresses were the stack frame variable's minus the size, where nothing is
# allocated, so the recompiled function wrote into its callees' frames. The
# move is now a call to revng_alloca, which primitive-types.h defines over the
# compiler's alloca: `start` allocates its argument's size, rounded up, plus
# the 32 bytes of outgoing argument area and the 16 past them it addresses, and
# passes the buffer to `use`.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0) {
# CHECK-NOT: &amp;stack
# CHECK: [[BUFFER:var_[0-9]+]] = (generic8_t *) revng_alloca((argument_0 + 15ULL &amp; ~0xFULL) + 48ULL) + 0x20LL;
# CHECK: *[[BUFFER]] = 7;
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64([[BUFFER]]);

    .intel_syntax noprefix
    .text
    .globl start
start:
    push rbp
    mov rbp, rsp
    sub rsp, 48
    lea rax, [rcx + 15]
    and rax, -16
    sub rsp, rax
    lea rcx, [rsp + 32]
    mov byte ptr [rcx], 7
    call use
    mov rsp, rbp
    pop rbp
    ret

    .globl use
use:
    movzx eax, byte ptr [rcx]
    ret

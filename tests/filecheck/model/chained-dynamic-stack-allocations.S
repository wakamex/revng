#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# Each of `start`'s two allocations sized at run time calls MSVC's stack probe,
# here `probe`, with the size in rax, then moves the stack pointer down by it.
# The second allocation is made from the first's moved stack pointer, and was
# left addressed below it; the probe's prototype has no argument, so the C
# called it with whatever rax held. Both allocations are calls to revng_alloca,
# and the probe is not called.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0, generic64_t argument_1) {
# CHECK-NEXT: [[FIRST:var_[0-9]+]] = (generic8_t *) revng_alloca((argument_0 + 15ULL &amp; ~0xFULL) + 48ULL) + 0x20LL;
# CHECK-NEXT: *[[FIRST]] = 7;
# CHECK: [[SECOND:var_[0-9]+]] = (generic8_t *) revng_alloca((argument_1 + 15ULL &amp; ~0xFULL) + 48ULL) + 0x20LL;
# CHECK-NEXT: *[[SECOND]] = 9;
# CHECK-NEXT: return function_0x{{[0-9a-f]+}}_Code_x86_64([[FIRST]], [[SECOND]]);

    .intel_syntax noprefix
    .text
    .globl start
start:
    push rbp
    mov rbp, rsp
    sub rsp, 48
    lea rax, [rcx + 15]
    and rax, -16
    call probe
    sub rsp, rax
    lea rcx, [rsp + 32]
    mov byte ptr [rcx], 7
    lea rax, [rdx + 15]
    and rax, -16
    call probe
    sub rsp, rax
    lea rdx, [rsp + 32]
    mov byte ptr [rdx], 9
    call use
    mov rsp, rbp
    pop rbp
    ret

    .globl use
use:
    movzx eax, byte ptr [rcx]
    movzx edx, byte ptr [rdx]
    add eax, edx
    ret

    .globl probe
probe:
    push rcx
    push rax
    lea rcx, [rsp + 24]
    sub rcx, rax
    test byte ptr [rcx], 0
    pop rax
    pop rcx
    ret

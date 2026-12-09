#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# Microsoft's x64 ABI reserves 32 bytes above the return address, the home
# space, which the callee owns: MSVC spills arguments and keeps locals there,
# and passes their addresses to callees. Its accesses stayed relative to the
# entry stack pointer, past the end of the stack frame variable, where the
# recompiled function overwrote its own return address. The home space is a
# local of its own: `homeuser` spills its argument at +8, keeps a float at +16
# and passes the address of +24 to `sink`, all inside that local.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0) {
# CHECK-NEXT: opaque_type_32 [[HOME:var_[0-9]+]];
# CHECK-NOT: &amp;stack
# CHECK: *(generic32_t *) &amp;[[HOME]] = argument_0;
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64((generic32_t *) ((generic8_t *) &amp;[[HOME]] + 0x10LL));

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    mov ecx, 7
    call homeuser
    add rsp, 40
    ret
    .globl homeuser
homeuser:
    sub rsp, 40
    mov dword ptr [rsp + 48], ecx
    mov dword ptr [rsp + 56], 0x3f28f5c3
    lea rcx, [rsp + 64]
    call sink
    mov eax, dword ptr [rsp + 48]
    add eax, dword ptr [rsp + 56]
    add eax, dword ptr [rsp + 64]
    add rsp, 40
    ret
    .globl sink
sink:
    mov dword ptr [rcx], 3
    ret

#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A virtual method, reached only through its vtable, sets its result in eax
# and then calls MSVC's stack cookie check, which keeps rax, as MSVC's /GS
# frames do. Its callers are not in the binary, so its return value comes from
# what it writes on the way to its return, and under the Microsoft x64 ABI the
# call clobbered rax: the method returned nothing. A write of the first return
# register the method makes itself now counts, so `method` returns its result.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: generic{{[0-9]+}}_t function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0, generic64_t argument_1) {
# CHECK-NEXT: function_0x{{[0-9a-f]+}}_Code_x86_64(
# CHECK-NEXT: return {{.*}} ? {{.*}}7 : {{.*}}2;

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    lea rcx, [rip + object]
    mov rax, qword ptr [rcx]
    mov edx, 4
    call qword ptr [rax]
    mov dword ptr [rip + sink], eax
    add rsp, 40
    ret
    .globl method
method:
    sub rsp, 40
    mov eax, 2
    cmp edx, 3
    jle 1f
    mov eax, 7
1:
    mov rcx, qword ptr [rip + cookie]
    call check_cookie
    add rsp, 40
    ret
    .globl check_cookie
check_cookie:
    cmp rcx, qword ptr [rip + cookie]
    jne 2f
    ret
2:
    jmp report_failure
    int3
    .globl report_failure
report_failure:
    mov ecx, 2
    int 0x29
    int3
    .data
    .p2align 3
object:
    .quad vtable
vtable:
    .quad method
cookie:
    .quad 0x2b992ddfa232
sink:
    .long 0

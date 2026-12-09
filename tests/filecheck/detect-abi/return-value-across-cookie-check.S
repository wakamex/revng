#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# MSVC's stack cookie check keeps rax, and a function sets its result in al
# before calling it: `valid` returns 1 or 0 that way. Under the Microsoft x64
# ABI a call clobbers rax, which removed the write of al from what `valid`
# produces, so `valid` returned nothing and its caller stored nothing. A call
# no longer removes a write the function made itself. The cookie check, which
# reaches its failure report through a tail jump, keeps its argument and its
# body, and `compare_leaf`, which never writes al, still returns nothing.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: segment_{{[0-9]+}}.offset_{{[0-9]+}} = function_0x{{[0-9a-f]+}}_Code_x86_64(5ULL);
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0) {
# CHECK-NEXT: if (argument_0 == 3ULL)
# CHECK: function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0) {
# CHECK: return (generic32_t) argument_0 == 5U;
# CHECK: void function_0x{{[0-9a-f]+}}_Code_x86_64(generic64_t argument_0) {
# CHECK-NEXT: if ({{.*}} == argument_0)
# CHECK-NEXT: return;

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    lea rcx, [rip + cell]
    call load_leaf
    mov byte ptr [rip + out1], al
    mov ecx, 3
    call compare_leaf
    mov byte ptr [rip + out2], al
    mov ecx, 5
    call valid
    mov byte ptr [rip + out3], al
    add rsp, 40
    ret
    .globl load_leaf
load_leaf:
    mov eax, dword ptr [rcx]
    ret
    .globl compare_leaf
compare_leaf:
    cmp rcx, 3
    jne 1f
    inc qword ptr [rip + hits]
1:
    ret
    .globl valid
valid:
    sub rsp, 40
    mov rdx, qword ptr [rip + cookie]
    cmp ecx, 5
    jne 2f
    mov al, 1
    jmp 3f
2:
    xor al, al
3:
    mov rcx, rdx
    call check_cookie
    add rsp, 40
    ret
    .globl check_cookie
check_cookie:
    cmp rcx, qword ptr [rip + cookie]
    jne 4f
    ret
4:
    jmp report_failure
    int3
    .globl report_failure
report_failure:
    mov ecx, 2
    int 0x29
    int3
    .data
cookie:
    .quad 0x2b992ddfa232
cell:
    .long 7
hits:
    .quad 0
out1:
    .byte 0
out2:
    .byte 0
out3:
    .byte 0

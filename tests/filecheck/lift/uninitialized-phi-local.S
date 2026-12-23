#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# When a register is only written inside a conditional loop and then passed to
# a callee after the loop (such as a stack-cookie check whose cold failure path
# reads r9), the post-loop PHI has an undef incoming on the loop-skip path.
# Leaving the local uninitialized in C makes reading it undefined behavior,
# letting an optimizing C compiler delete the loop guard. ExitSSA
# zero-initializes any scalar alloca with an undef PHI incoming at its lifetime
# start so the generated C initializes the local to 0 instead of leaving it
# uninitialized or emitting a runtime `undef()` call.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:test_uninit_phi /export:test_uninit_phi /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK-LABEL: test_uninit_phi(
# CHECK-NOT: undef(
# CHECK: generic64_t var_0 = 0ULL;
# CHECK: generic64_t var_1 = 0ULL;

    .intel_syntax noprefix
    .text

    .p2align 4
    .globl check_cookie
check_cookie:
    cmp rcx, qword ptr [rip + cookie]
    jne .Lfail
    ret
.Lfail:
    mov qword ptr [rip + crash_r9], r9
    mov qword ptr [rip + crash_r8], r8
    mov qword ptr [rip + crash_rdx], rdx
    mov qword ptr [rip + crash_rcx], rcx
    int 0x29
    int3

    .p2align 4
    .globl work
work:
    xor r9d, r9d
    mov eax, ecx
    add eax, 1
    ret

    .p2align 4
    .globl test_uninit_phi
test_uninit_phi:
    push rbx
    push rsi
    sub rsp, 0x38
    mov rax, qword ptr [rip + cookie]
    xor rax, rsp
    mov qword ptr [rsp + 0x28], rax
    mov ebx, ecx
    call work
    xor esi, esi
    test ebx, ebx
    jle .Lskip
.Lloop:
    mov ecx, esi
    call work
    mov r9d, eax
    inc esi
    cmp esi, ebx
    jl .Lloop
.Lskip:
    mov rcx, qword ptr [rsp + 0x28]
    xor rcx, rsp
    mov rdx, 1
    mov r8, 2
    call check_cookie
    mov eax, esi
    add rsp, 0x38
    pop rsi
    pop rbx
    ret

    .data
cookie: .quad 0x2b992ddfa232
crash_rcx: .quad 0
crash_rdx: .quad 0
crash_r8: .quad 0
crash_r9: .quad 0

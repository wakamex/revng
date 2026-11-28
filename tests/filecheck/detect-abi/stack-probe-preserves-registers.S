#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# MSVC allocates a frame of more than a page through the stack probe, __chkstk:
# `mov eax, SIZE; call __chkstk; sub rsp, rax`. The probe takes the size in rax
# and leaves every register as it was. A function's first analysis has no CFG
# of its own to tell its returns from tail calls, so it clobbered at the
# probe's return what a tail call would, rax included, and the merge with
# later analyses kept those clobbers: after the call the stack pointer was
# unknown, `big_frame` and `start` were marked as never returning, and their
# C stopped at the call to the probe.
#
# A function that calls nothing is analyzed again knowing its returns, and
# what that finds replaces what it clobbers. A function found to return is no
# longer marked as never returning.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-NOT: _NORETURN
# CHECK: function_0x140001013_Code_x86_64(generic64_t argument_0) {
# CHECK: return
# CHECK-NOT: _NORETURN

    .intel_syntax noprefix
    .text
    .globl start
start:
    sub rsp, 40
    mov ecx, 3
    call big_frame
    add rsp, 40
    ret

    # A function with a 0x1080-byte frame, which MSVC allocates through the
    # stack probe: the probe takes the size in rax and leaves it there
    .globl big_frame
big_frame:
    push rbx
    mov eax, 0x1080
    call probe
    sub rsp, rax
    mov ebx, ecx
    mov dword ptr [rsp + 0x20], ecx
    lea eax, [rbx + rbx]
    add rsp, 0x1080
    pop rbx
    ret

    # The Microsoft stack probe, __chkstk, as Warcraft III 3.0.1 has it
    .globl probe
probe:
    sub rsp, 0x10
    mov qword ptr [rsp], r10
    mov qword ptr [rsp + 8], r11
    xor r11, r11
    lea r10, [rsp + 0x18]
    sub r10, rax
    cmovb r10, r11
    mov r11, qword ptr gs:[0x10]
    cmp r10, r11
    jae 2f
    and r10w, 0xf000
1:
    lea r11, [r11 - 0x1000]
    mov byte ptr [r11], 0
    cmp r10, r11
    jne 1b
2:
    mov r10, qword ptr [rsp]
    mov r11, qword ptr [rsp + 8]
    add rsp, 0x10
    ret

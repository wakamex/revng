#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# The caller passes f a pointer to 16 bytes of its frame, just above where a
# call's stack arguments go. Detect-abi gives f a 512-bit vector argument and
# a vector return value, which the C prototype passes on the stack and returns
# through that pointer as a 128-byte struct, so the struct overlaps the
# argument. The call is left without redirecting the returned struct instead
# of aborting.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -nostdlib -static -Wl,--build-id=none %s -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: generic512_t argument_1) {

        .text
        .globl _start
_start:
        sub $0x100, %rsp
        lea 0x10(%rsp), %rdi
        call f
        add $0x100, %rsp
        mov $60, %eax
        syscall

f:
        vmovdqa mask(%rip), %ymm3
        vpcmpeqb (%rdi), %ymm3, %ymm0
        vpmovmskb %ymm0, %eax
        ret

        .data
        .balign 32
mask:
        .fill 32, 1, 10

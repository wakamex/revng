#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# Two unnamed single-block wrappers jump to the same named void function
# `shared_target`. DetectABI::propagatePrototypes copies the target's prototype
# and name onto both wrappers and deduplicates colliding names once after the
# loop so the resulting model verifies with three distinct names.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -c %s -o %t.o
# RUN: ld.lld -pie -e entry --build-id=none %t.o -o %t
# RUN: rm -rf %t.p && mkdir -p %t.p
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' init --no-initial-auto-analysis %t
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze parse-binary -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze detect-abi -o /dev/null
# RUN: grep -E '^    Name: shared_target' %t.p/revng.yml | sort | FileCheck %s
#
# CHECK: Name: shared_target
# CHECK-NEXT: Name: shared_target_2
# CHECK-NEXT: Name: shared_target_3

    .text
    .globl shared_target
    .type shared_target, @function
shared_target:
    nop
    ret

    .p2align 4
.Lwrap_a:
    jmp shared_target

    .p2align 4
.Lwrap_b:
    jmp shared_target

    .globl entry
    .type entry, @function
entry:
    sub $8, %rsp
    call .Lwrap_a
    call .Lwrap_b
    add $8, %rsp
    ret

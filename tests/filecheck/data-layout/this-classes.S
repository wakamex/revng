#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# The methods of a C++ class each see only the fields they use, so each gets
# its own type for `this`, or a generic integer when it only passes `this`
# on, and calls between them need casts. -dla-this-classes names, for each
# function, the class its first argument points to, and data layout analysis
# gives the first arguments of a class's functions one type, a struct named
# after the class.
#
# `get_a` reads field 0 and `set_b` writes field 8 of the same object; with
# the class file both take a pointer to one struct that has both fields,
# while `other` keeps its own type.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /out:%t %t.obj
# RUN: printf '0x140001030 Widget\n0x140001040 Widget\n' > %t.classes
# RUN: env REVNG_OPTIONS=-dla-this-classes=%t.classes %root/bin/revng quick artifact emit-c-as-single-file --analyses=parse-binary,import-prototypes-from-db,detect-abi,detect-stack-size,analyze-data-layout,convert-functions-to-cabi %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK: function_0x140001030_Code_x86_64(Widget *argument_0)
# CHECK: function_0x140001040_Code_x86_64(Widget *argument_0, generic64_t argument_1)
# CHECK: function_0x140001050_Code_x86_64(
# CHECK-NOT: Widget

    .intel_syntax noprefix
    .text
    .globl start
start:
    lea rcx, [rip + one]
    call get_a
    lea rcx, [rip + one]
    mov rdx, rax
    call set_b
    lea rcx, [rip + two]
    call other
    ret

    .p2align 4
get_a:
    mov rax, qword ptr [rcx]
    ret

    .p2align 4
set_b:
    mov qword ptr [rcx + 8], rdx
    ret

    .p2align 4
other:
    mov rax, qword ptr [rcx + 16]
    ret

    .data
one:
    .zero 32
two:
    .zero 32

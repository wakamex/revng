#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# A COFF symbol's value is an offset in its section, whose virtual address is
# relative to the image base. The symbols of .text, at 0x1000, landed 0x1000
# bytes early: here before .text, where they named nothing, and in a larger
# image, such as a MinGW zlib1.dll, inside other functions, splitting them.
# With the section's address `start` and `helper` are found and named.
#
# RUN: clang --target=x86_64-pc-windows-msvc -c %s -o %t.obj
# RUN: lld-link /entry:start /subsystem:console /nodefaultlib /debug:symtab /out:%t %t.obj
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.c.ptml
# RUN: sed 's/<[^>]*>//g' %t.c.ptml | FileCheck %s
#
# CHECK: start(void) {
# CHECK-NEXT: return helper(3ULL);
# CHECK: helper(generic64_t argument_0) {

    .intel_syntax noprefix
    .text
    .globl start
    .def start; .scl 2; .type 32; .endef
start:
    sub rsp, 40
    mov ecx, 3
    call helper
    add rsp, 40
    ret
    .globl helper
    .def helper; .scl 2; .type 32; .endef
helper:
    lea eax, [rcx + 1]
    ret

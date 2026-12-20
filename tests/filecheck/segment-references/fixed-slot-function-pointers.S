#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# The loader fills the slots of the global offset table, and RELRO keeps the
# program from changing them, so the value of one is the address of the function
# it holds. `freeall` and `clear_all` keep that value in a register over a loop
# and call it there, and `pick` takes it when another pointer is null: the C
# names the function instead of reading the slot. `maybe` is a weak import,
# which the program compares with null because the loader may not find it: its
# slot stays a read there.
#
# RUN: rm -rf %t.d && mkdir -p %t.d
# RUN: printf '.text\n.globl imported\n.type imported,@function\nimported: ret\n.globl maybe\n.type maybe,@function\nmaybe: ret\n' > %t.d/dep.s
# RUN: clang --target=x86_64-unknown-linux-gnu -c %t.d/dep.s -o %t.d/dep.o
# RUN: ld.lld -shared -soname libdep.so %t.d/dep.o -o %t.d/libdep.so
# RUN: clang --target=x86_64-unknown-linux-gnu -c -fPIC %s -o %t.o
# RUN: ld.lld -shared -s --build-id=none --no-relax --eh-frame-hdr -z relro %t.o -L%t.d -ldep -rpath %t.d -o %t
# RUN: %root/bin/revng quick artifact emit-c-as-single-file %t -o %t.ptml
# RUN: %root/bin/revng ptml --plain %t.ptml | FileCheck %s
#
# CHECK-LABEL: freeall(
# CHECK-NOT: got
# CHECK: [[RELEASE:function_0x[0-9a-f]+_Code_x86_64]])((generic64_t)
# CHECK-LABEL: pick(
# CHECK-NOT: got
# CHECK: = [[RELEASE]];
# CHECK-LABEL: clear_all(
# CHECK-NOT: got
# CHECK: imported(
# CHECK-LABEL: start_up(
# CHECK: if ({{.*}}got{{.*}}) {
# CHECK: maybe(

.text
.globl freeall
.type freeall, @function
freeall:
  .cfi_startproc
  push %rbp
  .cfi_def_cfa_offset 16
  push %r13
  .cfi_def_cfa_offset 24
  push %rbx
  .cfi_def_cfa_offset 32
  .cfi_offset %rbx, -32
  .cfi_offset %r13, -24
  .cfi_offset %rbp, -16
  mov %rdi, %rbx
  mov release@GOTPCREL(%rip), %r13
1:
  mov 776(%rbx), %rbp
  mov %rbx, %rdi
  mov $800, %esi
  xor %edx, %edx
  call *%r13
  mov %rbp, %rbx
  test %rbp, %rbp
  jne 1b
  xor %eax, %eax
  pop %rbx
  .cfi_def_cfa_offset 24
  pop %r13
  .cfi_def_cfa_offset 16
  pop %rbp
  .cfi_def_cfa_offset 8
  ret
  .cfi_endproc
.size freeall, .-freeall
.globl pick
.type pick, @function
pick:
  .cfi_startproc
  mov table(%rip), %rax
  mov (%rax), %rcx
  test %rcx, %rcx
  jne 1f
  mov release@GOTPCREL(%rip), %rcx
1:
  mov 8(%rdi), %rsi
  mov (%rdi), %rdi
  jmp *%rcx
  .cfi_endproc
.size pick, .-pick
.globl clear_all
.type clear_all, @function
clear_all:
  .cfi_startproc
  push %rbx
  .cfi_def_cfa_offset 16
  push %r14
  .cfi_def_cfa_offset 24
  push %rax
  .cfi_def_cfa_offset 32
  .cfi_offset %r14, -24
  .cfi_offset %rbx, -16
  mov %rdi, %rbx
  mov imported@GOTPCREL(%rip), %r14
1:
  mov (%rbx), %rdi
  call *%r14
  mov 8(%rbx), %rbx
  test %rbx, %rbx
  jne 1b
  add $8, %rsp
  .cfi_def_cfa_offset 24
  pop %r14
  .cfi_def_cfa_offset 16
  pop %rbx
  .cfi_def_cfa_offset 8
  ret
  .cfi_endproc
.size clear_all, .-clear_all
.weak maybe
.globl start_up
.type start_up, @function
start_up:
  .cfi_startproc
  sub $8, %rsp
  .cfi_def_cfa_offset 16
  mov maybe@GOTPCREL(%rip), %rax
  test %rax, %rax
  je 1f
  call *%rax
1:
  add $8, %rsp
  .cfi_def_cfa_offset 8
  ret
  .cfi_endproc
.size start_up, .-start_up
.type release, @function
release:
  .cfi_startproc
  mov %rsi, (%rdi)
  ret
  .cfi_endproc
.size release, .-release
.data
table: .quad cell
cell: .quad 0

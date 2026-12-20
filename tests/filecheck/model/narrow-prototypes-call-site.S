#
# This file is distributed under the MIT License. See LICENSE.md for details.
#
# `low` reads only the low byte of its first argument, so narrow-prototypes
# makes it 8 bits wide. `indirect` calls through a pointer with the prototype
# `low` has, which the test gives it, and passes a whole pointer first: what
# `low` reads says nothing about the function that call reaches, so the call
# keeps a 64-bit argument. It was narrowed with `low` and passed the low byte
# of the pointer, which crashed the recompiled number formatting of Rust's
# core::fmt.
#
# RUN: clang --target=x86_64-unknown-linux-gnu -c -fPIC %s -o %t.o
# RUN: ld.lld -shared --build-id=none %t.o -o %t
# RUN: rm -rf %t.p && mkdir -p %t.p
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' init --no-initial-auto-analysis %t
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze parse-binary -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze detect-abi -o /dev/null
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze convert-functions-to-cabi -o /dev/null
# RUN: python3 %S/narrow-prototypes-call-site.py %t.p/revng.yml
# RUN: cd %t.p && %root/bin/revng project --storage-provider 'local://?inline' analyze narrow-prototypes -o /dev/null
# RUN: FileCheck %s < %t.p/revng.yml
#
# CHECK: Name: low
# CHECK-NEXT: Prototype:
# CHECK-NEXT: Kind: DefinedType
# CHECK-NEXT: Definition: "/TypeDefinitions/[[LOW:[0-9]+]]-CABIFunctionDefinition"
# CHECK: Name: indirect
# CHECK: CallSitePrototypes:
# CHECK-NOT: "/TypeDefinitions/[[LOW]]-CABIFunctionDefinition"
# CHECK: TypeDefinitions:
# CHECK: - ID: [[LOW]]
# CHECK: - Index: 0
# CHECK: Size: 1
# CHECK: - Index: 1

.text
.globl low
.type low, @function
low:
  .cfi_startproc
  movzbl %dil, %eax
  imul %rsi, %rax
  xor %rdx, %rax
  ret
  .cfi_endproc
.size low, .-low

.globl indirect
.type indirect, @function
indirect:
  .cfi_startproc
  push %rbx
  .cfi_def_cfa_offset 16
  .cfi_offset %rbx, -16
  mov %rdi, %rbx
  mov (%rbx), %rax
  mov 8(%rbx), %rsi
  mov 16(%rbx), %rdx
  mov 24(%rbx), %rdi
  call *%rax
  mov %rax, 32(%rbx)
  xor %eax, %eax
  pop %rbx
  .cfi_def_cfa_offset 8
  ret
  .cfi_endproc
.size indirect, .-indirect

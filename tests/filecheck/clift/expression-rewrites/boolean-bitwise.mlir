//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// Two booleans combined with `|` or `&`, `(int) a | (int) b`, become `(int)
// (a || b)` or `(int) (a && b)`: the value is the same 0 or 1, and the
// condition reads as one. Only when the right operand has no effect to skip:
// a read through a pointer stays behind `|`, since `||` would not read it.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!generic8_t = !clift.int<generic 1>
!generic64_t = !clift.int<generic 8>
!generic64_t$ptr = !clift.ptr<8 to !generic64_t>

!f = !clift.func<
  "/type-definition/1001-CABIFunctionDefinition" : !void(!generic64_t, !generic64_t$ptr)
>

module attributes {clift.module} {
  // CHECK-LABEL: @tag_or_null
  clift.func @tag_or_null<!f>(%arg0 : !generic64_t, %arg1 : !generic64_t$ptr) attributes {
    handle = "/function/0x40001001:Code_x86_64"
  } {
    clift.expr {
      %one = clift.imm 1 : !generic64_t
      %zero = clift.imm 0 : !generic64_t
      %zero2 = clift.imm 0 : !generic64_t
      %bit = clift.bitand %arg0, %one : !generic64_t
      %tagged = clift.ne %bit, %zero : !generic64_t
      %null = clift.eq %arg0, %zero2 : !generic64_t
      %a = clift.bext %tagged : !generic8_t
      %b = clift.bext %null : !generic8_t
      // CHECK: %[[OR:[0-9]+]] = clift.or
      // CHECK: clift.bext %[[OR]] : !generic8_t
      // CHECK-NOT: clift.bitor
      %r = clift.bitor %a, %b : !generic8_t
      clift.yield %r : !generic8_t
    }
  }

  // CHECK-LABEL: @read_behind
  clift.func @read_behind<!f>(%arg0 : !generic64_t, %arg1 : !generic64_t$ptr) attributes {
    handle = "/function/0x40001002:Code_x86_64"
  } {
    clift.expr {
      %zero = clift.imm 0 : !generic64_t
      %zero2 = clift.imm 0 : !generic64_t
      %null = clift.eq %arg0, %zero : !generic64_t
      %v = clift.indirection %arg1 : !generic64_t$ptr
      %set = clift.ne %v, %zero2 : !generic64_t
      %a = clift.bext %null : !generic8_t
      %b = clift.bext %set : !generic8_t
      // CHECK: clift.bitor
      // CHECK-NOT: clift.or
      %r = clift.bitor %a, %b : !generic8_t
      clift.yield %r : !generic8_t
    }
  }
}

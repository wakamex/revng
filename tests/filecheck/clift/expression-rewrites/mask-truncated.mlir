//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A truncation masked with a constant, `(generic8_t) x & 0x1`, becomes the
// truncation of the masked value, `(generic8_t) (x & 0x1)`: the mask keeps only
// bits the truncation keeps, so the two commute, and the truncation of a value
// that fits is then left implicit when the C is printed.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!generic8_t = !clift.int<generic 1>
!generic64_t = !clift.int<generic 8>

!f = !clift.func<
  "/type-definition/1001-CABIFunctionDefinition" : !void()
>

module attributes {clift.module} {
  // CHECK-LABEL: @low_bit
  clift.func @low_bit<!f>() attributes {
    handle = "/function/0x40001001:Code_x86_64"
  } {
    clift.expr {
      // CHECK: %[[X:[0-9]+]] = clift.undef : !generic64_t
      %0 = clift.undef : !generic64_t
      %1 = clift.truncate %0 : !generic64_t -> !generic8_t
      %2 = clift.imm 1 : !generic8_t
      // CHECK: %[[K:[0-9]+]] = clift.imm 1 : !generic64_t
      // CHECK: %[[A:[0-9]+]] = clift.bitand %[[X]], %[[K]] : !generic64_t
      // CHECK: clift.truncate %[[A]] : !generic64_t -> !generic8_t
      %3 = clift.bitand %1, %2 : !generic8_t
      clift.yield %3 : !generic8_t
    }
  }
}

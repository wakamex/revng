//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// RUN: %root/bin/revng clift-opt %s --c-legalization | FileCheck %s

// Promoting a narrow operation to int extends its operands by what the
// operation computes on them, not by their declared signedness: an arithmetic
// shift right or a signed division sign-extends, a logical shift right or an
// unsigned division zero-extends.

!void = !clift.void
!generic8_t = !clift.int<generic 1>
!int8_t = !clift.int<signed 1>
!uint8_t = !clift.int<unsigned 1>

!f = !clift.func<
  "/type-definition/1001-CABIFunctionDefinition" : !void()
>

module attributes {clift.module} {
  // CHECK-LABEL: @sar_generic
  clift.func @sar_generic<!f>() attributes {
    handle = "/function/0x40001001:Code_x86_64"
  } {
    clift.expr {
      // CHECK: %[[X:[0-9]+]] = clift.undef : !generic8_t
      %0 = clift.undef : !generic8_t
      %1 = clift.imm 7 : !generic8_t
      // CHECK: %[[S:[0-9]+]] = clift.bitcast %[[X]] : !generic8_t -> !int8_t
      // CHECK: %[[E:[0-9]+]] = clift.sext %[[S]] : !int8_t -> !int32_t
      // CHECK: clift.sar %[[E]]
      %2 = clift.sar %0, %1 : !generic8_t
      clift.yield %2 : !generic8_t
    }
  }

  // CHECK-LABEL: @shr_signed
  clift.func @shr_signed<!f>() attributes {
    handle = "/function/0x40001002:Code_x86_64"
  } {
    clift.expr {
      // CHECK: %[[X:[0-9]+]] = clift.undef : !int8_t
      %0 = clift.undef : !int8_t
      %1 = clift.imm 1 : !int8_t
      // CHECK: %[[U:[0-9]+]] = clift.bitcast %[[X]] : !int8_t -> !uint8_t
      // CHECK: clift.zext %[[U]] : !uint8_t -> !int32_t
      // CHECK-NOT: clift.sext
      %2 = clift.shr %0, %1 : !int8_t
      clift.yield %2 : !int8_t
    }
  }

  // CHECK-LABEL: @sdiv_unsigned
  clift.func @sdiv_unsigned<!f>() attributes {
    handle = "/function/0x40001003:Code_x86_64"
  } {
    clift.expr {
      // CHECK: %[[X:[0-9]+]] = clift.undef : !uint8_t
      %0 = clift.undef : !uint8_t
      %1 = clift.undef : !uint8_t
      // CHECK: %[[S:[0-9]+]] = clift.bitcast %[[X]] : !uint8_t -> !int8_t
      // CHECK: clift.sext %[[S]] : !int8_t -> !int32_t
      // CHECK-NOT: clift.zext
      %2 = clift.sdiv %0, %1 : !uint8_t
      clift.yield %2 : !uint8_t
    }
  }
}

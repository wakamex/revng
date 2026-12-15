//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// RUN: %root/bin/revng clift-opt %s --c-legalization --elide-implicit-casts | FileCheck %s

// Promotion computes a narrow operation in int and truncates the result back
// to the narrow type. The truncation changes no value when the result already
// fits in that type, as a mask, a boolean or a bitwise combination of narrow
// operands does: it becomes implicit and prints as nothing, here where the
// narrow result is widened into a 64-bit variable. A result that may not fit
// keeps its truncation, and so does a truncation from a type wider than int,
// without which the arithmetic using the value would not wrap at 32 bits.

!void = !clift.void
!generic8_t = !clift.int<generic 1>
!generic64_t = !clift.int<generic 8>
!int8_t = !clift.int<signed 1>
!int64_t = !clift.int<signed 8>
!generic32_t = !clift.int<generic 4>

!f = !clift.func<
  "/type-definition/1001-CABIFunctionDefinition" : !void(!generic8_t, !generic8_t, !generic64_t, !int8_t, !int64_t)
>

module attributes {clift.module} {
  // A byte masked with a constant fits in a byte
  // CHECK-LABEL: @mask
  clift.func @mask<!f>(%arg0 : !generic8_t, %arg1 : !generic8_t, %arg2 : !generic64_t, %arg3 : !int8_t, %arg4 : !int64_t) attributes {
    handle = "/function/0x40001001:Code_x86_64"
  } {
    clift.expr {
      %k = clift.imm 31 : !generic8_t
      %r = clift.bitand %arg0, %k : !generic8_t
      // CHECK: clift.bitand
      // CHECK-NOT: clift.truncate
      // CHECK: clift.implicit_cast {{.*}} : !int32_t -> !generic8_t
      %w = clift.zext %r : !generic8_t -> !generic64_t
      %a = clift.assign %arg2, %w : !generic64_t
      clift.yield %a : !generic64_t
    }
  }
  // The low bit of a truncated wider value fits in a byte: the truncation
  // after the mask goes, the one before it, which drops bits, stays
  // CHECK-LABEL: @low_bit
  clift.func @low_bit<!f>(%arg0 : !generic8_t, %arg1 : !generic8_t, %arg2 : !generic64_t, %arg3 : !int8_t, %arg4 : !int64_t) attributes {
    handle = "/function/0x40001002:Code_x86_64"
  } {
    clift.expr {
      %t = clift.truncate %arg2 : !generic64_t -> !generic8_t
      %k = clift.imm 1 : !generic8_t
      %r = clift.bitand %t, %k : !generic8_t
      // CHECK: clift.truncate {{.*}} : !generic64_t -> !generic8_t
      // CHECK: clift.bitand
      // CHECK: clift.implicit_cast {{.*}} : !int32_t -> !generic8_t
      %w = clift.zext %r : !generic8_t -> !generic64_t
      %a = clift.assign %arg2, %w : !generic64_t
      clift.yield %a : !generic64_t
    }
  }
  // Two bytes or'd together fit in a byte
  // CHECK-LABEL: @or_bytes
  clift.func @or_bytes<!f>(%arg0 : !generic8_t, %arg1 : !generic8_t, %arg2 : !generic64_t, %arg3 : !int8_t, %arg4 : !int64_t) attributes {
    handle = "/function/0x40001003:Code_x86_64"
  } {
    clift.expr {
      %r = clift.bitor %arg0, %arg1 : !generic8_t
      // CHECK: clift.bitor
      // CHECK: clift.implicit_cast {{.*}} : !int32_t -> !generic8_t
      %w = clift.zext %r : !generic8_t -> !generic64_t
      %a = clift.assign %arg2, %w : !generic64_t
      clift.yield %a : !generic64_t
    }
  }
  // A sum of two bytes may need nine bits: its truncation stays
  // CHECK-LABEL: @add_bytes
  clift.func @add_bytes<!f>(%arg0 : !generic8_t, %arg1 : !generic8_t, %arg2 : !generic64_t, %arg3 : !int8_t, %arg4 : !int64_t) attributes {
    handle = "/function/0x40001004:Code_x86_64"
  } {
    clift.expr {
      %r = clift.add %arg0, %arg1 : !generic8_t
      // CHECK: clift.add
      // CHECK: clift.truncate {{.*}} : !int32_t -> !generic8_t
      %w = clift.zext %r : !generic8_t -> !generic64_t
      %a = clift.assign %arg2, %w : !generic64_t
      clift.yield %a : !generic64_t
    }
  }
  // A signed byte masked with 0xFF may not fit in a signed byte: its
  // truncation stays
  // CHECK-LABEL: @signed_target
  clift.func @signed_target<!f>(%arg0 : !generic8_t, %arg1 : !generic8_t, %arg2 : !generic64_t, %arg3 : !int8_t, %arg4 : !int64_t) attributes {
    handle = "/function/0x40001005:Code_x86_64"
  } {
    clift.expr {
      %k = clift.imm 255 : !int8_t
      %r = clift.bitand %arg3, %k : !int8_t
      // CHECK: clift.bitand
      // CHECK: clift.truncate {{.*}} : !int32_t -> !int8_t
      %w = clift.sext %r : !int8_t -> !int64_t
      %a = clift.assign %arg4, %w : !int64_t
      clift.yield %a : !int64_t
    }
  }
  // A 64-bit value masked to 29 bits fits in 32, but multiplying it in 64
  // bits would not wrap as the 32-bit product does: the truncation stays
  // CHECK-LABEL: @wide_source
  clift.func @wide_source<!f>(%arg0 : !generic8_t, %arg1 : !generic8_t, %arg2 : !generic64_t, %arg3 : !int8_t, %arg4 : !int64_t) attributes {
    handle = "/function/0x40001006:Code_x86_64"
  } {
    clift.expr {
      %k = clift.imm 536870908 : !generic64_t
      %m = clift.bitand %arg2, %k : !generic64_t
      // CHECK: clift.truncate {{.*}} : !generic64_t -> !generic32_t
      %t = clift.truncate %m : !generic64_t -> !generic32_t
      %f = clift.imm 536870909 : !generic32_t
      %p = clift.mul %t, %f : !generic32_t
      %w = clift.zext %p : !generic32_t -> !generic64_t
      %a = clift.assign %arg2, %w : !generic64_t
      clift.yield %a : !generic64_t
    }
  }
}

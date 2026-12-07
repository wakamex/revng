//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// An enum value read as an integer to compare it with a constant is compared
// as the enum when the constant is one of its enumerators, so the comparison
// prints the enumerator's name: `(uint32_t) x == 852292` becomes
// `x == ORDER_CANCEL`. A constant that is no enumerator keeps the cast.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void

!uint32_t = !clift.int<unsigned 4>

!id = !clift.enum<"/type-definition/1-EnumDefinition" as "id" : !uint32_t { "" : 852292, "" : 852296 }>

!f = !clift.func<"/model-type/1001" : !void(!id)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !id) -> !void {
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[NAME:%[A-Za-z0-9]+]] = clift.imm 852292 : !id
      // CHECK: clift.eq %arg0, [[NAME]] : !id
      %0 = clift.bitcast %arg0 : !id -> !uint32_t
      %1 = clift.imm 852292 : !uint32_t
      %2 = clift.eq %0, %1 : !uint32_t
      clift.yield %2 : !clift.bool
    }
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[NAME:%[A-Za-z0-9]+]] = clift.imm 852296 : !id
      // CHECK: clift.ugt [[NAME]], %arg0 : !id
      %0 = clift.bitcast %arg0 : !id -> !uint32_t
      %1 = clift.imm 852296 : !uint32_t
      %2 = clift.ugt %1, %0 : !uint32_t
      clift.yield %2 : !clift.bool
    }
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: clift.bitcast %arg0 : !id -> !uint32_t
      // CHECK: clift.imm 124 : !uint32_t
      %0 = clift.bitcast %arg0 : !id -> !uint32_t
      %1 = clift.imm 124 : !uint32_t
      %2 = clift.ugt %0, %1 : !uint32_t
      clift.yield %2 : !clift.bool
    }
    // CHECK: }
  }
}

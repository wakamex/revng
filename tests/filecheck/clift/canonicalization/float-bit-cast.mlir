//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A bit cast of an integer constant to a float type is the float constant with
// those bits, negated when negative. A NaN stays a bit cast, as C cannot write
// it with its payload.

// RUN: %root/bin/revng clift-opt %s --canonicalize | FileCheck %s

!void = !clift.void
!uint64_t = !clift.int<unsigned 8>
!float64_t = !clift.float<8>
!f = !clift.func<"/model-type/1001" : !void(!float64_t)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !float64_t) -> !void {
    // CHECK: clift.fimm 0.0 : !float64_t
    clift.expr {
      %0 = clift.imm 0 : !uint64_t
      %1 = clift.bitcast %0 : !uint64_t -> !float64_t
      %2 = clift.assign %arg0, %1 : !float64_t
      clift.yield %2 : !float64_t
    }
    // CHECK: [[A:%[0-9]+]] = clift.fimm 2.5 : !float64_t
    // CHECK: clift.fneg [[A]] : !float64_t
    clift.expr {
      %0 = clift.imm -4610560118520545280 : !uint64_t
      %1 = clift.bitcast %0 : !uint64_t -> !float64_t
      %2 = clift.assign %arg0, %1 : !float64_t
      clift.yield %2 : !float64_t
    }
    // CHECK: clift.bitcast {{%[0-9]+}} : !uint64_t -> !float64_t
    clift.expr {
      %0 = clift.imm 9221120237041090560 : !uint64_t
      %1 = clift.bitcast %0 : !uint64_t -> !float64_t
      %2 = clift.assign %arg0, %1 : !float64_t
      clift.yield %2 : !float64_t
    }
  }
}

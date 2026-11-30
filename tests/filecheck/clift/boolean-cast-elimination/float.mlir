//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A float used as a condition is compared with a float zero, as `if (f)` means
// `f != 0.0` in C, true for a NaN too. The C backend expects no test to
// survive this pass, and asserted on a float one (libvorbis, liblua5.3 and
// libspeex crashed).

// RUN: %root/bin/revng clift-opt %s --eliminate-boolean-casts | FileCheck %s

!void = !clift.void
!float32_t = !clift.float<4>

!f = !clift.func<"/model-type/1001" : !void(!float32_t)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !float32_t) -> !void {
    // CHECK: clift.if {
    clift.if {
      // CHECK-NOT: clift.test
      // CHECK: [[ZERO:%[0-9]+]] = clift.fimm 0.0 : !float32_t
      // CHECK: clift.fne %arg0, [[ZERO]]
      %0 = clift.test %arg0 : !float32_t
      clift.yield %0 : !clift.bool
    } then {
    }
  }
}

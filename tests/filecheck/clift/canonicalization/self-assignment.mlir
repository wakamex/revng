//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// An assignment of a local variable or a parameter to itself does nothing, and
// is removed. An assignment of another value stays.

// RUN: %root/bin/revng clift-opt %s --canonicalize | FileCheck %s

!void = !clift.void
!int32_t = !clift.int<signed 4>
!f = !clift.func<"/model-type/1001" : !void(!int32_t)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !int32_t) -> !void {
    // CHECK: %0 = clift.local
    %0 = clift.local : !int32_t
    // CHECK-NOT: clift.assign %0, %0
    clift.expr {
      %1 = clift.assign %0, %0 : !int32_t
      clift.yield %1 : !int32_t
    }
    // CHECK-NOT: clift.assign %arg0, %arg0
    clift.expr {
      %1 = clift.assign %arg0, %arg0 : !int32_t
      clift.yield %1 : !int32_t
    }
    // CHECK: clift.assign %0, %arg0
    clift.expr {
      %1 = clift.assign %0, %arg0 : !int32_t
      clift.yield %1 : !int32_t
    }
  }
}

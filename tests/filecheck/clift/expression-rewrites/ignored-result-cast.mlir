//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A call's result that nothing reads needs no conversion, so the statement
// `(int32_t) f();` is `f();`. The conversion of any other value stays.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!int32_t = !clift.int<signed 4>
!uint32_t = !clift.int<unsigned 4>
!f = !clift.func<"/model-type/1001" : !uint32_t()>
!g = !clift.func<"/model-type/1002" : !void(!uint32_t)>

module attributes {clift.module} {
  clift.func @f<!f>() -> !uint32_t
  clift.func @g<!g>(%arg0 : !uint32_t) -> !void {
    // CHECK: [[CALL:%[A-Za-z0-9]+]] = clift.call
    // CHECK-NEXT: clift.yield [[CALL]] : !uint32_t
    clift.expr {
      %0 = clift.use @f : !f
      %1 = clift.call %0() : !f
      %2 = clift.bitcast %1 : !uint32_t -> !int32_t
      clift.yield %2 : !int32_t
    }
    // CHECK: clift.bitcast %arg0 : !uint32_t -> !int32_t
    clift.expr {
      %0 = clift.bitcast %arg0 : !uint32_t -> !int32_t
      clift.yield %0 : !int32_t
    }
  }
}

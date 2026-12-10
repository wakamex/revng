//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A float read through a pointer to an integer of its size, as from a field
// the data layout analysis typed by its size alone, printed as
// `bit_cast(float32_t, *(generic32_t *) p)`; it becomes `*(float32_t *) p`. A
// read with another use, and a bit cast to an integer, are left as they are.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!generic32_t = !clift.int<generic 4>
!generic32_t$ptr = !clift.ptr<8 to !generic32_t>
!float32_t = !clift.float<4>
!uint32_t = !clift.int<unsigned 4>

!f = !clift.func<"/model-type/1001" : !void(!generic32_t$ptr)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !generic32_t$ptr) -> !void {
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[PTR:%[A-Za-z0-9]+]] = clift.bitcast %arg0 : !clift.ptr<8 to !generic32_t> -> !clift.ptr<8 to !float32_t>
      // CHECK: [[LOAD:%[A-Za-z0-9]+]] = clift.indirection [[PTR]]
      // CHECK-NOT: clift.bitcast
      %0 = clift.indirection %arg0 : !generic32_t$ptr
      %1 = clift.bitcast %0 : !generic32_t -> !float32_t
      // CHECK: clift.yield [[LOAD]]
      clift.yield %1 : !float32_t
    }
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: clift.indirection %arg0
      // CHECK: clift.bitcast {{%[A-Za-z0-9]+}} : !generic32_t -> !uint32_t
      %0 = clift.indirection %arg0 : !generic32_t$ptr
      %1 = clift.bitcast %0 : !generic32_t -> !uint32_t
      clift.yield %1 : !uint32_t
    }
  }
}

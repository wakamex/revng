//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// An integer constant 0 converts to any pointer type implicitly in C, so
// elide-implicit-casts turns its bit cast to a pointer into an implicit cast,
// and the implicit cast verifies. Before, the verifier checked only the types,
// an integer to a pointer, and rejected the cast the pass had made, as on
// Warcraft III 3.0.1's 0x1418b3e00 ("conversion is not implicit").

// RUN: %root/bin/revng clift-opt %s --elide-implicit-casts | FileCheck %s

!void = !clift.void
!uint64_t = !clift.int<unsigned 8>
!int32_t = !clift.int<signed 4>
!int32_t$p = !clift.ptr<8 to !int32_t>

!f = !clift.func<"/model-type/1001" : !void(!int32_t$p)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !int32_t$p) -> !void {
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: %0 = clift.imm 0 : !uint64_t
      %0 = clift.imm 0 : !uint64_t
      // CHECK: %1 = clift.implicit_cast %0 : !uint64_t -> !clift.ptr<8 to !int32_t>
      %1 = clift.bitcast %0 : !uint64_t -> !int32_t$p
      // CHECK: %2 = clift.assign %arg0, %1 : !clift.ptr<8 to !int32_t>
      %2 = clift.assign %arg0, %1 : !int32_t$p
      clift.yield %2 : !int32_t$p
    }
  }
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// RUN: %root/bin/revng clift-opt %s --emit-field-accesses --canonicalize | FileCheck %s

!void = !clift.void
!generic64_t = !clift.int<generic 8>
!generic64_t$ptr = !clift.ptr<8 to !generic64_t>

!f1 = !clift.func<
  "1001" as "f1" : !void(!generic64_t$ptr)
>

!f2 = !clift.func<
  "1002" as "f2" : !void(!generic64_t$ptr, !generic64_t)
>

module attributes {clift.module} {

  // A constant offset from a pointer to a generic integer keeps its byte
  // arithmetic: p + 104 does not become p[13]

  clift.func @test_generic_constant_offset<!f1>(%arg0 : !generic64_t$ptr) {
    clift.expr {
      %0 = clift.bitcast %arg0 : !generic64_t$ptr -> !generic64_t
      %1 = clift.imm 104 : !generic64_t
      %2 = clift.add %0, %1 : !generic64_t
      %3 = clift.bitcast %2 : !generic64_t -> !generic64_t$ptr
      clift.yield %3 : !generic64_t$ptr
    }
  }

  // CHECK-LABEL: clift.func @test_generic_constant_offset
  // CHECK-NOT: clift.subscript
  // CHECK: clift.imm 104
  // CHECK-NOT: clift.subscript
  // CHECK: clift.yield


  // A runtime index still becomes a subscript: p + 8 * i is p[i]

  clift.func @test_generic_variable_index<!f2>(%arg0 : !generic64_t$ptr, %arg1 : !generic64_t) {
    clift.expr {
      %0 = clift.bitcast %arg0 : !generic64_t$ptr -> !generic64_t
      %1 = clift.imm 8 : !generic64_t
      %2 = clift.mul %arg1, %1 : !generic64_t
      %3 = clift.add %0, %2 : !generic64_t
      %4 = clift.bitcast %3 : !generic64_t -> !generic64_t$ptr
      clift.yield %4 : !generic64_t$ptr
    }
  }

  // CHECK-LABEL: clift.func @test_generic_variable_index
  // CHECK: clift.subscript
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// RUN: %root/bin/revng clift-opt %s --refine-types-and-accesses | FileCheck %s

// A local assigned both a pointer to a base struct and a pointer to a struct
// that begins with it, as a derived class begins with its base, takes the
// derived pointer type: a cached CUnit * with a fallback that resolves a
// handle to a CAgent * holds a CUnit. Two unrelated struct pointers leave the
// local as it is.

!void = !clift.void

!int64_t = !clift.int<signed 8>

!base = !clift.struct<
  "1" : size(8) {
    "" : offset(0) !int64_t
  }
>
!derived = !clift.struct<
  "2" : size(16) {
    "" : offset(0) !base,
    "" : offset(8) !int64_t
  }
>
!other = !clift.struct<
  "3" : size(16) {
    "" : offset(0) !int64_t,
    "" : offset(8) !int64_t
  }
>
!base$ptr = !clift.ptr<8 to !base>
!derived$ptr = !clift.ptr<8 to !derived>
!other$ptr = !clift.ptr<8 to !other>

!f = !clift.func<"/model-type/1001" : !void(!base$ptr, !derived$ptr)>
!g = !clift.func<"/model-type/1002" : !void(!base$ptr, !other$ptr)>

module attributes {clift.module} {
  // CHECK-LABEL: clift.func @f
  clift.func @f<!f>(%arg0 : !base$ptr, %arg1 : !derived$ptr) -> !void {
    // CHECK: clift.local : !clift.ptr<8 to !_2_>
    %0 = clift.local : !base$ptr

    clift.expr {
      %1 = clift.assign %0, %arg0 : !base$ptr
      clift.yield %1 : !base$ptr
    }

    clift.expr {
      %1 = clift.bitcast %arg1 : !derived$ptr -> !base$ptr
      %2 = clift.assign %0, %1 : !base$ptr
      clift.yield %2 : !base$ptr
    }
  }

  // CHECK-LABEL: clift.func @g
  clift.func @g<!g>(%arg0 : !base$ptr, %arg1 : !other$ptr) -> !void {
    // CHECK: clift.local : !clift.ptr<8 to !_1_>
    %0 = clift.local : !base$ptr

    clift.expr {
      %1 = clift.assign %0, %arg0 : !base$ptr
      clift.yield %1 : !base$ptr
    }

    clift.expr {
      %1 = clift.bitcast %arg1 : !other$ptr -> !base$ptr
      %2 = clift.assign %0, %1 : !base$ptr
      clift.yield %2 : !base$ptr
    }
  }
}

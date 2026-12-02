//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A string literal plus a constant within it is the rest of the literal, so
// the C shows the text a pointer into pooled read-only data refers to. An
// offset past the literal stays an addition.

// RUN: %root/bin/revng clift-opt %s --canonicalize | FileCheck %s

!void = !clift.void
!uint8_t = !clift.int<unsigned 1>
!uint8_t$const = !clift.const<!uint8_t>
!uint64_t = !clift.int<unsigned 8>
!uint8_t$const$ptr = !clift.ptr<8 to !uint8_t$const>
!f = !clift.func<"/model-type/1001" : !void(!uint8_t$const$ptr)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !uint8_t$const$ptr) -> !void {
    // CHECK: [[S:%[0-9]+]] = clift.str "USDC-inf" : {{.*}}array<9 x
    // CHECK: clift.decay [[S]]
    // CHECK-NOT: clift.ptr_add
    clift.expr {
      %0 = clift.str "helpmdodUSDC-inf" : !clift.const<!clift.array<17 x !uint8_t$const>>
      %1 = clift.decay %0 : !clift.const<!clift.array<17 x !uint8_t$const>> -> !uint8_t$const$ptr
      %2 = clift.imm 8 : !uint64_t
      %3 = clift.ptr_add %1, %2 : (!uint8_t$const$ptr, !uint64_t)
      %4 = clift.assign %arg0, %3 : !uint8_t$const$ptr
      clift.yield %4 : !uint8_t$const$ptr
    }
    // CHECK: clift.ptr_add
    clift.expr {
      %0 = clift.str "help" : !clift.const<!clift.array<5 x !uint8_t$const>>
      %1 = clift.decay %0 : !clift.const<!clift.array<5 x !uint8_t$const>> -> !uint8_t$const$ptr
      %2 = clift.imm 9 : !uint64_t
      %3 = clift.ptr_add %1, %2 : (!uint8_t$const$ptr, !uint64_t)
      %4 = clift.assign %arg0, %3 : !uint8_t$const$ptr
      clift.yield %4 : !uint8_t$const$ptr
    }
  }
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// An immediate with the sign bit set prints as a negation, and two of its
// uses read better another way: `x + -N` becomes `x - N`, with N in
// hexadecimal from 0x100 on, so an event ID check reads `x - 0xD02A3U` rather
// than `x + -852643U`; and `x & -N` becomes `x & ~(N - 1)`, so a mask clearing
// bits reads `x & ~0x2000400U` rather than `x & -33555457U`. Other uses keep
// the negation. A const operand leaves the result non-const.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void

!uint32_t = !clift.int<unsigned 4>

!cuint32_t = !clift.const<!uint32_t>

!f = !clift.func<"/model-type/1001" : !void(!uint32_t)>
!g = !clift.func<"/model-type/1002" : !void(!cuint32_t)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !uint32_t) -> !void {
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[ID:%[A-Za-z0-9]+]] = clift.imm 852643 {clift.radix = 16 : {{[a-z0-9]+}}} : !uint32_t
      // CHECK: [[SUB:%[A-Za-z0-9]+]] = clift.sub %arg0, [[ID]] : !uint32_t
      %0 = clift.imm 4294114653 : !uint32_t
      %1 = clift.add %arg0, %0 : !uint32_t
      // CHECK: clift.yield [[SUB]]
      clift.yield %1 : !uint32_t
    }
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[SMALL:%[A-Za-z0-9]+]] = clift.imm 8 : !uint32_t
      // CHECK: clift.sub %arg0, [[SMALL]] : !uint32_t
      %0 = clift.imm 4294967288 : !uint32_t
      %1 = clift.add %0, %arg0 : !uint32_t
      clift.yield %1 : !uint32_t
    }
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[BITS:%[A-Za-z0-9]+]] = clift.imm 33555456 : !uint32_t
      // CHECK: [[NOT:%[A-Za-z0-9]+]] = clift.bitnot [[BITS]] : !uint32_t
      // CHECK: [[AND:%[A-Za-z0-9]+]] = clift.bitand %arg0, [[NOT]] : !uint32_t
      %0 = clift.imm 4261411839 : !uint32_t
      %1 = clift.bitand %arg0, %0 : !uint32_t
      // CHECK: clift.yield [[AND]]
      clift.yield %1 : !uint32_t
    }
    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[ONE:%[A-Za-z0-9]+]] = clift.imm 1 : !uint32_t
      // CHECK: [[NEG:%[A-Za-z0-9]+]] = clift.neg [[ONE]] : !uint32_t
      // CHECK: clift.mul %arg0, [[NEG]] : !uint32_t
      %0 = clift.imm 4294967295 : !uint32_t
      %1 = clift.mul %arg0, %0 : !uint32_t
      clift.yield %1 : !uint32_t
    }
    // CHECK: }
  }
  // CHECK-LABEL: @g
  clift.func @g<!g>(%arg0 : !cuint32_t) -> !void {
    clift.expr {
      // CHECK: clift.sub %arg0, {{%[A-Za-z0-9]+}} : (!clift.const<!uint32_t>, !uint32_t)
      %0 = clift.imm 4294114653 : !uint32_t
      %1 = clift.add %arg0, %0 : (!cuint32_t, !uint32_t) -> !uint32_t
      clift.yield %1 : !uint32_t
    }
    clift.expr {
      // CHECK: [[NOT:%[A-Za-z0-9]+]] = clift.bitnot {{%[A-Za-z0-9]+}} : !uint32_t
      // CHECK: clift.bitand %arg0, [[NOT]] : (!clift.const<!uint32_t>, !uint32_t)
      %0 = clift.imm 4261411839 : !uint32_t
      %1 = clift.bitand %arg0, %0 : (!cuint32_t, !uint32_t) -> !uint32_t
      clift.yield %1 : !uint32_t
    }
  }
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// An immediate with the sign bit set prints as a negation, and two of its
// uses read better another way: `x + -N` becomes `x - N`, with N in
// hexadecimal from 0x100 on, so an event ID check reads `x - 0xD02A3U` rather
// than `x + -852643U`; and `x & -N` becomes `x & ~(N - 1)`, so a mask clearing
// bits reads `x & ~0x2000400U` rather than `x & -33555457U`. Other uses keep
// the negation. A const operand leaves the result non-const. A pointer plus an
// unsigned offset with the sign bit set, which a C compiler may take as never
// wrapping, becomes a pointer minus the offset's negation. A byte or a 16-bit word
// with the top bit set is usually a code, so 199 stays 199 unless it is added
// to something; all ones stays -1.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void

!uint32_t = !clift.int<unsigned 4>

!cuint32_t = !clift.const<!uint32_t>

!f = !clift.func<"/model-type/1001" : !void(!uint32_t)>
!g = !clift.func<"/model-type/1002" : !void(!cuint32_t)>
!uint8_t = !clift.int<unsigned 1>
!uint8_t$ptr = !clift.ptr<8 to !uint8_t>
!uint64_t = !clift.int<unsigned 8>
!h = !clift.func<"/model-type/1003" : !void(!uint8_t$ptr)>

module attributes {clift.module} {
  clift.func @f<!f>(%arg0 : !uint32_t) -> !void {
    %byte = clift.local : !uint8_t
    // The dump prints immediates signed, the C by their type: `199U`
    // CHECK: [[CODE:%[A-Za-z0-9]+]] = clift.imm -57 : !uint8_t
    // CHECK: clift.assign %{{[A-Za-z0-9]+}}, [[CODE]] : !uint8_t
    clift.expr {
      %0 = clift.imm 199 : !uint8_t
      %1 = clift.assign %byte, %0 : !uint8_t
      clift.yield %1 : !uint8_t
    }
    // CHECK: [[ONES:%[A-Za-z0-9]+]] = clift.imm 1 : !uint8_t
    // CHECK: clift.neg [[ONES]] : !uint8_t
    clift.expr {
      %0 = clift.imm 255 : !uint8_t
      %1 = clift.assign %byte, %0 : !uint8_t
      clift.yield %1 : !uint8_t
    }
    // CHECK: [[TERM:%[A-Za-z0-9]+]] = clift.imm 57 : !uint8_t
    // CHECK: clift.sub %{{[A-Za-z0-9]+}}, [[TERM]] : !uint8_t
    clift.expr {
      %0 = clift.imm 199 : !uint8_t
      %1 = clift.add %byte, %0 : !uint8_t
      clift.yield %1 : !uint8_t
    }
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
  // CHECK-LABEL: @h
  clift.func @h<!h>(%arg0 : !uint8_t$ptr) -> !void {
    clift.expr {
      // CHECK: [[ONE:%[A-Za-z0-9]+]] = clift.imm 1 : !uint64_t
      // CHECK: clift.ptr_sub %arg0, [[ONE]]
      %0 = clift.imm 18446744073709551615 : !uint64_t
      %1 = clift.ptr_add %arg0, %0 : (!uint8_t$ptr, !uint64_t)
      clift.yield %1 : !uint8_t$ptr
    }
  }
}

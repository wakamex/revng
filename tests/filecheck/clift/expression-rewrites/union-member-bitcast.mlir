//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A union read as the type of one of its members, printed as
// `bit_cast(float64_t, u)`, becomes that member, `u.member_1`; a value assigned
// to a union with a member of its type, printed as
// `u = bit_cast(union_N, 7ULL)`, is assigned to that member, `u.member_0 =
// 7ULL`. A type no member has keeps the bit cast.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!generic64_t = !clift.int<generic 8>
!uint64_t = !clift.int<unsigned 8>
!float64_t = !clift.float<8>

!u = !clift.union<"/type-definition/2002-UnionDefinition" : {
  "/union-field/2002-UnionDefinition/0" : !generic64_t,
  "/union-field/2002-UnionDefinition/1" : !float64_t
}>

!f = !clift.func<"/model-type/1001" : !void()>

module attributes {clift.module} {
  clift.func @f<!f>() -> !void {
    %u = clift.local : !u

    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[MEMBER:%[A-Za-z0-9]+]] = clift.access<0> %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !generic64_t
      // CHECK: clift.assign [[MEMBER]], {{%[A-Za-z0-9]+}} : !generic64_t
      %0 = clift.imm 7 : !generic64_t
      %1 = clift.bitcast %0 : !generic64_t -> !u
      %2 = clift.assign %u, %1 : !u
      clift.yield %2 : !u
    }

    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[READ:%[A-Za-z0-9]+]] = clift.access<1> %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !float64_t
      // CHECK: clift.yield [[READ]]
      %0 = clift.bitcast %u : !u -> !float64_t
      clift.yield %0 : !float64_t
    }

    // CHECK: clift.expr {
    clift.expr {
      // CHECK: clift.bitcast %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !uint64_t
      %0 = clift.bitcast %u : !u -> !uint64_t
      clift.yield %0 : !uint64_t
    }
  }
}

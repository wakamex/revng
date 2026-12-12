//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A union read as the type of one of its members, printed as
// `bit_cast(float64_t, u)`, becomes that member, `u.member_1`; a value assigned
// to a union with a member of its type, printed as
// `u = bit_cast(union_N, 7ULL)`, is assigned to that member, `u.member_0 =
// 7ULL`. An integer or pointer type no member has uses the first member of
// that size a plain C cast converts: `(uint64_t) u.member_0`, and for a union
// of a pointer and pointer_or_number64_t, `(generic64_t) v.member_1` and
// `v.member_1 = (pointer_or_number64_t) x`. A float64_t read of that union,
// which no member has and no plain cast reaches, keeps the bit cast.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!generic64_t = !clift.int<generic 8>
!uint64_t = !clift.int<unsigned 8>
!float64_t = !clift.float<8>
!pointer_or_number64_t = !clift.int<pointer_or_number 8>
!s = !clift.struct<"/type-definition/2003-StructDefinition" : size(8) {}>
!s_ptr = !clift.ptr<8 to !s>

!v = !clift.union<"/type-definition/2004-UnionDefinition" : {
  "/union-field/2004-UnionDefinition/0" : !s_ptr,
  "/union-field/2004-UnionDefinition/1" : !pointer_or_number64_t
}>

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
      // CHECK: [[G:%[A-Za-z0-9]+]] = clift.access<0> %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !generic64_t
      // CHECK: clift.bitcast [[G]] : !generic64_t -> !uint64_t
      %0 = clift.bitcast %u : !u -> !uint64_t
      clift.yield %0 : !uint64_t
    }

    %v = clift.local : !v

    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[P:%[A-Za-z0-9]+]] = clift.access<1> %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !pointer_or_number64_t
      // CHECK: clift.bitcast [[P]] : !pointer_or_number64_t -> !generic64_t
      %0 = clift.bitcast %v : !v -> !generic64_t
      clift.yield %0 : !generic64_t
    }

    // CHECK: clift.expr {
    clift.expr {
      // CHECK: [[X:%[A-Za-z0-9]+]] = clift.imm 9 : !generic64_t
      // CHECK: [[M:%[A-Za-z0-9]+]] = clift.access<1> %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !pointer_or_number64_t
      // CHECK: [[C:%[A-Za-z0-9]+]] = clift.bitcast [[X]] : !generic64_t -> !pointer_or_number64_t
      // CHECK: clift.assign [[M]], [[C]] : !pointer_or_number64_t
      %0 = clift.imm 9 : !generic64_t
      %1 = clift.bitcast %0 : !generic64_t -> !v
      %2 = clift.assign %v, %1 : !v
      clift.yield %2 : !v
    }

    // CHECK: clift.expr {
    clift.expr {
      // CHECK: clift.bitcast %{{[A-Za-z0-9_]+}} : !{{[A-Za-z0-9_]+}} -> !float64_t
      %0 = clift.bitcast %v : !v -> !float64_t
      clift.yield %0 : !float64_t
    }
  }
}

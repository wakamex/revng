//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// In C, `&p->offset_0` is undefined behavior when `p` is null, so an optimizing
// compiler folds `if (&p->offset_0)` or `&p->offset_0 == NULL` away. Strip
// zero-offset indirect field address-of back to `p` in null tests, null
// comparisons, and same-type round-trip casts, while preserving non-zero field
// offsets.

// RUN: %root/bin/revng clift-opt %s --post-process-expressions | FileCheck %s

!void = !clift.void
!generic64_t = !clift.int<generic 8>
!uint64_t = !clift.int<unsigned 8>
!inner = !clift.struct<"/type-definition/2001-StructDefinition" : size(16) {
  "/struct-field/2001-StructDefinition/0" : offset(0) !generic64_t,
  "/struct-field/2001-StructDefinition/8" : offset(8) !generic64_t
}>
!outer = !clift.struct<"/type-definition/2002-StructDefinition" : size(24) {
  "/struct-field/2002-StructDefinition/0" : offset(0) !inner,
  "/struct-field/2002-StructDefinition/16" : offset(16) !generic64_t
}>
!outer_ptr = !clift.ptr<8 to !outer>
!inner_ptr = !clift.ptr<8 to !inner>
!g64_ptr = !clift.ptr<8 to !generic64_t>

!f = !clift.func<"/model-type/1001" : !void(!outer_ptr)>

module attributes {clift.module} {
  clift.func @f<!f>(%p : !outer_ptr) -> !void {
    // `if (&p->offset_0.offset_0)` becomes `if (p)`
    // CHECK: clift.if {
    // CHECK-NOT: clift.ptr_access
    // CHECK-NOT: clift.addressof
    // CHECK: [[T:%[A-Za-z0-9_]+]] = clift.test %arg0 : !{{[A-Za-z0-9_]+}}
    // CHECK: clift.yield [[T]]
    clift.if {
      %0 = clift.ptr_access<0> %p : !outer_ptr -> !inner
      %1 = clift.access<0> %0 : !inner -> !generic64_t
      %2 = clift.addressof %1 : !g64_ptr
      %3 = clift.test %2 : !g64_ptr
      clift.yield %3 : !clift.bool
    } then {
    }

    // `(&p->offset_0) == NULL` becomes `p == NULL`
    // CHECK: clift.if {
    // CHECK-NOT: clift.ptr_access
    // CHECK-NOT: clift.addressof
    // CHECK: clift.eq %arg0,
    clift.if {
      %0 = clift.ptr_access<0> %p : !outer_ptr -> !inner
      %1 = clift.addressof %0 : !inner_ptr
      %2 = clift.imm 0 : !uint64_t
      %3 = clift.bitcast %2 : !uint64_t -> !inner_ptr
      %4 = clift.eq %1, %3 : !inner_ptr
      clift.yield %4 : !clift.bool
    } then {
    }

    // `(outer *) &p->offset_0` becomes `p`
    // CHECK: clift.expr {
    // CHECK-NOT: clift.ptr_access
    // CHECK-NOT: clift.addressof
    // CHECK: clift.yield %arg0
    clift.expr {
      %0 = clift.ptr_access<0> %p : !outer_ptr -> !inner
      %1 = clift.addressof %0 : !inner_ptr
      %2 = clift.bitcast %1 : !inner_ptr -> !outer_ptr
      clift.yield %2 : !outer_ptr
    }

    // Non-zero field offset `&p->offset_16` must stay untouched
    // CHECK: clift.if {
    // CHECK: clift.ptr_access<1> %arg0
    // CHECK: clift.addressof
    // CHECK: clift.test
    clift.if {
      %0 = clift.ptr_access<1> %p : !outer_ptr -> !generic64_t
      %1 = clift.addressof %0 : !g64_ptr
      %2 = clift.test %1 : !g64_ptr
      clift.yield %2 : !clift.bool
    } then {
    }
  }
}

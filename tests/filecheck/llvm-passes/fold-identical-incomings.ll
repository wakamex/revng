;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -fold-identical-incomings -S -o - | FileCheck %s

; Each branch computes the same stack address and copies a word into it; the
; merge reads the word back through a phi of the two addresses, which would
; become a pointer variable assigned on both paths. The phi becomes one
; computation of the address. A phi of different addresses, or of a load,
; stays.

define i64 @same_address(ptr %stack, i1 %c, i64 %v) {
entry:
  %base = ptrtoint ptr %stack to i64
  br i1 %c, label %a, label %b

a:
  %a.add = add i64 %base, 448
  %a.ptr = inttoptr i64 %a.add to ptr
  store i64 %v, ptr %a.ptr
  br label %merge

b:
  %b.add = add i64 %base, 448
  %b.ptr = inttoptr i64 %b.add to ptr
  store i64 0, ptr %b.ptr
  br label %merge

; CHECK-LABEL: @same_address
; CHECK: merge:
; CHECK-NOT: phi
; CHECK: [[ADD:%[a-z.0-9]+]] = add i64 %base, 448
; CHECK: [[PTR:%[a-z.0-9]+]] = inttoptr i64 [[ADD]] to ptr
; CHECK: load i64, ptr [[PTR]]
merge:
  %p = phi ptr [ %a.ptr, %a ], [ %b.ptr, %b ]
  %r = load i64, ptr %p
  ret i64 %r
}

define i64 @different_addresses(ptr %stack, i1 %c) {
entry:
  %base = ptrtoint ptr %stack to i64
  br i1 %c, label %a, label %b

a:
  %a.add = add i64 %base, 448
  br label %merge

b:
  %b.add = add i64 %base, 456
  br label %merge

; CHECK-LABEL: @different_addresses
; CHECK: phi i64
merge:
  %p = phi i64 [ %a.add, %a ], [ %b.add, %b ]
  ret i64 %p
}

define i64 @loaded(ptr %x, i1 %c) {
entry:
  br i1 %c, label %a, label %b

a:
  %a.v = load i64, ptr %x
  br label %merge

b:
  %b.v = load i64, ptr %x
  br label %merge

; CHECK-LABEL: @loaded
; CHECK: phi i64
merge:
  %p = phi i64 [ %a.v, %a ], [ %b.v, %b ]
  ret i64 %p
}

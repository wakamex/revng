;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -instrument-stack-accesses -fold-identical-incomings -instcombine -compute-stack-accesses-bounds -S -o - | FileCheck %s

; Branches cloned from one block each compute the same stack address, 64 bytes
; below the entry stack pointer, and a phi joins them; an access 40 bytes
; above the merged address is 24 bytes below the entry. Behind the phi the
; bounds analysis could not tell, so the call after the merge got no stack
; size and its stack arguments stayed in the frame, past its end. Folding the
; phi into the address it computes on every path gives the access its bounds.

; CHECK-LABEL: m:
; CHECK: call ptr @stack_offset(ptr %q, i64 u0xffffffffffffffe8, i64 u0xfffffffffffffff1)

declare !revng.tags !0 i64 @revng_undefined_local_sp() #0
define void @f(i1 %c, i64 %v) !revng.tags !1 {
entry:
  %sp = call i64 @revng_undefined_local_sp()
  br i1 %c, label %a, label %b
a:
  %a.add = add i64 %sp, -64
  %a.ptr = inttoptr i64 %a.add to ptr
  store i64 1, ptr %a.ptr
  br label %m
b:
  %b.add = add i64 %sp, -64
  %b.ptr = inttoptr i64 %b.add to ptr
  store i64 2, ptr %b.ptr
  br label %m
m:
  %p = phi ptr [ %a.ptr, %a ], [ %b.ptr, %b ]
  %pi = ptrtoint ptr %p to i64
  %qi = add i64 %pi, 40
  %q = inttoptr i64 %qi to ptr
  store i64 %v, ptr %q
  ret void
}

attributes #0 = { nounwind willreturn memory(inaccessiblemem: readwrite) }
!0 = !{!"opaque-csv-value"}
!1 = !{!"stack-pointer-promoted"}

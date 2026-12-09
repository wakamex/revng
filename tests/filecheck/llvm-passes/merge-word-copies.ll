;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -merge-word-copies -S -o - | FileCheck %s

; A struct moved a word at a time, with the last word overlapping the one
; before as rustc's moves do, becomes one memcpy of the bytes the words cover.
; A run with another store between its copies, a run within one place whose
; source and destination overlap, and two copies alone stay as they are.

define void @run(i64 %stack, i64 %out) {
  %s0 = add i64 %stack, 41
  %p0 = inttoptr i64 %s0 to ptr
  %v0 = load i64, ptr %p0
  %s1 = add i64 %stack, 49
  %p1 = inttoptr i64 %s1 to ptr
  %v1 = load i64, ptr %p1
  %s2 = add i64 %stack, 56
  %p2 = inttoptr i64 %s2 to ptr
  %v2 = load i64, ptr %p2
  %d0 = add i64 %out, 0
  %q0 = inttoptr i64 %d0 to ptr
  store i64 %v0, ptr %q0
  %d1 = add i64 %out, 8
  %q1 = inttoptr i64 %d1 to ptr
  store i64 %v1, ptr %q1
  %d2 = add i64 %out, 15
  %q2 = inttoptr i64 %d2 to ptr
  store i64 %v2, ptr %q2
  ret void
}
; CHECK-LABEL: @run
; CHECK: [[SRC:%[0-9a-z.]+]] = add i64 %stack, 41
; CHECK: call void @llvm.memcpy.p0.p0.i64(ptr align 1 {{%[0-9a-z.]+}}, ptr align 1 {{%[0-9a-z.]+}}, i64 23, i1 false)
; CHECK-NOT: store
; CHECK: ret void

define void @interrupted(i64 %stack, i64 %out, ptr %other) {
  %s0 = add i64 %stack, 0
  %p0 = inttoptr i64 %s0 to ptr
  %v0 = load i64, ptr %p0
  %s1 = add i64 %stack, 8
  %p1 = inttoptr i64 %s1 to ptr
  %v1 = load i64, ptr %p1
  %s2 = add i64 %stack, 16
  %p2 = inttoptr i64 %s2 to ptr
  %v2 = load i64, ptr %p2
  %d0 = add i64 %out, 0
  %q0 = inttoptr i64 %d0 to ptr
  store i64 %v0, ptr %q0
  store i64 7, ptr %other
  %d1 = add i64 %out, 8
  %q1 = inttoptr i64 %d1 to ptr
  store i64 %v1, ptr %q1
  %d2 = add i64 %out, 16
  %q2 = inttoptr i64 %d2 to ptr
  store i64 %v2, ptr %q2
  ret void
}
; CHECK-LABEL: @interrupted
; CHECK-NOT: memcpy
; CHECK: ret void

define void @overlapping(i64 %stack) {
  %s0 = add i64 %stack, 0
  %p0 = inttoptr i64 %s0 to ptr
  %v0 = load i64, ptr %p0
  %s1 = add i64 %stack, 8
  %p1 = inttoptr i64 %s1 to ptr
  %v1 = load i64, ptr %p1
  %s2 = add i64 %stack, 16
  %p2 = inttoptr i64 %s2 to ptr
  %v2 = load i64, ptr %p2
  %d0 = add i64 %stack, 8
  %q0 = inttoptr i64 %d0 to ptr
  store i64 %v0, ptr %q0
  %d1 = add i64 %stack, 16
  %q1 = inttoptr i64 %d1 to ptr
  store i64 %v1, ptr %q1
  %d2 = add i64 %stack, 24
  %q2 = inttoptr i64 %d2 to ptr
  store i64 %v2, ptr %q2
  ret void
}
; CHECK-LABEL: @overlapping
; CHECK-NOT: memcpy
; CHECK: ret void

define void @short(i64 %stack, i64 %out) {
  %s0 = add i64 %stack, 0
  %p0 = inttoptr i64 %s0 to ptr
  %v0 = load i64, ptr %p0
  %s1 = add i64 %stack, 8
  %p1 = inttoptr i64 %s1 to ptr
  %v1 = load i64, ptr %p1
  %d0 = add i64 %out, 0
  %q0 = inttoptr i64 %d0 to ptr
  store i64 %v0, ptr %q0
  %d1 = add i64 %out, 8
  %q1 = inttoptr i64 %d1 to ptr
  store i64 %v1, ptr %q1
  ret void
}
; CHECK-LABEL: @short
; CHECK-NOT: memcpy
; CHECK: ret void

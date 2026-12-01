;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -coalesce-copied-allocas -S -o - | FileCheck %s

declare i1 @c()
declare void @use(i64)

; @loop keeps one value in %head at the loop header and in %next after the
; body, copying each into the other: they never hold different live values, so
; they share an alloca and both copies go.

; CHECK-LABEL: define void @loop(
; CHECK-NEXT: entry:
; CHECK-NEXT: [[V:%[a-z]+]] = alloca i64
; CHECK-NOT: alloca
; CHECK: body:
; CHECK: store i64 %n, ptr [[V]]
; CHECK: latch:
; CHECK-NOT: store
; CHECK: br i1

define void @loop(i64 %init) {
entry:
  %head = alloca i64
  %next = alloca i64
  store i64 %init, ptr %head
  br label %body

body:
  %h = load i64, ptr %head
  %n = add i64 %h, 1
  store i64 %n, ptr %next
  br label %latch

latch:
  %x = load i64, ptr %next
  store i64 %x, ptr %head
  %k = call i1 @c()
  br i1 %k, label %body, label %exit

exit:
  %e = load i64, ptr %next
  call void @use(i64 %e)
  ret void
}

; In @apart, %old is still read after %new is stored, so they need two
; variables.

; CHECK-LABEL: define void @apart(
; CHECK: alloca i64
; CHECK: alloca i64

define void @apart(i64 %init) {
entry:
  %old = alloca i64
  %new = alloca i64
  store i64 %init, ptr %old
  %o = load i64, ptr %old
  store i64 %o, ptr %new
  %o2 = load i64, ptr %new
  %p = add i64 %o2, 1
  store i64 %p, ptr %new
  %later = load i64, ptr %old
  call void @use(i64 %later)
  %q = load i64, ptr %new
  call void @use(i64 %q)
  ret void
}

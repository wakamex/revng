;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -three-way-comparisons -S -o - | FileCheck %s

; A switch on (a < b) + -(a > b), Rust's Ordering, becomes branches on the
; comparisons. In @three each outcome has its own destination: a < b goes to
; %less, then a > b to %greater, and equality to %equal.

; CHECK-LABEL: define i64 @three(
; CHECK: [[LT:%[0-9]+]] = icmp ult i64 %a, %b
; CHECK-NEXT: br i1 [[LT]], label %less, label %[[SECOND:.*]]
; CHECK: [[SECOND]]:
; CHECK-NEXT: [[GT:%[0-9]+]] = icmp ugt i64 %a, %b
; CHECK-NEXT: br i1 [[GT]], label %greater, label %equal
; CHECK-NOT: switch

define i64 @three(i64 %a, i64 %b) {
entry:
  %lt = icmp ult i64 %a, %b
  %gt = icmp ugt i64 %a, %b
  %l = zext i1 %lt to i8
  %g = zext i1 %gt to i8
  %ng = sub i8 0, %g
  %c = add i8 %l, %ng
  switch i8 %c, label %greater [
    i8 1, label %less
    i8 0, label %equal
  ]

less:
  ret i64 1

equal:
  ret i64 2

greater:
  ret i64 3
}

; In @two, less and greater share a destination whose PHINode had an entry for
; each of the two cases, so the switch becomes one branch on a == b and the
; PHINode keeps one entry for the block.

; CHECK-LABEL: define i64 @two(
; CHECK: [[EQ:%[0-9]+]] = icmp eq i64 %a, %b
; CHECK-NEXT: br i1 [[EQ]], label %equal, label %other
; CHECK: other:
; CHECK-NEXT: %r = phi i64 [ 7, %entry ]

define i64 @two(i64 %a, i64 %b) {
entry:
  %lt = icmp ult i64 %a, %b
  %gt = icmp ugt i64 %a, %b
  %l = zext i1 %lt to i8
  %g = zext i1 %gt to i8
  %ng = sub i8 0, %g
  %c = add i8 %l, %ng
  switch i8 %c, label %other [
    i8 1, label %other
    i8 0, label %equal
  ]

equal:
  ret i64 2

other:
  %r = phi i64 [ 7, %entry ], [ 7, %entry ]
  ret i64 %r
}

; In @branch, a loop scanning keys branches on `ordering == 1`, the ordering
; of a key and k, and also reads the ordering after the branch: the branch
; tests a > k, true for the same outcome, and the ordering stays for its
; other reader.

; CHECK-LABEL: define i8 @branch(
; CHECK: [[GT:%[0-9]+]] = icmp ugt i64 %a, %k
; CHECK-NEXT: br i1 [[GT]], label %again, label %done
; CHECK: done:
; CHECK-NEXT: ret i8 %c

define i8 @branch(i64 %a, i64 %k) {
entry:
  %gt = icmp ugt i64 %a, %k
  %lt = icmp ult i64 %a, %k
  %g = zext i1 %gt to i8
  %l = sext i1 %lt to i8
  %c = add i8 %g, %l
  %one = icmp eq i8 %c, 1
  br i1 %one, label %again, label %done

again:
  ret i8 7

done:
  ret i8 %c
}

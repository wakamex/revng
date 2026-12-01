;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -division-fast-paths -S -o - | FileCheck %s

declare void @abort()

; @fast divides a by b with the 32-bit instruction when both fit in 32 bits,
; else with the 64-bit one, each behind a zero check. The 64-bit path alone
; computes the same quotient and aborts on the same divisor, so it stays.

; CHECK-LABEL: define i64 @fast(
; CHECK-NOT: udiv i32
; CHECK: udiv i64 %a, %b
; CHECK-NOT: udiv i32

define i64 @fast(i64 %a, i64 %b) {
test:
  %or = or i64 %a, %b
  %fits = icmp ult i64 %or, 4294967296
  br i1 %fits, label %small, label %large

small:
  %b32 = trunc i64 %b to i32
  %z32 = icmp eq i32 %b32, 0
  br i1 %z32, label %abort.small, label %small.do

abort.small:
  call void @abort()
  unreachable

small.do:
  %a32 = trunc i64 %a to i32
  %q32 = udiv i32 %a32, %b32
  %q = zext i32 %q32 to i64
  br label %join

large:
  %z = icmp eq i64 %b, 0
  br i1 %z, label %abort.large, label %large.do

abort.large:
  call void @abort()
  unreachable

large.do:
  %q64 = udiv i64 %a, %b
  br label %join

join:
  %r = phi i64 [ %q, %small.do ], [ %q64, %large.do ]
  ret i64 %r
}

; In @other the 32-bit path divides other values, so both paths stay.

; CHECK-LABEL: define i64 @other(
; CHECK: udiv i32
; CHECK: udiv i64

define i64 @other(i64 %a, i64 %b, i64 %c) {
test:
  %or = or i64 %a, %b
  %fits = icmp ult i64 %or, 4294967296
  br i1 %fits, label %small, label %large

small:
  %b32 = trunc i64 %b to i32
  %z32 = icmp eq i32 %b32, 0
  br i1 %z32, label %abort.small, label %small.do

abort.small:
  call void @abort()
  unreachable

small.do:
  %c32 = trunc i64 %c to i32
  %q32 = udiv i32 %c32, %b32
  %q = zext i32 %q32 to i64
  br label %join

large:
  %z = icmp eq i64 %b, 0
  br i1 %z, label %abort.large, label %large.do

abort.large:
  call void @abort()
  unreachable

large.do:
  %q64 = udiv i64 %a, %b
  br label %join

join:
  %r = phi i64 [ %q, %small.do ], [ %q64, %large.do ]
  ret i64 %r
}

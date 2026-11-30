;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; An optimization can merge two results of an overflow intrinsic in a PHINode
; of the intrinsic's struct type after split-struct-phis has run, and
; split-overflow-intrinsics asserts that every user of such a result is an
; extraction. The pipeline splits struct PHINodes again right before it, so
; the PHINode becomes one per field and the intrinsics become a multiplication
; and an overflow check (wipefs, logger, script and chmem from Ubuntu 24.04
; crashed on this).

; RUN: %root/bin/revng opt %s -remove-extractvalues -split-struct-phis -split-overflow-intrinsics -dce -S -o - | FileCheck %s

; CHECK-LABEL: define i64 @f(
; CHECK-NOT: llvm.umul.with.overflow
; CHECK-NOT: phi { i64, i1 }
; CHECK: call i1 @mul_overflow_u64
; CHECK: ret i64

declare { i64, i1 } @llvm.umul.with.overflow.i64(i64, i64)

define i64 @f(i64 %a, i64 %b, i1 %c) {
entry:
  br i1 %c, label %left, label %right

left:
  %l = call { i64, i1 } @llvm.umul.with.overflow.i64(i64 %a, i64 %b)
  br label %join

right:
  %r = call { i64, i1 } @llvm.umul.with.overflow.i64(i64 %b, i64 3)
  br label %join

join:
  %m = phi { i64, i1 } [ %l, %left ], [ %r, %right ]
  %v = extractvalue { i64, i1 } %m, 0
  %o = extractvalue { i64, i1 } %m, 1
  %z = select i1 %o, i64 0, i64 %v
  ret i64 %z
}

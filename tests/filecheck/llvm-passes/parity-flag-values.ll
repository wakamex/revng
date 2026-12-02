;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -parity-flag-values -instsimplify -S -o - | FileCheck %s

; bit_parity returns 0 or 4, the parity flag's bit. A test of the zero flag
; bit, 0x40, of a flags value built from it is false, a bound of 64 holds,
; and a test of the parity flag itself stays.

declare i8 @bit_parity(i8) memory(none)

; CHECK-LABEL: define i1 @zero_flag(
; CHECK-NEXT: call i8 @bit_parity
; CHECK-NEXT: ret i1 false
define i1 @zero_flag(i8 %x) {
  %p = call i8 @bit_parity(i8 %x)
  %f = and i8 %p, 64
  %r = icmp ne i8 %f, 0
  ret i1 %r
}

; CHECK-LABEL: define i1 @bound(
; CHECK-NEXT: call i8 @bit_parity
; CHECK-NEXT: ret i1 true
define i1 @bound(i8 %x) {
  %p = call i8 @bit_parity(i8 %x)
  %r = icmp ult i8 %p, 64
  ret i1 %r
}

; CHECK-LABEL: define i8 @parity_flag(
; CHECK: [[P:%[a-z0-9]+]] = call i8 @bit_parity
; CHECK-NEXT: [[M:%[0-9]+]] = and i8 [[P]], 4
; CHECK-NEXT: ret i8 [[M]]
define i8 @parity_flag(i8 %x) {
  %p = call i8 @bit_parity(i8 %x)
  %f = and i8 %p, 4
  ret i8 %f
}

;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt -fold-magic-division -verify %s -S -o - | FileCheck %s

; hl-node splits an asset index into its DEX and position with x / 10000,
; which the compiler emits as the high bits of a 128-bit product:
; (x * 3777893186295716171) >> 75. 3777893186295716171 * 10000 exceeds 2^75
; by 432, at most 2^(75 - 64), so the product is x / 10000 for every x. The
; output prints constants in hexadecimal: 10000 is u0x2710.
;
; CHECK-LABEL: define i64 @divide_by_10000(i64 %x)
define i64 @divide_by_10000(i64 %x) {
  %wide = zext i64 %x to i128
  %product = mul i128 %wide, 3777893186295716171
  %shifted = lshr i128 %product, 75
  %result = trunc i128 %shifted to i64
  ; CHECK: [[Q:%[a-zA-Z0-9._]+]] = udiv i64 %x, u0x2710
  ; CHECK-NEXT: ret i64 [[Q]]
  ret i64 %result
}

; The same multiplier with the constant first
;
; CHECK-LABEL: define i64 @divide_by_10000_commuted(i64 %x)
define i64 @divide_by_10000_commuted(i64 %x) {
  %wide = zext i64 %x to i128
  %product = mul i128 3777893186295716171, %wide
  %shifted = lshr i128 %product, 75
  %result = trunc i128 %shifted to i64
  ; CHECK: udiv i64 %x, u0x2710
  ret i64 %result
}

; A multiplier one less is not a reciprocal of 10000 for all x, since
; 3777893186295716170 * 10000 is below 2^75: the product stays
;
; CHECK-LABEL: define i64 @inexact(i64 %x)
define i64 @inexact(i64 %x) {
  %wide = zext i64 %x to i128
  %product = mul i128 %wide, 3777893186295716170
  %shifted = lshr i128 %product, 75
  %result = trunc i128 %shifted to i64
  ; CHECK-NOT: udiv
  ; CHECK: mul i128
  ret i64 %result
}

; A shift by less than the width of x takes bits of the product a division
; does not: the product stays
;
; CHECK-LABEL: define i64 @narrow_shift(i64 %x)
define i64 @narrow_shift(i64 %x) {
  %wide = zext i64 %x to i128
  %product = mul i128 %wide, 3
  %shifted = lshr i128 %product, 1
  %result = trunc i128 %shifted to i64
  ; CHECK-NOT: udiv
  ; CHECK: mul i128
  ret i64 %result
}

; The dividend masked to 32 bits rather than extended, and no truncation
;
; CHECK-LABEL: define i64 @masked(i64 %x)
define i64 @masked(i64 %x) {
  %low = and i64 %x, 4294967295
  %product = mul nuw i64 %low, 3435973837
  %result = lshr i64 %product, 35
  ; CHECK: [[X:%[a-zA-Z0-9._]+]] = trunc i64 %x to i32
  ; CHECK: udiv i32 [[X]], 10
  ; CHECK-NOT: mul
  ret i64 %result
}

; 613566757 + 2^32 is the multiplier of 7, one bit more than x has: the high
; half of the product is averaged with x
;
; CHECK-LABEL: define i32 @wide_multiplier(i32 %x)
define i32 @wide_multiplier(i32 %x) {
  %wide = zext i32 %x to i64
  %product = mul i64 %wide, 613566757
  %shifted = lshr i64 %product, 32
  %high = trunc i64 %shifted to i32
  %difference = sub i32 %x, %high
  %half = lshr i32 %difference, 1
  %sum = add i32 %half, %high
  %result = lshr i32 %sum, 2
  ; CHECK: udiv i32 %x, 7
  ; CHECK-NOT: mul
  ret i32 %result
}

; Signed division: the sign taken from the dividend, and its multiple of 2^32
; added to the product of the negative half of the multiplier
;
; CHECK-LABEL: define i32 @signed_360(i64 %x)
define i32 @signed_360(i64 %x) {
  %high = shl i64 %x, 32
  %low = trunc i64 %x to i32
  %wide = ashr exact i64 %high, 32
  %product = mul nsw i64 %wide, -1240768329
  %sign = lshr i32 %low, 31
  %whole = add i64 %product, %high
  %shifted = ashr i64 %whole, 40
  %floor = trunc i64 %shifted to i32
  %result = add nsw i32 %sign, %floor
  ; CHECK: sdiv i32 {{.*}}, 360
  ; CHECK-NOT: mul
  ret i32 %result
}

; The sign taken from the sum of the dividend and the product's high half
;
; CHECK-LABEL: define i32 @signed_360_high_half(i32 %x)
define i32 @signed_360_high_half(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, -1240768329
  %shifted = lshr i64 %product, 32
  %high = trunc i64 %shifted to i32
  %sum = add i32 %high, %x
  %sign = lshr i32 %sum, 31
  %floor = ashr i32 %sum, 8
  %result = add nsw i32 %floor, %sign
  ; CHECK: sdiv i32 %x, 360
  ; CHECK-NOT: mul
  ret i32 %result
}

; The sign subtracted from the other side negates the quotient
;
; CHECK-LABEL: define i32 @signed_minus_10(i32 %x)
define i32 @signed_minus_10(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, 1717986919
  %shifted = ashr i64 %product, 34
  %floor = trunc i64 %shifted to i32
  %sign = ashr i32 %x, 31
  %result = sub nsw i32 %sign, %floor
  ; CHECK: sdiv i32 %x, {{-10|u0xfffffff6}}
  ; CHECK-NOT: mul
  ret i32 %result
}

; Only the low 32 bits of the sum are the quotient's, and only they are read
;
; CHECK-LABEL: define i64 @signed_6_masked(i32 %x)
define i64 @signed_6_masked(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, 715827883
  %sign = lshr i64 %product, 63
  %high = lshr i64 %product, 32
  %sum = add nuw nsw i64 %high, %sign
  %result = and i64 %sum, 4294967295
  ; CHECK: sdiv i32 %x, 6
  ; CHECK-NOT: mul
  ret i64 %result
}

; The same sum read whole has the high half's zeros above a negative quotient
;
; CHECK-LABEL: define i64 @signed_6_whole(i32 %x)
define i64 @signed_6_whole(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, 715827883
  %sign = lshr i64 %product, 63
  %high = lshr i64 %product, 32
  %sum = add nuw nsw i64 %high, %sign
  ; CHECK-NOT: sdiv
  ; CHECK: mul
  ret i64 %sum
}

; Without the sign, the shift rounds negative numbers down: not a division
;
; CHECK-LABEL: define i32 @signed_floor(i32 %x)
define i32 @signed_floor(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, 1717986919
  %shifted = ashr i64 %product, 34
  %result = trunc i64 %shifted to i32
  ; CHECK-NOT: sdiv
  ; CHECK: mul
  ret i32 %result
}

; A multiplier one less falls short for multiples of 10
;
; CHECK-LABEL: define i32 @signed_inexact(i32 %x)
define i32 @signed_inexact(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, 1717986918
  %shifted = ashr i64 %product, 34
  %floor = trunc i64 %shifted to i32
  %sign = lshr i32 %x, 31
  %result = add nsw i32 %sign, %floor
  ; CHECK-NOT: sdiv
  ; CHECK: mul
  ret i32 %result
}

; The dividend less the quotient's multiple is the remainder
;
; CHECK-LABEL: define i32 @remainder(i32 %x)
define i32 @remainder(i32 %x) {
  %wide = sext i32 %x to i64
  %product = mul nsw i64 %wide, 1717986919
  %sign = lshr i32 %x, 31
  %shifted = ashr i64 %product, 34
  %floor = trunc i64 %shifted to i32
  %quotient = add nsw i32 %sign, %floor
  %multiple = mul i32 %quotient, -10
  %result = add i32 %multiple, %x
  ; CHECK: [[R:%[a-zA-Z0-9._]+]] = srem i32 %x, 10
  ; CHECK-NEXT: ret i32 [[R]]
  ret i32 %result
}

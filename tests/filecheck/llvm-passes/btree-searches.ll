;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; RUN: %root/bin/revng opt %s -btree-searches -S -o - | FileCheck %s

; Two searches in a BTreeMap with 64-bit keys, the key count at 0x62, keys from
; 8 and edges from 0x68. @less compares the key read with the key searched,
; continuing on less; @greater compares the other way round and tests for a
; greater key first. Both are one call, and both loops go.

; CHECK-LABEL: define i64 @less(
; CHECK: call { i64, i64, i64, i64 } @btree_search_u64(i64 %root, i64 %height, i64 %key, i64 98, i64 8, i64 104)
; CHECK-NOT: phi i64 [ 0,
; CHECK: ret i64

define i64 @less(i64 %root, i64 %height, i64 %key) {
entry:
  br label %node

node:
  %h = phi i64 [ %height, %entry ], [ %h.down, %child ]
  %n = phi i64 [ %root, %entry ], [ %next, %child ]
  %len.address = add i64 %n, 98
  %len.pointer = inttoptr i64 %len.address to ptr
  %len = load i16, ptr %len.pointer, align 1
  %len.wide = zext i16 %len to i64
  %keys = add i64 %n, 8
  br label %scan

scan:
  %i = phi i64 [ 0, %node ], [ %i.next, %body ]
  %at.end = icmp eq i64 %i, %len.wide
  br i1 %at.end, label %descend, label %body

body:
  %offset = shl i64 %i, 3
  %key.address = add i64 %keys, %offset
  %key.pointer = inttoptr i64 %key.address to ptr
  %key.i = load i64, ptr %key.pointer, align 1
  %i.next = add i64 %i, 1
  %less = icmp ult i64 %key.i, %key
  br i1 %less, label %scan, label %not.less

not.less:
  %greater = icmp ugt i64 %key.i, %key
  br i1 %greater, label %descend, label %found

descend:
  %index = phi i64 [ %len.wide, %scan ], [ %i, %not.less ]
  %h.down = add i64 %h, -1
  %leaf = icmp eq i64 %h, 0
  br i1 %leaf, label %missing, label %child

child:
  %edge.offset = shl i64 %index, 3
  %edge.base = add i64 %n, %edge.offset
  %edge.address = add i64 %edge.base, 104
  %edge.pointer = inttoptr i64 %edge.address to ptr
  %next = load i64, ptr %edge.pointer, align 1
  br label %node

found:
  %value = add i64 %key.address, 0
  ret i64 %value

missing:
  ret i64 0
}

; CHECK-LABEL: define i64 @greater(
; CHECK: call { i64, i64, i64, i64 } @btree_search_u64(i64 %root, i64 %height, i64 %key, i64 98, i64 8, i64 104)
; CHECK-NOT: phi i64 [ 0,
; CHECK: ret i64

define i64 @greater(i64 %root, i64 %height, i64 %key) {
entry:
  br label %node

node:
  %h = phi i64 [ %height, %entry ], [ %h.down, %child ]
  %n = phi i64 [ %root, %entry ], [ %next, %child ]
  %len.address = add i64 %n, 98
  %len.pointer = inttoptr i64 %len.address to ptr
  %len = load i16, ptr %len.pointer, align 1
  %len.wide = zext i16 %len to i64
  %keys = add i64 %n, 8
  br label %scan

scan:
  %i = phi i64 [ 0, %node ], [ %i.next, %not.greater ]
  %at.end = icmp eq i64 %i, %len.wide
  br i1 %at.end, label %descend, label %body

body:
  %offset = shl i64 %i, 3
  %key.address = add i64 %keys, %offset
  %key.pointer = inttoptr i64 %key.address to ptr
  %key.i = load i64, ptr %key.pointer, align 1
  %i.next = add i64 %i, 1
  %smaller = icmp ult i64 %key, %key.i
  br i1 %smaller, label %descend, label %not.greater

not.greater:
  %larger = icmp ugt i64 %key, %key.i
  br i1 %larger, label %scan, label %found

descend:
  %index = phi i64 [ %len.wide, %scan ], [ %i, %body ]
  %h.down = add i64 %h, -1
  %leaf = icmp eq i64 %h, 0
  br i1 %leaf, label %missing, label %child

child:
  %edge.offset = shl i64 %index, 3
  %edge.base = add i64 %n, %edge.offset
  %edge.address = add i64 %edge.base, 104
  %edge.pointer = inttoptr i64 %edge.address to ptr
  %next = load i64, ptr %edge.pointer, align 1
  br label %node

found:
  %value = add i64 %key.address, 0
  ret i64 %value

missing:
  ret i64 0
}

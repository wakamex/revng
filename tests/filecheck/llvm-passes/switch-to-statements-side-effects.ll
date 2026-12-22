;
; This file is distributed under the MIT License. See LICENSE.md for details.
;

; Side-effecting calls must not be sunk across a conditional branch, into a
; deeper loop, or into a select arm (which Clift emits as a short-circuiting
; ternary). A call whose single use runs unconditionally in the same block is
; still left inline.

; RUN: %root/bin/revng opt -enable-new-pm=true -load-pass-plugin=%root/lib/revng/analyses/librevngCanonicalize.so -passes=switch-to-statements-test %s -S -o - | FileCheck %s

declare i64 @side_effect()

; Call in entry, single use only on the true branch: must be serialized in
; entry before the conditional branch.
;
; CHECK-LABEL: define i64 @sink_across_branch(
; CHECK: [[ALLOCA:%[a-zA-Z0-9_]+]] = alloca i64
; CHECK: [[VAL:%[a-zA-Z0-9_]+]] = call i64 @side_effect()
; CHECK: store i64 [[VAL]], ptr [[ALLOCA]]
; CHECK: br i1 %cond, label %then, label %else
; CHECK: then:
; CHECK: load i64, ptr [[ALLOCA]]
define i64 @sink_across_branch(i1 %cond) {
entry:
  %v = call i64 @side_effect()
  br i1 %cond, label %then, label %else

then:
  %r = add i64 %v, 1
  ret i64 %r

else:
  ret i64 0
}

; Call in entry, single use inside a loop header that post-dominates entry:
; must be serialized in entry so the call does not repeat on every iteration.
;
; CHECK-LABEL: define i64 @sink_into_loop(
; CHECK: [[ALLOCA:%[a-zA-Z0-9_]+]] = alloca i64
; CHECK: [[VAL:%[a-zA-Z0-9_]+]] = call i64 @side_effect()
; CHECK: store i64 [[VAL]], ptr [[ALLOCA]]
; CHECK: br label %loop
; CHECK: loop:
; CHECK: load i64, ptr [[ALLOCA]]
define i64 @sink_into_loop(i64 %n) {
entry:
  %v = call i64 @side_effect()
  %i_ptr = alloca i64
  store i64 0, ptr %i_ptr
  br label %loop

loop:
  %i = load i64, ptr %i_ptr
  %next = add i64 %i, 1
  store i64 %next, ptr %i_ptr
  %done = icmp uge i64 %next, %n
  %out = add i64 %v, %next
  br i1 %done, label %exit, label %loop

exit:
  ret i64 %out
}

; Call in entry, single use in a select arm: must be serialized so C ternary
; short-circuiting does not skip the call.
;
; CHECK-LABEL: define i64 @sink_into_select(
; CHECK: [[ALLOCA:%[a-zA-Z0-9_]+]] = alloca i64
; CHECK: [[VAL:%[a-zA-Z0-9_]+]] = call i64 @side_effect()
; CHECK: store i64 [[VAL]], ptr [[ALLOCA]]
; CHECK: [[LD:%[a-zA-Z0-9_]+]] = load i64, ptr [[ALLOCA]]
; CHECK: select i1 %cond, i64 [[LD]], i64 0
define i64 @sink_into_select(i1 %cond) {
entry:
  %v = call i64 @side_effect()
  %r = select i1 %cond, i64 %v, i64 0
  ret i64 %r
}

; Call in entry, single use in the same block: stays inline without a new local.
;
; CHECK-LABEL: define i64 @same_block_inline(
; CHECK-NOT: alloca
; CHECK: [[VAL:%[a-zA-Z0-9_]+]] = call i64 @side_effect()
; CHECK: add i64 [[VAL]], 1
define i64 @same_block_inline() {
entry:
  %v = call i64 @side_effect()
  %r = add i64 %v, 1
  ret i64 %r
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// A test right after a loop that jumps back into the loop joins the test that
// leaves the loop, unless something else leaves the loop too.

// RUN: %root/bin/revng clift-opt %s --merge-loop-exit-tests | FileCheck %s

!void = !clift.void
!int32_t = !clift.int<signed 4>

!f = !clift.func<"" : !void(!int32_t, !int32_t)>

module attributes {clift.module} {
  // CHECK-LABEL: clift.func @condition
  // CHECK-NOT: clift.make_label
  // CHECK: clift.while cond {
  // CHECK: [[A:%[0-9]+]] = clift.test %arg0
  // CHECK: [[B:%[0-9]+]] = clift.test %arg1
  // CHECK: [[C:%[0-9]+]] = clift.or [[A]], [[B]]
  // CHECK: clift.yield [[C]]
  // CHECK: } body {
  // CHECK-NOT: clift.assign_label
  // CHECK: clift.imm 10
  // CHECK-NOT: clift.goto
  // CHECK: clift.imm 20
  clift.func @condition<!f>(%arg0 : !int32_t, %arg1 : !int32_t) -> !void {
    %label = clift.make_label
    clift.while cond {
      %t = clift.test %arg0 : !int32_t
      clift.yield %t : !clift.bool
    } body {
    clift.assign_label %label
    clift.expr {
      %c = clift.imm 10 : !int32_t
      clift.yield %c : !int32_t
    }
    }
    clift.if {
      %t = clift.test %arg1 : !int32_t
      clift.yield %t : !clift.bool
    } then {
      clift.goto %label
    }
    clift.expr {
      %c = clift.imm 20 : !int32_t
      clift.yield %c : !int32_t
    }
  }

  // CHECK-LABEL: clift.func @conditional_break
  // CHECK: clift.while
  // CHECK: clift.imm 10
  // CHECK: clift.if {
  // CHECK: [[A:%[0-9]+]] = clift.test %arg0
  // CHECK: [[B:%[0-9]+]] = clift.test %arg1
  // CHECK: [[C:%[0-9]+]] = clift.and [[A]], {{%[0-9]+}}
  // CHECK: clift.break_to
  // CHECK-NOT: clift.assign_label
  // CHECK: clift.imm 20
  // CHECK-NOT: clift.if
  // CHECK: clift.imm 30
  // CHECK: clift.return
  // CHECK-NOT: clift.goto
  clift.func @conditional_break<!f>(%arg0 : !int32_t, %arg1 : !int32_t) -> !void {
    %label = clift.make_label
    %break = clift.make_label
    clift.while break %break cond {
      %t = clift.true
      clift.yield %t : !clift.bool
    } body {
    clift.expr {
      %c = clift.imm 10 : !int32_t
      clift.yield %c : !int32_t
    }
    clift.if {
      %t = clift.test %arg0 : !int32_t
      clift.yield %t : !clift.bool
    } then {
      clift.break_to %break
    }
    clift.assign_label %label
    clift.expr {
      %c = clift.imm 20 : !int32_t
      clift.yield %c : !int32_t
    }
    }
    clift.if {
      %t = clift.test %arg1 : !int32_t
      clift.yield %t : !clift.bool
    } then {
      clift.expr {
      %c = clift.imm 30 : !int32_t
      clift.yield %c : !int32_t
    }
      clift.return {}
    }
    clift.goto %label
  }

  // CHECK-LABEL: clift.func @another_break
  // CHECK-NOT: clift.or
  // CHECK: clift.goto
  clift.func @another_break<!f>(%arg0 : !int32_t, %arg1 : !int32_t) -> !void {
    %label = clift.make_label
    %break = clift.make_label
    clift.while break %break cond {
      %t = clift.test %arg0 : !int32_t
      clift.yield %t : !clift.bool
    } body {
    clift.assign_label %label
    clift.if {
      %t = clift.test %arg1 : !int32_t
      clift.yield %t : !clift.bool
    } then {
      clift.break_to %break
    }
    clift.expr {
      %c = clift.imm 10 : !int32_t
      clift.yield %c : !int32_t
    }
    }
    clift.if {
      %t = clift.test %arg1 : !int32_t
      clift.yield %t : !clift.bool
    } then {
      clift.goto %label
    }
  }
}

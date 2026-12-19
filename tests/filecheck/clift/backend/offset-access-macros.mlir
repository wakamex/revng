//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// With -c-offset-access-macros, a load or store at a constant byte offset from
// a pointer, `*(generic32_t *) ((generic8_t *) p + 0x40UL)`, prints as
// `AT32(p, 0x40)`, a macro of the runtime header expanding to the same
// expression: a float is ATF32, a negative offset stays negative, a base that
// already points to bytes needs no cast, and another type is an argument, as in
// `AT(int32_t, p, 0x10)` and `ADDR(s, p, 0x20)`. The offset may be computed, `AT32(p, i * 24UL)`, and the
// address alone, `(generic32_t *) ((generic8_t *) p + 0x78UL)` used other than
// through `*`, prints as `ADDR32(p, 0x78)`. Without the option the casts are
// printed.

// RUN: %root/bin/revng clift-opt --emit-c -c-offset-access-macros %s -o /dev/null | FileCheck %s
// RUN: %root/bin/revng clift-opt --emit-c %s -o /dev/null | FileCheck --check-prefix=CAST %s

!void = !clift.void
!generic8_t = !clift.int<generic 1>
!generic32_t = !clift.int<generic 4>
!generic64_t = !clift.int<generic 8>
!int32_t = !clift.int<signed 4>
!float32_t = !clift.float<4>
!s = !clift.struct<"/type-definition/2001-StructDefinition" as "s" : size(8) {}>
!s$ptr = !clift.ptr<8 to !s>
!generic8_t$ptr = !clift.ptr<8 to !generic8_t>
!generic32_t$ptr = !clift.ptr<8 to !generic32_t>
!int32_t$ptr = !clift.ptr<8 to !int32_t>
!float32_t$ptr = !clift.ptr<8 to !float32_t>

!f = !clift.func<
  "/type-definition/1001-CABIFunctionDefinition" : !void()
>

module attributes {clift.module} {
  clift.func @fun_0x40001001<!f>() attributes {
    handle = "/function/0x40001001:Code_x86_64"
  } {
    %p = clift.local : !s$ptr attributes {
      handle = "/local-variable/0x40001001:Code_x86_64/0",
      name = "p"
    }
    %b = clift.local : !generic8_t$ptr attributes {
      handle = "/local-variable/0x40001001:Code_x86_64/1",
      name = "b"
    }
    %i = clift.local : !generic64_t attributes {
      handle = "/local-variable/0x40001001:Code_x86_64/2",
      name = "i"
    }
    %q = clift.local : !generic32_t$ptr attributes {
      handle = "/local-variable/0x40001001:Code_x86_64/3",
      name = "q"
    }

    // CHECK: AT32(p, 0x40);
    // CAST: *(generic32_t *) ((generic8_t *) p + 0x40UL);
    clift.expr {
      %0 = clift.bitcast %p : !s$ptr -> !generic8_t$ptr
      %1 = clift.imm 64 {clift.radix = 16 : ui32} : !generic64_t
      %2 = clift.ptr_add %0, %1 : (!generic8_t$ptr, !generic64_t)
      %3 = clift.bitcast %2 : !generic8_t$ptr -> !generic32_t$ptr
      %4 = clift.indirection %3 : !generic32_t$ptr
      clift.yield %4 : !generic32_t
    }

    // CHECK: AT32(p, 0x1B4) = 7U;
    clift.expr {
      %0 = clift.bitcast %p : !s$ptr -> !generic8_t$ptr
      %1 = clift.imm 436 : !generic64_t
      %2 = clift.ptr_add %0, %1 : (!generic8_t$ptr, !generic64_t)
      %3 = clift.bitcast %2 : !generic8_t$ptr -> !generic32_t$ptr
      %4 = clift.indirection %3 : !generic32_t$ptr
      %5 = clift.imm 7 : !generic32_t
      %6 = clift.assign %4, %5 : !generic32_t
      clift.yield %6 : !generic32_t
    }

    // CHECK: ATF32(b, -0x8);
    clift.expr {
      %1 = clift.imm -8 : !generic64_t
      %2 = clift.ptr_add %b, %1 : (!generic8_t$ptr, !generic64_t)
      %3 = clift.bitcast %2 : !generic8_t$ptr -> !float32_t$ptr
      %4 = clift.indirection %3 : !float32_t$ptr
      clift.yield %4 : !float32_t
    }

    // CHECK: AT(int32_t, p, 0x10);
    // CAST: *(int32_t *) ((generic8_t *) p + 0x10UL);
    clift.expr {
      %0 = clift.bitcast %p : !s$ptr -> !generic8_t$ptr
      %1 = clift.imm 16 {clift.radix = 16 : ui32} : !generic64_t
      %2 = clift.ptr_add %0, %1 : (!generic8_t$ptr, !generic64_t)
      %3 = clift.bitcast %2 : !generic8_t$ptr -> !int32_t$ptr
      %4 = clift.indirection %3 : !int32_t$ptr
      clift.yield %4 : !int32_t
    }
    // CHECK: AT32(p, i * 24UL);
    // CAST: *(generic32_t *) ((generic8_t *) p + i * 24UL);
    clift.expr {
      %0 = clift.bitcast %p : !s$ptr -> !generic8_t$ptr
      %1 = clift.imm 24 : !generic64_t
      %2 = clift.mul %i, %1 : !generic64_t
      %3 = clift.ptr_add %0, %2 : (!generic8_t$ptr, !generic64_t)
      %4 = clift.bitcast %3 : !generic8_t$ptr -> !generic32_t$ptr
      %5 = clift.indirection %4 : !generic32_t$ptr
      clift.yield %5 : !generic32_t
    }

    // CHECK: q = ADDR32(p, 0x78);
    // CAST: q = (generic32_t *) ((generic8_t *) p + 0x78UL);
    clift.expr {
      %0 = clift.bitcast %p : !s$ptr -> !generic8_t$ptr
      %1 = clift.imm 120 {clift.radix = 16 : ui32} : !generic64_t
      %2 = clift.ptr_add %0, %1 : (!generic8_t$ptr, !generic64_t)
      %3 = clift.bitcast %2 : !generic8_t$ptr -> !generic32_t$ptr
      %4 = clift.assign %q, %3 : !generic32_t$ptr
      clift.yield %4 : !generic32_t$ptr
    }

    // CHECK: p = ADDR(s, p, 0x20);
    // CAST: p = (s *) ((generic8_t *) p + 0x20UL);
    clift.expr {
      %0 = clift.bitcast %p : !s$ptr -> !generic8_t$ptr
      %1 = clift.imm 32 {clift.radix = 16 : ui32} : !generic64_t
      %2 = clift.ptr_add %0, %1 : (!generic8_t$ptr, !generic64_t)
      %3 = clift.bitcast %2 : !generic8_t$ptr -> !s$ptr
      %4 = clift.assign %p, %3 : !s$ptr
      clift.yield %4 : !s$ptr
    }
  }
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

// Infinity is the keyword `inf`, and reads back as itself. A NaN has no
// immediate, since C cannot write one with its payload.

// RUN: %root/bin/revng clift-opt %s | %root/bin/revng clift-opt | FileCheck %s

// CHECK: clift.fimm inf : !float64_t
clift.fimm inf : !clift.float<8>
// CHECK: clift.fimm inf : !float32_t
clift.fimm inf : !clift.float<4>

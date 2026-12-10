#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "revng/Support/IRHelper.h"

/// Stands for the value of the stack pointer on entry to a function
inline IRHelper<> UndefinedLocalSPMarker("revng_undefined_local_sp");

/// Records the height of the stack at a call site
inline IRHelper<> StackSizeAtCallSite("stack_size_at_call_site");

/// Allocates its argument's number of bytes on the calling function's stack,
/// live until it returns: MSVC's _alloca, whose size is known only at run time.
/// C has no declaration for it in helpers.h: primitive-types.h defines it as a
/// macro over the compiler's alloca, since a function cannot allocate on its
/// caller's stack
inline IRHelper<> DynamicStackAllocation("revng_alloca");

#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "revng/PipeboxCommon/LLVMContainer.h"
#include "revng/PipeboxCommon/Model.h"

namespace revng::pypeline::analyses {

/// Narrows return values, and 64-bit fields of returned structs, that no
/// caller reads beyond their low byte to 8 bits
class NarrowReturnValues {
public:
  static constexpr llvm::StringRef Name = "narrow-return-values";

  llvm::Error run(Model &Model,
                  const Request &Incoming,
                  llvm::StringRef Configuration,
                  LLVMFunctionContainer &Modules);
};

} // namespace revng::pypeline::analyses

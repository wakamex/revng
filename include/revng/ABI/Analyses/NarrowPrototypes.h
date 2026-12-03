#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "revng/PipeboxCommon/LLVMContainer.h"
#include "revng/PipeboxCommon/Model.h"

namespace revng::pypeline::analyses {

/// Narrows to 8 bits the return values, and 64-bit fields of returned
/// structs, that callers read only the low byte of, and the arguments
/// functions read only the low byte of, and drops trailing arguments nothing
/// reads
class NarrowPrototypes {
public:
  static constexpr llvm::StringRef Name = "narrow-prototypes";

  llvm::Error run(Model &Model,
                  const Request &Incoming,
                  llvm::StringRef Configuration,
                  LLVMFunctionContainer &Modules);
};

} // namespace revng::pypeline::analyses

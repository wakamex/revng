#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "revng/Pipebox/Helpers.h"
#include <map>
#include <string>

#include "revng/Model/RawBinaryView.h"
#include "revng/PipeboxCommon/BinariesContainer.h"
#include "revng/PipeboxCommon/Helpers/PipeRuns/LLVMFunctionMixin.h"
#include "revng/PipeboxCommon/LLVMContainer.h"
#include "revng/PipeboxCommon/Model.h"

namespace revng::pypeline::piperuns {

/// Replaces the uses of addresses of functions with references to the
/// functions, and the reads of slots the program cannot change, that the loader
/// fills with the address of a function, such as those of the global offset
/// table in RELRO memory, with references to that function.
class EmitFunctionPointers : public LLVMFunctionMixin<EmitFunctionPointers> {
public:
  /// The function whose address the loader writes to a slot: one of the binary
  /// or, if the entry is not valid, an imported one
  struct Target {
    MetaAddress Entry = MetaAddress::invalid();
    std::string DynamicFunction;
  };
  using SlotMap = std::map<MetaAddress, Target>;

private:
  const model::Binary &Binary;
  SlotMap Slots;

public:
  static constexpr llvm::StringRef Name = "emit-function-pointers";
  using Arguments = TypeList<
    PipeRunArgument<const BinariesContainer, "Binaries", "The input binaries">,
    PipeRunArgument<LLVMFunctionContainer,
                    "Module",
                    "function LLVM module(s)">>;

  EmitFunctionPointers(const class Model &Model,
                       llvm::StringRef Config,
                       llvm::StringRef DynamicConfig,
                       const BinariesContainer &Binaries,
                       LLVMFunctionContainer &ModuleContainer);

  static llvm::Error checkPrecondition(const class Model &Model) {
    return RawBinaryView::checkPrecondition(*Model.get().get());
  }

  void runOnLLVMFunction(const model::Function &Function,
                         llvm::Function &LLVMFunction);
};

} // namespace revng::pypeline::piperuns

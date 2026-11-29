#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "revng/Model/RawBinaryView.h"
#include "revng/Pipebox/Helpers.h"
#include "revng/PipeboxCommon/BinariesContainer.h"
#include "revng/PipeboxCommon/CliftContainers.h"
#include "revng/PipeboxCommon/Helpers/PipeRuns/CliftFunctionMixin.h"
#include "revng/PipeboxCommon/Model.h"

namespace revng::pypeline::piperuns {

/// Replace each read of an integer or a float from a fixed place in a
/// read-only segment with the literal the binary holds there, so a constant
/// such as a float operand the compiler keeps in read-only data is printed as
/// its value. A pointer-sized integer whose value is an address in a segment
/// stays a read.
class EmitReadOnlyConstants : public CliftFunctionMixin<EmitReadOnlyConstants> {
private:
  RawBinaryView BinaryView;

public:
  static constexpr llvm::StringRef Name = "emit-read-only-constants";
  using Arguments = TypeList<
    PipeRunArgument<const BinariesContainer, "Binaries", "The input binaries">,
    PipeRunArgument<CliftFunctionContainer,
                    "Modules",
                    "function MLIR module(s)">>;

  EmitReadOnlyConstants(const class Model &Model,
                        llvm::StringRef Config,
                        llvm::StringRef DynamicConfig,
                        const BinariesContainer &Binaries,
                        CliftFunctionContainer &ModuleContainer) :
    CliftFunctionMixin(ModuleContainer),
    BinaryView(makeBinaryView(Model, Binaries)) {}

  static llvm::Error checkPrecondition(const class Model &Model) {
    return RawBinaryView::checkPrecondition(*Model.get().get());
  }

  void runOnCliftFunction(const model::Function &Function,
                          clift::FunctionOp MLIRFunction);
};

} // namespace revng::pypeline::piperuns

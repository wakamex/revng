//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Pass.h"

using namespace llvm;

// QEMU's bit_parity looks the parity flag of a byte up in a table whose
// entries are 0 and 4, the flag's own bit. The lifted code builds the flags
// register from it and tests other bits of that register, such as the zero
// flag at 0x40, which C printed as `bit_parity(x) & 0x40`, always 0, and
// `bit_parity(x) < 64`, always true. This pass masks each call's result with
// 4, so the passes after it fold those tests away; a test of the parity flag
// itself keeps reading `bit_parity(x) & 4`.

namespace {

class ParityFlagValuesPass : public FunctionPass {
public:
  static char ID;
  ParityFlagValuesPass() : FunctionPass(ID) {}

  bool runOnFunction(Function &F) override {
    SmallVector<CallInst *, 8> Calls;
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (auto *Call = dyn_cast<CallInst>(&I))
          if (Function *Callee = Call->getCalledFunction();
              Callee and Callee->getName() == "bit_parity"
              and Call->getType()->isIntegerTy())
            Calls.push_back(Call);

    for (CallInst *Call : Calls) {
      IRBuilder<> Builder(Call->getNextNode());
      Builder.SetCurrentDebugLocation(Call->getDebugLoc());
      auto *Masked = cast<Instruction>(
        Builder.CreateAnd(Call, ConstantInt::get(Call->getType(), 4)));
      Call->replaceUsesWithIf(Masked,
                              [&](Use &U) { return U.getUser() != Masked; });
    }
    return not Calls.empty();
  }
};

} // namespace

char ParityFlagValuesPass::ID = 0;
static RegisterPass<ParityFlagValuesPass>
  X("parity-flag-values",
    "Tells the passes after it that bit_parity sets only the parity flag",
    false,
    false);

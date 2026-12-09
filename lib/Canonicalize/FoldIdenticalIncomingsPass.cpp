//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Pass.h"

using namespace llvm;

// Branches that compute the same address, such as one stack slot each copies
// a returned struct into, reach a merge with one copy each, and the phi joining
// them became a pointer variable assigned the same address on every path:
// `var_9 = &stack + 0x1C0;` in each branch, then `*var_9 = ...`. This pass
// replaces a phi whose incoming values are all the same side-effect-free
// computation of the same values with one copy of that computation in the
// phi's block, so the C reads the address where it is used.

namespace {

/// How deep a computation is compared and copied
constexpr unsigned MaxDepth = 8;

bool isPure(const Instruction *I) {
  return not isa<PHINode>(I) and not isa<CallBase>(I) and not I->isTerminator()
         and not I->mayReadOrWriteMemory() and not I->mayHaveSideEffects()
         and not isa<AllocaInst>(I) and not I->isEHPad();
}

/// Whether \p A and \p B compute the same value: the same value, or the same
/// pure operation on values that compute the same values
bool same(Value *A, Value *B, unsigned Depth) {
  if (A == B)
    return true;
  auto *IA = dyn_cast<Instruction>(A);
  auto *IB = dyn_cast<Instruction>(B);
  if (Depth == 0 or not IA or not IB or not isPure(IA)
      or not IA->isSameOperationAs(IB))
    return false;
  for (unsigned Index = 0; Index < IA->getNumOperands(); ++Index)
    if (not same(IA->getOperand(Index), IB->getOperand(Index), Depth - 1))
      return false;
  return true;
}

/// Whether \p V can be computed at \p Point: it is available there, or it is a
/// pure operation on values that can be
bool canCompute(Value *V, Instruction *Point, DominatorTree &DT,
                unsigned Depth) {
  auto *I = dyn_cast<Instruction>(V);
  if (not I or DT.dominates(I, Point))
    return true;
  if (Depth == 0 or not isPure(I))
    return false;
  for (Value *Operand : I->operands())
    if (not canCompute(Operand, Point, DT, Depth - 1))
      return false;
  return true;
}

Value *compute(Value *V, Instruction *Point, DominatorTree &DT) {
  auto *I = dyn_cast<Instruction>(V);
  if (not I or DT.dominates(I, Point))
    return V;
  Instruction *Copy = I->clone();
  for (unsigned Index = 0; Index < I->getNumOperands(); ++Index)
    Copy->setOperand(Index, compute(I->getOperand(Index), Point, DT));
  Copy->insertBefore(Point);
  Copy->setName(I->getName());
  return Copy;
}

class FoldIdenticalIncomingsPass : public FunctionPass {
public:
  static char ID;
  FoldIdenticalIncomingsPass() : FunctionPass(ID) {}

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<DominatorTreeWrapperPass>();
    AU.setPreservesCFG();
  }

  bool runOnFunction(Function &F) override {
    auto &DT = getAnalysis<DominatorTreeWrapperPass>().getDomTree();
    bool Changed = false;
    bool Again = true;
    while (Again) {
      Again = false;
      SmallVector<PHINode *, 16> Phis;
      for (BasicBlock &BB : F)
        for (PHINode &Phi : BB.phis())
          Phis.push_back(&Phi);

      for (PHINode *Phi : Phis) {
        if (Phi->getNumIncomingValues() < 2)
          continue;
        Value *First = Phi->getIncomingValue(0);
        if (First == Phi)
          continue;
        bool AllSame = true;
        for (Value *Incoming : Phi->incoming_values())
          if (Incoming == Phi or not same(First, Incoming, MaxDepth)) {
            AllSame = false;
            break;
          }
        if (not AllSame)
          continue;

        Instruction *Point = &*Phi->getParent()->getFirstInsertionPt();
        if (not canCompute(First, Point, DT, MaxDepth))
          continue;
        Phi->replaceAllUsesWith(compute(First, Point, DT));
        Phi->eraseFromParent();
        Changed = Again = true;
      }
    }
    return Changed;
  }
};

} // namespace

char FoldIdenticalIncomingsPass::ID = 0;
static RegisterPass<FoldIdenticalIncomingsPass>
  X("fold-identical-incomings",
    "Replaces a phi of the same pure computation on every path with one copy",
    false,
    false);

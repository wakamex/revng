//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Transforms/Utils/Local.h"

using namespace llvm;
using namespace llvm::PatternMatch;

// Compilers divide two 64-bit integers that both fit in 32 bits with the
// cheaper 32-bit instruction: if ((a | b) < 2^32) the quotient is a 32-bit
// division, else a 64-bit one, each behind its own check for a zero divisor.
// The C printed both divisions and both checks. Where the two paths compute
// the same value, the 64-bit path alone does: this pass makes the test always
// take it and removes the 32-bit path, so the C has one division.
//
// The shape matched, with % being udiv or urem:
//   Test:  br ((a | b) < 2^32), Small, Large
//   Small: br (trunc b == 0), abort, SmallDo
//   SmallDo: r32 = trunc a % trunc b; r = zext r32; br Join
//   Large: br (b == 0), abort, LargeDo
//   LargeDo: r64 = a % b; br Join
// where Join's PHINodes take r from SmallDo and r64 from LargeDo, and the same
// value from both for any other PHINode. Under the test the two quotients are
// equal, and both paths abort exactly when b is zero.

namespace {

/// The block a conditional branch on `X == 0` reaches when X is not zero, or
/// nullptr
BasicBlock *nonZeroSuccessor(BasicBlock *BB, Value *&X) {
  auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
  ICmpInst::Predicate Predicate;
  if (not Br or not Br->isConditional()
      or not match(Br->getCondition(),
                   m_ICmp(Predicate, m_Value(X), m_Zero()))
      or Predicate != ICmpInst::ICMP_EQ)
    return nullptr;
  return Br->getSuccessor(1);
}

/// The value \p BB computes as A % B and passes to its single successor, with
/// \p Opcode as %, or nullptr
Instruction *divisionIn(BasicBlock *BB, unsigned &Opcode) {
  auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
  if (not Br or Br->isConditional())
    return nullptr;
  for (Instruction &I : *BB)
    if (I.getOpcode() == Instruction::UDiv or I.getOpcode() == Instruction::URem) {
      Opcode = I.getOpcode();
      return &I;
    }
  return nullptr;
}

/// Whether the division fast path starting at \p Test matched, and was removed
bool removeFastPath(BasicBlock *Test) {
  auto *Br = dyn_cast<BranchInst>(Test->getTerminator());
  Value *A = nullptr, *B = nullptr;
  ICmpInst::Predicate Predicate;
  if (not Br or not Br->isConditional()
      or not match(Br->getCondition(),
                   m_ICmp(Predicate,
                          m_Or(m_Value(A), m_Value(B)),
                          m_SpecificInt(APInt::getOneBitSet(64, 32))))
      or Predicate != ICmpInst::ICMP_ULT or not A->getType()->isIntegerTy(64))
    return false;
  BasicBlock *Small = Br->getSuccessor(0), *Large = Br->getSuccessor(1);
  if (Small->getSinglePredecessor() != Test
      or Large->getSinglePredecessor() != Test)
    return false;

  // Large: b == 0 aborts, else a % b
  Value *LargeTested = nullptr;
  BasicBlock *LargeDo = nonZeroSuccessor(Large, LargeTested);
  unsigned LargeOpcode = 0;
  Instruction *Wide = LargeDo ? divisionIn(LargeDo, LargeOpcode) : nullptr;
  if (not Wide or Wide->getType() != A->getType())
    return false;
  // The or is commutative: the divisor is the one Large tests
  if (LargeTested == A)
    std::swap(A, B);
  if (LargeTested != B or Wide->getOperand(0) != A or Wide->getOperand(1) != B)
    return false;

  // Small: trunc b == 0 aborts, else zext(trunc a % trunc b)
  Value *SmallTested = nullptr;
  BasicBlock *SmallDo = nonZeroSuccessor(Small, SmallTested);
  unsigned SmallOpcode = 0;
  Instruction *Narrow = SmallDo ? divisionIn(SmallDo, SmallOpcode) : nullptr;
  if (not Narrow or SmallOpcode != LargeOpcode
      or not match(SmallTested, m_Trunc(m_Specific(B)))
      or Narrow->getOperand(1) != SmallTested
      or not match(Narrow->getOperand(0), m_Trunc(m_Specific(A))))
    return false;

  // Both reach the same join with the same values, the quotient aside
  BasicBlock *Join = LargeDo->getSingleSuccessor();
  if (not Join or SmallDo->getSingleSuccessor() != Join)
    return false;
  for (PHINode &Phi : Join->phis()) {
    Value *FromSmall = Phi.getIncomingValueForBlock(SmallDo);
    Value *FromLarge = Phi.getIncomingValueForBlock(LargeDo);
    if (FromSmall == FromLarge)
      continue;
    if (FromLarge != Wide or not match(FromSmall, m_ZExt(m_Specific(Narrow))))
      return false;
  }

  // The test always takes the 64-bit path; removing the 32-bit path's blocks,
  // now unreachable, drops their PHINode entries
  BranchInst::Create(Large, Br);
  Br->eraseFromParent();
  return true;
}

class DivisionFastPathsPass : public FunctionPass {
public:
  static char ID;
  DivisionFastPathsPass() : FunctionPass(ID) {}

  bool runOnFunction(Function &F) override {
    SmallVector<BasicBlock *, 8> Tests;
    for (BasicBlock &BB : F)
      Tests.push_back(&BB);
    bool Changed = false;
    for (BasicBlock *BB : Tests)
      Changed |= removeFastPath(BB);
    if (Changed)
      removeUnreachableBlocks(F);
    return Changed;
  }
};

} // namespace

char DivisionFastPathsPass::ID = 0;
static RegisterPass<DivisionFastPathsPass>
  X("division-fast-paths",
    "Keeps only the 64-bit path of a 32-bit division fast path",
    false,
    false);

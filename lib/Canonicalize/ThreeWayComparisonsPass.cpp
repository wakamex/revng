//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <array>
#include <optional>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ConstantFolding.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Pass.h"

#include "revng/Support/Assert.h"

using namespace llvm;

// A three-way comparison computes from `a < b` and `a > b` a value that is
// one of three, such as Rust's Ordering in `(a < b) + -(a > b)`, and switches
// on it, which C printed as
// `switch ((generic8_t) ((x < key) + (generic8_t) - (x > key)))`, evaluating
// the comparisons once per switch: a BTreeMap search does it at every key.
//
// This pass finds each switch whose condition depends, through instructions
// that only compute, on comparisons of the same two values alone. It folds the
// condition for each outcome, less, equal and greater, takes the case each
// outcome goes to, and replaces the switch with branches on `a < b` and
// `a > b`, or with one branch on the comparison that tells two destinations
// apart, so the C reads `if (x < key) ... else if (x > key) ... else ...`.
// A conditional branch on such a value, as a loop scanning keys tests
// `ordering == 1`, branches on the one comparison true for the same outcomes.

namespace {

enum Outcome : unsigned { Less, Equal, Greater };

/// Whether \p Predicate holds of a and b for \p O, the outcome of comparing a
/// and b with the signedness of \p Predicate
bool holds(CmpInst::Predicate Predicate, Outcome O) {
  switch (ICmpInst::getUnsignedPredicate(Predicate)) {
  case CmpInst::ICMP_EQ:
    return O == Equal;
  case CmpInst::ICMP_NE:
    return O != Equal;
  case CmpInst::ICMP_ULT:
    return O == Less;
  case CmpInst::ICMP_ULE:
    return O != Greater;
  case CmpInst::ICMP_UGT:
    return O == Greater;
  case CmpInst::ICMP_UGE:
    return O != Less;
  default:
    revng_abort();
  }
}

/// The two values a switch condition compares, how, and the instructions
/// between those comparisons and the condition
struct Comparison {
  Value *A = nullptr;
  Value *B = nullptr;
  bool Signed = false;
  SmallVector<Instruction *, 8> Computation;
};

/// Collect, in an order where operands come first, what \p V computes from
/// comparisons of one pair of values, or fail
bool collect(Value *V,
             Comparison &C,
             SmallPtrSetImpl<Instruction *> &Seen,
             unsigned &Budget) {
  if (isa<Constant>(V))
    return true;
  auto *I = dyn_cast<Instruction>(V);
  if (not I or Budget-- == 0)
    return false;
  if (not Seen.insert(I).second)
    return true;

  if (auto *Compare = dyn_cast<ICmpInst>(I)) {
    Value *L = Compare->getOperand(0), *R = Compare->getOperand(1);
    bool Signed = Compare->isSigned();
    if (not C.A) {
      C.A = L;
      C.B = R;
      C.Signed = Signed;
    }
    bool Same = (L == C.A and R == C.B) or (L == C.B and R == C.A);
    // Equality compares the same way under either signedness
    if (not Same or (Compare->isRelational() and Signed != C.Signed))
      return false;
    C.Computation.push_back(I);
    return true;
  }

  if (not isa<BinaryOperator, CastInst, SelectInst>(I)
      or not I->getType()->isIntegerTy())
    return false;
  for (Value *Operand : I->operands())
    if (not collect(Operand, C, Seen, Budget))
      return false;
  C.Computation.push_back(I);
  return true;
}

/// The value of \p Target when a and b compare as \p O
ConstantInt *evaluate(const Comparison &C,
                      Value *Target,
                      Outcome O,
                      const DataLayout &DL) {
  DenseMap<Value *, Constant *> Known;
  auto Get = [&](Value *V) -> Constant * {
    if (auto *K = dyn_cast<Constant>(V))
      return K;
    return Known.lookup(V);
  };
  for (Instruction *I : C.Computation) {
    if (auto *Compare = dyn_cast<ICmpInst>(I)) {
      // A compare written as b against a sees the mirrored outcome
      Outcome Seen = Compare->getOperand(0) == C.A ? O :
                                                     Outcome(2 - unsigned(O));
      Known[I] = ConstantInt::getBool(I->getContext(),
                                      holds(Compare->getPredicate(), Seen));
      continue;
    }
    SmallVector<Constant *, 4> Operands;
    for (Value *Operand : I->operands()) {
      Constant *K = Get(Operand);
      if (not K)
        return nullptr;
      Operands.push_back(K);
    }
    Constant *Folded = ConstantFoldInstOperands(I, Operands, DL);
    if (not Folded)
      return nullptr;
    Known[I] = Folded;
  }
  return dyn_cast_or_null<ConstantInt>(Get(Target));
}

class ThreeWayComparisonsPass : public FunctionPass {
public:
  static char ID;

  ThreeWayComparisonsPass() : FunctionPass(ID) {}

  bool runOnFunction(Function &F) override;

private:
  bool rewrite(SwitchInst *Switch);
  bool rewrite(BranchInst *Branch);
};

} // namespace

char ThreeWayComparisonsPass::ID = 0;
static RegisterPass<ThreeWayComparisonsPass>
  X("three-way-comparisons",
    "Replaces switches on a three-way comparison with branches on the "
    "comparisons",
    false,
    false);

bool ThreeWayComparisonsPass::runOnFunction(Function &F) {
  SmallVector<SwitchInst *, 8> Switches;
  SmallVector<BranchInst *, 8> Branches;
  for (BasicBlock &BB : F) {
    if (auto *Switch = dyn_cast<SwitchInst>(BB.getTerminator()))
      Switches.push_back(Switch);
    else if (auto *Branch = dyn_cast<BranchInst>(BB.getTerminator()))
      if (Branch->isConditional())
        Branches.push_back(Branch);
  }

  bool Changed = false;
  for (SwitchInst *Switch : Switches)
    Changed |= rewrite(Switch);
  for (BranchInst *Branch : Branches)
    Changed |= rewrite(Branch);
  return Changed;
}

// A branch on a value computed from comparisons of one pair, such as
// `((a > b) + -(a < b)) == 1`, branches on the comparison that holds for the
// same outcomes, here `a > b`; the value stays where something else reads it
bool ThreeWayComparisonsPass::rewrite(BranchInst *Branch) {
  Value *Condition = Branch->getCondition();
  const DataLayout &DL = Branch->getModule()->getDataLayout();

  // The condition compares a value computed from the pair with a constant, as
  // `ordering == 1`, or is computed from the pair's comparisons itself
  Value *Computed = Condition;
  auto *Test = dyn_cast<ICmpInst>(Condition);
  Constant *Against = nullptr;
  if (Test and isa<Constant>(Test->getOperand(1))) {
    Computed = Test->getOperand(0);
    Against = cast<Constant>(Test->getOperand(1));
  }

  Comparison C;
  SmallPtrSet<Instruction *, 16> Seen;
  unsigned Budget = 32;
  // A comparison of the pair itself is already the plainest
  if (not collect(Computed, C, Seen, Budget) or not C.A
      or (not Against and C.Computation.size() == 1))
    return false;

  unsigned Holds = 0;
  for (Outcome O : { Less, Equal, Greater }) {
    Constant *Value = evaluate(C, Computed, O, DL);
    if (Value and Against)
      Value = ConstantFoldCompareInstOperands(Test->getPredicate(),
                                              Value,
                                              Against,
                                              DL);
    auto *Bit = dyn_cast_or_null<ConstantInt>(Value);
    if (not Bit)
      return false;
    if (Bit->isOne())
      Holds |= 1 << O;
  }

  // The comparison true for exactly the outcomes in Holds
  using P = CmpInst::Predicate;
  std::optional<P> Unsigned;
  switch (Holds) {
  case 1 << Less:
    Unsigned = CmpInst::ICMP_ULT;
    break;
  case 1 << Equal:
    Unsigned = CmpInst::ICMP_EQ;
    break;
  case 1 << Greater:
    Unsigned = CmpInst::ICMP_UGT;
    break;
  case (1 << Less) | (1 << Greater):
    Unsigned = CmpInst::ICMP_NE;
    break;
  case (1 << Less) | (1 << Equal):
    Unsigned = CmpInst::ICMP_ULE;
    break;
  case (1 << Equal) | (1 << Greater):
    Unsigned = CmpInst::ICMP_UGE;
    break;
  default:
    // Always or never: the branch's other passes fold it
    return false;
  }
  P Predicate = C.Signed and ICmpInst::isRelational(*Unsigned) ?
                  ICmpInst::getSignedPredicate(*Unsigned) :
                  *Unsigned;
  IRBuilder<> Builder(Branch);
  Branch->setCondition(Builder.CreateICmp(Predicate, C.A, C.B));
  if (Against and Test->use_empty())
    Test->eraseFromParent();
  for (Instruction *I : llvm::reverse(C.Computation))
    if (I->use_empty())
      I->eraseFromParent();
  return true;
}

bool ThreeWayComparisonsPass::rewrite(SwitchInst *Switch) {
  Comparison C;
  SmallPtrSet<Instruction *, 16> Seen;
  unsigned Budget = 32;
  if (not collect(Switch->getCondition(), C, Seen, Budget) or not C.A)
    return false;

  // Where each outcome goes
  const DataLayout &DL = Switch->getModule()->getDataLayout();
  std::array<BasicBlock *, 3> Target;
  for (Outcome O : { Less, Equal, Greater }) {
    ConstantInt *Value = evaluate(C, Switch->getCondition(), O, DL);
    if (not Value)
      return false;
    Target[O] = Switch->findCaseValue(Value)->getCaseSuccessor();
  }

  // Each destination keeps one edge from the switch's block, or from the new
  // block holding the second comparison: the PHINodes of a destination the
  // switch reached on several cases drop the extra entries
  BasicBlock *Block = Switch->getParent();
  SmallPtrSet<BasicBlock *, 4> Destinations;
  for (unsigned I = 0; I < Switch->getNumSuccessors(); ++I)
    Destinations.insert(Switch->getSuccessor(I));
  auto KeepOneEdge = [&](BasicBlock *Destination, BasicBlock *From) {
    for (PHINode &Phi : Destination->phis()) {
      Value *Incoming = Phi.getIncomingValueForBlock(Block);
      while (Phi.getBasicBlockIndex(Block) >= 0)
        Phi.removeIncomingValue(Block, false);
      Phi.addIncoming(Incoming, From);
    }
  };
  // A destination no outcome reaches loses the switch's block as predecessor
  for (BasicBlock *Destination : Destinations)
    if (not llvm::is_contained(Target, Destination))
      for (PHINode &Phi : Destination->phis())
        while (Phi.getBasicBlockIndex(Block) >= 0)
          Phi.removeIncomingValue(Block, false);

  IRBuilder<> Builder(Switch);
  auto Compare = [&](CmpInst::Predicate Unsigned) {
    auto Predicate = C.Signed ? ICmpInst::getSignedPredicate(Unsigned) :
                                Unsigned;
    return Builder.CreateICmp(Predicate, C.A, C.B);
  };

  if (Target[Less] == Target[Equal] and Target[Equal] == Target[Greater]) {
    KeepOneEdge(Target[Less], Block);
    Builder.CreateBr(Target[Less]);
  } else if (Target[Less] == Target[Greater]) {
    KeepOneEdge(Target[Equal], Block);
    KeepOneEdge(Target[Less], Block);
    Builder.CreateCondBr(Compare(CmpInst::ICMP_EQ), Target[Equal], Target[Less]);
  } else if (Target[Less] == Target[Equal]) {
    KeepOneEdge(Target[Greater], Block);
    KeepOneEdge(Target[Less], Block);
    Builder.CreateCondBr(Compare(CmpInst::ICMP_UGT),
                         Target[Greater],
                         Target[Less]);
  } else if (Target[Equal] == Target[Greater]) {
    KeepOneEdge(Target[Less], Block);
    KeepOneEdge(Target[Equal], Block);
    Builder.CreateCondBr(Compare(CmpInst::ICMP_ULT), Target[Less], Target[Equal]);
  } else {
    auto *Second = BasicBlock::Create(Block->getContext(),
                                      Block->getName() + ".not_less",
                                      Block->getParent(),
                                      Block->getNextNode());
    KeepOneEdge(Target[Less], Block);
    KeepOneEdge(Target[Greater], Second);
    KeepOneEdge(Target[Equal], Second);
    Builder.CreateCondBr(Compare(CmpInst::ICMP_ULT), Target[Less], Second);
    IRBuilder<> SecondBuilder(Second);
    SecondBuilder.SetCurrentDebugLocation(Switch->getDebugLoc());
    auto Predicate = C.Signed ? CmpInst::ICMP_SGT : CmpInst::ICMP_UGT;
    SecondBuilder.CreateCondBr(SecondBuilder.CreateICmp(Predicate, C.A, C.B),
                               Target[Greater],
                               Target[Equal]);
  }

  // The switch and what computed its condition go when nothing else reads them
  Switch->eraseFromParent();
  for (Instruction *I : llvm::reverse(C.Computation))
    if (I->use_empty())
      I->eraseFromParent();
  return true;
}

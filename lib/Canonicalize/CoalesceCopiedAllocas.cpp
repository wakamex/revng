//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <optional>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/CFG.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/Pass.h"

#include "revng/Support/Debug.h"

using namespace llvm;

// Out of SSA, a value carried around a loop is often kept in two variables,
// one for the loop header and one for the merge of the loop's branches, which
// C printed as `var_3 = var_1; ... var_1 = var_3;`. This pass gives two
// variables one alloca when one is copied into the other and their values never
// need to coexist, so the copy becomes an assignment of a variable to itself
// and goes away.
//
// It runs on the IR the C is printed from, after the passes deciding which
// instructions become statements. A load that is not a statement is printed
// where its value is used, so a variable is read at each of its loads and at
// each instruction reading a load's value, directly or through computations.
// A variable is live after an instruction if a read follows on some path with
// no store to it in between. Two variables, one copied into the other, share
// an alloca if no store to either happens while the other is live, apart from
// the copies between them, which store the value the other already holds.

static Logger Log("coalesce-copied-allocas");

namespace {

bool isLifetimeMarker(const User *U) {
  auto *Intrinsic = dyn_cast<IntrinsicInst>(U);
  return Intrinsic and Intrinsic->isLifetimeStartOrEnd();
}

/// An alloca every use of which is a load from it, a store into it or a
/// lifetime marker
bool isPlainVariable(AllocaInst *Alloca) {
  for (User *U : Alloca->users()) {
    if (isa<LoadInst>(U) or isLifetimeMarker(U))
      continue;
    auto *Store = dyn_cast<StoreInst>(U);
    if (not Store or Store->getValueOperand() == Alloca)
      return false;
  }
  return not Alloca->isArrayAllocation();
}

/// The alloca \p Store copies into its target, if it stores a load of one
std::pair<AllocaInst *, LoadInst *> copySource(StoreInst *Store) {
  auto *Load = dyn_cast<LoadInst>(Store->getValueOperand());
  if (not Load)
    return { nullptr, nullptr };
  return { dyn_cast<AllocaInst>(Load->getPointerOperand()), Load };
}

class Liveness {
  /// Position of each instruction in its block
  DenseMap<const Instruction *, unsigned> Index;
  /// Per variable, the instructions reading it and storing into it
  DenseMap<AllocaInst *, SmallVector<Instruction *, 8>> Reads;
  DenseMap<AllocaInst *, SmallVector<Instruction *, 8>> Writes;
  /// Per variable, the blocks it is live at the start of
  DenseMap<AllocaInst *, DenseSet<const BasicBlock *>> LiveIn;

public:
  explicit Liveness(Function &F, ArrayRef<AllocaInst *> Variables) {
    for (BasicBlock &BB : F) {
      unsigned I = 0;
      for (Instruction &Inst : BB)
        Index[&Inst] = I++;
    }
    for (AllocaInst *Alloca : Variables) {
      auto &R = Reads[Alloca];
      auto &W = Writes[Alloca];
      for (User *U : Alloca->users()) {
        if (isLifetimeMarker(U))
          continue;
        if (auto *Store = dyn_cast<StoreInst>(U)) {
          W.push_back(Store);
          continue;
        }
        // A load is read where it is and wherever its value is used
        SmallVector<Instruction *, 8> Worklist{ cast<Instruction>(U) };
        DenseSet<Instruction *> Seen;
        while (not Worklist.empty()) {
          Instruction *I = Worklist.pop_back_val();
          if (not Seen.insert(I).second)
            continue;
          R.push_back(I);
          for (User *Next : I->users())
            if (auto *J = dyn_cast<Instruction>(Next))
              Worklist.push_back(J);
        }
      }
      computeLiveIn(Alloca);
    }
  }

  /// Whether \p Alloca is live right after \p After: read later in its block
  /// before a store, or live into a successor with no store after it
  bool liveAfter(AllocaInst *Alloca, const Instruction *After) const {
    const BasicBlock *BB = After->getParent();
    unsigned From = Index.lookup(After);
    std::optional<unsigned> FirstRead, FirstWrite;
    for (Instruction *I : Reads.lookup(Alloca))
      if (I->getParent() == BB and Index.lookup(I) > From)
        FirstRead = std::min(FirstRead.value_or(~0U), Index.lookup(I));
    for (Instruction *I : Writes.lookup(Alloca))
      if (I->getParent() == BB and Index.lookup(I) > From)
        FirstWrite = std::min(FirstWrite.value_or(~0U), Index.lookup(I));
    if (FirstRead and (not FirstWrite or *FirstRead <= *FirstWrite))
      return true;
    if (FirstWrite)
      return false;
    const auto &In = LiveIn.find(Alloca)->second;
    for (const BasicBlock *Successor : successors(BB))
      if (In.contains(Successor))
        return true;
    return false;
  }

private:
  void computeLiveIn(AllocaInst *Alloca) {
    // Per block, whether it reads before storing, and whether it stores
    DenseSet<const BasicBlock *> ReadsFirst, Stores;
    DenseMap<const BasicBlock *, unsigned> FirstRead, FirstWrite;
    for (Instruction *I : Reads[Alloca]) {
      auto [It, New] = FirstRead.try_emplace(I->getParent(), Index[I]);
      if (not New)
        It->second = std::min(It->second, Index[I]);
    }
    for (Instruction *I : Writes[Alloca]) {
      auto [It, New] = FirstWrite.try_emplace(I->getParent(), Index[I]);
      if (not New)
        It->second = std::min(It->second, Index[I]);
      Stores.insert(I->getParent());
    }
    for (auto &[BB, First] : FirstRead) {
      auto It = FirstWrite.find(BB);
      if (It == FirstWrite.end() or First <= It->second)
        ReadsFirst.insert(BB);
    }

    // Backward propagation: live into a block that reads first, or that does
    // not store and is followed by a block it is live into
    auto &In = LiveIn[Alloca];
    SmallVector<const BasicBlock *, 16> Worklist(ReadsFirst.begin(),
                                                 ReadsFirst.end());
    for (const BasicBlock *BB : Worklist)
      In.insert(BB);
    while (not Worklist.empty()) {
      const BasicBlock *BB = Worklist.pop_back_val();
      for (const BasicBlock *Predecessor : predecessors(BB)) {
        if (Stores.contains(Predecessor) or In.contains(Predecessor))
          continue;
        In.insert(Predecessor);
        Worklist.push_back(Predecessor);
      }
    }
  }
};

/// Whether storing into \p Target ever overwrites \p Other's value while it is
/// still to be read, apart from copies of \p Other
bool clobbers(const Liveness &L, AllocaInst *Target, AllocaInst *Other) {
  for (User *U : Target->users()) {
    auto *Store = dyn_cast<StoreInst>(U);
    if (not Store)
      continue;
    // A copy of Other stores the value Other holds, if Other is not stored
    // into between the load and the store
    auto [Source, Load] = copySource(Store);
    if (Source == Other and Load->getParent() == Store->getParent()) {
      bool StoredBetween = false;
      for (Instruction *I = Load->getNextNode(); I != Store;
           I = I->getNextNode())
        if (auto *S = dyn_cast<StoreInst>(I))
          StoredBetween |= S->getPointerOperand() == Other;
      if (not StoredBetween)
        continue;
    }
    if (L.liveAfter(Other, Store))
      return true;
  }
  return false;
}

class CoalesceCopiedAllocas : public FunctionPass {
public:
  static char ID;
  CoalesceCopiedAllocas() : FunctionPass(ID) {}
  bool runOnFunction(Function &F) override;
};

} // namespace

char CoalesceCopiedAllocas::ID = 0;
static RegisterPass<CoalesceCopiedAllocas>
  X("coalesce-copied-allocas",
    "Gives a variable copied into another one alloca with it when their values "
    "never need to coexist",
    false,
    false);

bool CoalesceCopiedAllocas::runOnFunction(Function &F) {
  bool Changed = false;
  for (unsigned Round = 0; Round < 8; ++Round) {
    SmallVector<AllocaInst *, 16> Variables;
    for (Instruction &I : instructions(F))
      if (auto *Alloca = dyn_cast<AllocaInst>(&I))
        if (isPlainVariable(Alloca))
          Variables.push_back(Alloca);
    DenseSet<AllocaInst *> IsVariable(Variables.begin(), Variables.end());

    // The pairs a copy connects, each once
    SetVector<std::pair<AllocaInst *, AllocaInst *>> Pairs;
    for (AllocaInst *Target : Variables)
      for (User *U : Target->users())
        if (auto *Store = dyn_cast<StoreInst>(U))
          if (auto [Source, Load] = copySource(Store);
              Source and Source != Target and IsVariable.contains(Source)
              and Source->getAllocatedType() == Target->getAllocatedType())
            Pairs.insert({ Source, Target });
    if (Pairs.empty())
      break;

    Liveness L(F, Variables);
    DenseSet<AllocaInst *> Merged;
    SmallVector<std::pair<AllocaInst *, AllocaInst *>, 8> Merges;
    for (auto [Source, Target] : Pairs) {
      if (Merged.contains(Source) or Merged.contains(Target))
        continue;
      if (clobbers(L, Target, Source) or clobbers(L, Source, Target))
        continue;
      Merged.insert(Source);
      Merged.insert(Target);
      Merges.push_back({ Source, Target });
    }
    if (Merges.empty())
      break;

    for (auto [Source, Target] : Merges) {
      revng_log(Log,
                "Merging " << Target->getName() << " into "
                           << Source->getName() << " in " << F.getName());
      // compute-alloca-lifetime-start places the merged variable's markers
      for (User *U : llvm::make_early_inc_range(Target->users()))
        if (isLifetimeMarker(U))
          cast<Instruction>(U)->eraseFromParent();
      Target->replaceAllUsesWith(Source);
      Target->eraseFromParent();
    }

    // The copies are now stores of a variable's own value into it
    SmallVector<StoreInst *, 16> SelfCopies;
    for (Instruction &I : instructions(F))
      if (auto *Store = dyn_cast<StoreInst>(&I))
        if (auto [Source, Load] = copySource(Store);
            Source and Source == Store->getPointerOperand()
            and Load->getParent() == Store->getParent()) {
          bool StoredBetween = false;
          for (Instruction *J = Load->getNextNode(); J != Store;
               J = J->getNextNode())
            if (auto *S = dyn_cast<StoreInst>(J))
              StoredBetween |= S->getPointerOperand() == Source;
          if (not StoredBetween)
            SelfCopies.push_back(Store);
        }
    for (StoreInst *Store : SelfCopies) {
      auto *Load = cast<LoadInst>(Store->getValueOperand());
      Store->eraseFromParent();
      if (Load->use_empty())
        Load->eraseFromParent();
    }
    Changed = true;
  }
  return Changed;
}

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <map>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"

using namespace llvm;

// A compiler moves a struct between memory locations a word at a time: rustc
// moves a returned Result from the slot the callee wrote into another stack
// slot, or into the caller's own return slot, with one load and one store per
// eight bytes, which the C printed as one line per word. This pass merges a
// run of such copies, from consecutive words of one place into consecutive
// words of another, into one memcpy of the bytes they cover.

namespace {

/// How many words a run copies before it becomes a memcpy
constexpr unsigned MinimumWords = 3;

/// An address as a base value and a constant offset from it
struct Address {
  Value *Base = nullptr;
  int64_t Offset = 0;
};

Address decompose(Value *Pointer) {
  using namespace PatternMatch;
  Value *Integer = nullptr;
  if (not match(Pointer, m_IntToPtr(m_Value(Integer))))
    return { Pointer, 0 };
  Value *Base = nullptr;
  ConstantInt *Offset = nullptr;
  if (match(Integer, m_Add(m_Value(Base), m_ConstantInt(Offset))))
    return { Base, Offset->getSExtValue() };
  return { Integer, 0 };
}

struct Copy {
  LoadInst *Load;
  StoreInst *Store;
  Address Source;
  Address Destination;
  uint64_t Size;
};

/// Whether \p I reads or writes memory
bool touchesMemory(const Instruction &I) {
  return I.mayReadOrWriteMemory();
}

Value *pointerAt(IRBuilder<> &B, const Address &A, Type *PointerType) {
  Value *Base = A.Base;
  if (Base->getType()->isPointerTy()) {
    if (A.Offset == 0)
      return Base;
    return B.CreateGEP(B.getInt8Ty(), Base, B.getInt64(A.Offset));
  }
  Value *Integer = A.Offset == 0 ?
                     Base :
                     B.CreateAdd(Base,
                                 ConstantInt::get(Base->getType(), A.Offset));
  return B.CreateIntToPtr(Integer, PointerType);
}

class MergeWordCopiesPass : public FunctionPass {
public:
  static char ID;
  MergeWordCopiesPass() : FunctionPass(ID) {}

  bool runOnFunction(Function &F) override {
    bool Changed = false;
    // A merge inserts instructions the block's positions do not know, so each
    // pass over a block merges one run
    for (BasicBlock &BB : F)
      while (runOnBlock(BB))
        Changed = true;
    return Changed;
  }

private:
  bool runOnBlock(BasicBlock &BB) {
    const DataLayout &DL = BB.getModule()->getDataLayout();

    // Each instruction's position, to check what lies between a run's ends
    DenseMap<Instruction *, unsigned> Position;
    unsigned Index = 0;
    for (Instruction &I : BB)
      Position[&I] = Index++;

    // The copies of the block, grouped by their bases and the distance
    // between source and destination
    std::map<std::tuple<Value *, Value *, int64_t>, SmallVector<Copy, 8>>
      Groups;
    for (Instruction &I : BB) {
      auto *Store = dyn_cast<StoreInst>(&I);
      if (Store == nullptr or not Store->isSimple())
        continue;
      auto *Load = dyn_cast<LoadInst>(Store->getValueOperand());
      if (Load == nullptr or not Load->isSimple() or Load->getParent() != &BB
          or not Load->hasOneUse()
          or not Load->getType()->isIntegerTy())
        continue;
      uint64_t Size = DL.getTypeStoreSize(Load->getType());
      Copy C{ Load,
              Store,
              decompose(Load->getPointerOperand()),
              decompose(Store->getPointerOperand()),
              Size };
      Groups[{ C.Destination.Base,
               C.Source.Base,
               C.Destination.Offset - C.Source.Offset }]
        .push_back(C);
    }

    for (auto &[Key, Copies] : Groups) {
      llvm::sort(Copies, [](const Copy &A, const Copy &B) {
        return A.Destination.Offset < B.Destination.Offset;
      });

      // Runs of copies whose destinations touch or overlap
      size_t Start = 0;
      while (Start < Copies.size()) {
        size_t End = Start + 1;
        int64_t RunEnd = Copies[Start].Destination.Offset + Copies[Start].Size;
        while (End < Copies.size()
               and Copies[End].Destination.Offset <= RunEnd) {
          RunEnd = std::max<int64_t>(RunEnd,
                                     Copies[End].Destination.Offset
                                       + Copies[End].Size);
          ++End;
        }
        if (End - Start >= MinimumWords
            and merge(ArrayRef(Copies).slice(Start, End - Start),
                      RunEnd,
                      Position))
          return true;
        Start = End;
      }
    }
    return false;
  }

  bool merge(ArrayRef<Copy> Run,
             int64_t RunEnd,
             const DenseMap<Instruction *, unsigned> &Position) {
    const Copy &First = Run.front();
    int64_t Begin = First.Destination.Offset;
    uint64_t Size = RunEnd - Begin;
    int64_t Delta = First.Destination.Offset - First.Source.Offset;

    // A copy within one place must not read what it writes
    if (First.Source.Base == First.Destination.Base
        and static_cast<uint64_t>(Delta < 0 ? -Delta : Delta) < Size)
      return false;

    // Nothing but the run's own loads and stores may touch memory between
    // its first load and its last store
    SmallPtrSet<Instruction *, 16> Members;
    unsigned Low = UINT_MAX, High = 0;
    StoreInst *Last = nullptr;
    for (const Copy &C : Run) {
      Members.insert(C.Load);
      Members.insert(C.Store);
      Low = std::min({ Low, Position.lookup(C.Load), Position.lookup(C.Store) });
      if (Position.lookup(C.Store) >= High) {
        High = Position.lookup(C.Store);
        Last = C.Store;
      }
    }
    for (Instruction *I = First.Load->getParent()->getFirstNonPHI(); I;
         I = I->getNextNode()) {
      unsigned P = Position.lookup(I);
      if (P > High)
        break;
      if (P >= Low and touchesMemory(*I) and not Members.contains(I))
        return false;
    }

    IRBuilder<> B(Last);
    Type *PointerType = First.Store->getPointerOperand()->getType();
    Address Source{ First.Source.Base, First.Source.Offset };
    Value *Destination = pointerAt(B, First.Destination, PointerType);
    B.CreateMemCpy(Destination,
                   MaybeAlign(1),
                   pointerAt(B, Source, PointerType),
                   MaybeAlign(1),
                   Size);
    for (const Copy &C : Run) {
      C.Store->eraseFromParent();
      C.Load->eraseFromParent();
    }
    return true;
  }
};

} // namespace

char MergeWordCopiesPass::ID = 0;
static RegisterPass<MergeWordCopiesPass>
  X("merge-word-copies",
    "Merges runs of word-sized copies between two places into one memcpy",
    false,
    false);

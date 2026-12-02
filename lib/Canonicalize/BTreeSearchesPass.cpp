//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <array>
#include <functional>
#include <optional>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Metadata.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Pass.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Transforms/Utils/Local.h"

#include "revng/Support/Debug.h"

using namespace llvm;
using namespace llvm::PatternMatch;

// A search in a Rust BTreeMap with 64-bit keys walks from the root down: in
// each node it scans the keys in order until one is not less than the key
// searched, stops if it is equal, and otherwise goes down the edge before it,
// or ends at a leaf. C printed each search as two nested loops of offsets and
// counters, three per lookup in a function such as
// hip3_asset_at_open_interest_cap.
//
// This pass replaces each such loop nest with a call
//   btree_search_u64(root, height, key, len_offset, keys_offset, edges_offset)
// (btree_search_i64 for signed keys) returning
//   { found, node, height, index }:
// the node holding the key and its index, or the leaf where the search ended
// and the index where the key would go, with height 0. A node holds its key
// count as 16 bits at len_offset, its keys as 64-bit values from keys_offset,
// and, above the leaves, its children's addresses from edges_offset.
//
// The shape matched, with node and height carried by the outer loop, beside
// which it may carry other counters changing by a constant per level:
//   Outer: len = load i16 (node + len_offset)
//   Inner: i from 0; exits when i == len, or through a counter going down
//          by 8 from 8 * len, to Descend with index len
//   Body:  key_i = load i64 (node + keys_offset + 8 * i); i + 1;
//          key_i < key continues the scan; key_i > key goes to Descend with
//          index i; equal leaves to Found; the comparisons may be in either
//          order, over one or two branches
//   Descend: height == 0 leaves to NotFound, else
//            node = load i64 (node + edges_offset + 8 * index) back to Outer
// After the call, a load or store at a slot of the node it returns, at
// node + offset + stride * index, takes its address from
// btree_slot(node, index, offset, stride).
//
// The loop nest may only load. After it, values computed from node, height,
// the index, the counters and what the nest loaded may be used, which are
// computed again from the call's results; so may a value the descent takes
// from the end of a node's keys or from a greater key, chosen by whether the
// index is the node's key count.

static Logger Log("btree-searches");

namespace {

enum Outcome : unsigned { Less, Equal, Greater };

/// Whether \p Predicate holds of a and b when a compares to b as \p O
bool holds(ICmpInst::Predicate Predicate, Outcome O) {
  switch (ICmpInst::getUnsignedPredicate(Predicate)) {
  case ICmpInst::ICMP_EQ:
    return O == Equal;
  case ICmpInst::ICMP_NE:
    return O != Equal;
  case ICmpInst::ICMP_ULT:
    return O == Less;
  case ICmpInst::ICMP_ULE:
    return O != Greater;
  case ICmpInst::ICMP_UGT:
    return O == Greater;
  case ICmpInst::ICMP_UGE:
    return O != Less;
  default:
    return false;
  }
}

/// V as a sum of values times constants plus a constant
struct Linear {
  DenseMap<Value *, int64_t> Terms;
  int64_t Constant = 0;

  void add(const Linear &Other, int64_t Scale) {
    for (auto [V, K] : Other.Terms)
      if ((Terms[V] += K * Scale) == 0)
        Terms.erase(V);
    Constant += Other.Constant * Scale;
  }

  /// Whether the terms are exactly \p Expected
  bool is(std::initializer_list<std::pair<Value *, int64_t>> Expected) const {
    if (Terms.size() != Expected.size())
      return false;
    for (auto [V, K] : Expected)
      if (Terms.lookup(V) != K)
        return false;
    return true;
  }
};

/// A zero-extended 16-bit value times at most 2^15, which cannot overflow 32
/// bits, as the value and the factor
std::optional<std::pair<Value *, int64_t>> scaledShort(Value *V) {
  Value *X = nullptr;
  const APInt *K = nullptr;
  int64_t Scale = 1;
  if (match(V, m_Shl(m_Value(X), m_APInt(K))) and K->ult(16))
    Scale = int64_t(1) << K->getZExtValue();
  else if (match(V, m_Mul(m_Value(X), m_APInt(K))) and K->ule(1 << 15))
    Scale = K->getSExtValue();
  else
    X = V;
  Value *Short = nullptr;
  if (not match(X, m_ZExt(m_Value(Short)))
      or Short->getType()->getScalarSizeInBits() > 16)
    return std::nullopt;
  return std::pair{ Short, Scale };
}

Linear decompose(Value *V, unsigned Depth = 0) {
  Linear Result;
  const APInt *K = nullptr;
  Value *X = nullptr, *Y = nullptr;
  if (auto *C = dyn_cast<ConstantInt>(V)) {
    Result.Constant = C->getSExtValue();
  } else if (Depth > 8) {
    Result.Terms[V] = 1;
  } else if (match(V, m_IntToPtr(m_Value(X)))
             or match(V, m_PtrToInt(m_Value(X)))) {
    return decompose(X, Depth + 1);
  } else if (match(V, m_Add(m_Value(X), m_Value(Y)))) {
    Result.add(decompose(X, Depth + 1), 1);
    Result.add(decompose(Y, Depth + 1), 1);
  } else if (match(V, m_Sub(m_Value(X), m_Value(Y)))) {
    Result.add(decompose(X, Depth + 1), 1);
    Result.add(decompose(Y, Depth + 1), -1);
  } else if (match(V, m_Shl(m_Value(X), m_APInt(K))) and K->ult(62)) {
    Result.add(decompose(X, Depth + 1), int64_t(1) << K->getZExtValue());
  } else if (match(V, m_Mul(m_Value(X), m_APInt(K)))) {
    Result.add(decompose(X, Depth + 1), K->getSExtValue());
  } else if (match(V, m_ZExt(m_Value(X)))) {
    // Only where the narrow value cannot have wrapped: a 16-bit value, so the
    // terms count the zero-extended value itself
    if (X->getType()->getScalarSizeInBits() <= 16) {
      Result.Terms[X] = 1;
    } else if (auto Scaled = scaledShort(X)) {
      Result.Terms[Scaled->first] = Scaled->second;
    } else {
      Result.Terms[V] = 1;
    }
  } else {
    Result.Terms[V] = 1;
  }
  return Result;
}

/// The value \p V without zero extensions
Value *stripZExt(Value *V) {
  Value *X = nullptr;
  while (match(V, m_ZExt(m_Value(X))))
    V = X;
  return V;
}

/// \p V if it is a plain load of a \p T, or nullptr
LoadInst *plainLoad(Value *V, Type *T) {
  auto *Load = dyn_cast<LoadInst>(V);
  if (not Load or not Load->isSimple() or Load->getType() != T)
    return nullptr;
  return Load;
}

/// Whether \p Condition is true exactly when \p V is zero: V == 0, or
/// V + K == K
bool isZeroTest(Value *Condition, Value *V, bool &WhenTrue) {
  ICmpInst::Predicate Predicate;
  Value *L = nullptr;
  const APInt *R = nullptr;
  if (not match(Condition, m_ICmp(Predicate, m_Value(L), m_APInt(R)))
      or not ICmpInst::isEquality(Predicate))
    return false;
  Linear Left = decompose(L);
  if (not Left.is({ { V, 1 } }) or Left.Constant != R->getSExtValue())
    return false;
  WhenTrue = Predicate == ICmpInst::ICMP_EQ;
  return true;
}

/// The block \p From leads to through blocks that only branch on, and the
/// last block before it, or nullptr
BasicBlock *through(BasicBlock *From, BasicBlock *&Last) {
  Last = nullptr;
  for (unsigned I = 0; I < 4; ++I) {
    auto *Br = dyn_cast<BranchInst>(From->getTerminator());
    if (not Br or Br->isConditional())
      return From;
    // A block of its own that only branches, besides values it passes on
    for (Instruction &Inst : *From)
      if (&Inst != Br and not isa<PHINode, CastInst>(Inst))
        return From;
    Last = From;
    From = Br->getSuccessor(0);
  }
  return nullptr;
}

struct Search {
  BasicBlock *Entry = nullptr;
  BasicBlock *Found = nullptr;
  BasicBlock *NotFound = nullptr;
  BasicBlock *FoundFrom = nullptr;
  BasicBlock *NotFoundFrom = nullptr;
  /// When the leaf test is on each path out of the scan, the one after a
  /// greater key; NotFoundFrom is then the one at the end of the keys
  BasicBlock *NotFoundFromGreater = nullptr;
  Value *Root = nullptr;
  Value *Height0 = nullptr;
  Value *Key = nullptr;
  bool Signed = false;
  int64_t LenOffset = 0, KeysOffset = 0, EdgesOffset = 0;
  PHINode *Node = nullptr;
  PHINode *Height = nullptr;
  PHINode *Index = nullptr;
  PHINode *DescendIndex = nullptr;
  /// The block choosing the edge, and its predecessors at the end of a node's
  /// keys and at a greater key
  BasicBlock *Descend = nullptr;
  BasicBlock *FromEnd = nullptr;
  BasicBlock *FromGreater = nullptr;
  /// The node's key count
  LoadInst *Len = nullptr;
  /// The outer loop's other counters, with their steps per level
  SmallVector<std::pair<PHINode *, int64_t>, 2> Counters;
};

/// No match, logged with the check that failed
std::nullopt_t reject(Loop *Outer, unsigned Check) {
  revng_log(Log,
            "No search at " << Outer->getHeader()->getName() << ": check "
                            << Check);
  return std::nullopt;
}

std::optional<Search> matchSearch(Loop *Outer) {
  if (Outer->getSubLoops().size() != 1)
    return reject(Outer, 1);
  Loop *Inner = Outer->getSubLoops()[0];
  if (not Inner->getSubLoops().empty())
    return reject(Outer, 2);

  Search S;
  BasicBlock *Head = Outer->getHeader();
  BasicBlock *Child = Outer->getLoopLatch();
  S.Entry = Outer->getLoopPredecessor();
  if (not Child or not S.Entry)
    return reject(Outer, 3);
  auto *EntryBr = dyn_cast<BranchInst>(S.Entry->getTerminator());
  if (not EntryBr or EntryBr->isConditional())
    return reject(Outer, 4);

  // The loop nest only computes and loads
  for (BasicBlock *BB : Outer->blocks())
    for (Instruction &I : *BB)
      if (I.mayHaveSideEffects()
          or (isa<LoadInst>(I) and not cast<LoadInst>(I).isSimple()))
        return reject(Outer, 5);

  // Outer: the node, loaded from the parent, and counters changing by a
  // constant per level, one of which is the height
  for (PHINode &Phi : Head->phis()) {
    if (not Phi.getType()->isIntegerTy(64))
      return reject(Outer, 6);
    if (isa<LoadInst>(Phi.getIncomingValueForBlock(Child))) {
      if (S.Node)
        return reject(Outer, 7);
      S.Node = &Phi;
      continue;
    }
    Linear Step = decompose(Phi.getIncomingValueForBlock(Child));
    if (not Step.is({ { &Phi, 1 } }) or Step.Constant == 0)
      return reject(Outer, 8);
    S.Counters.push_back({ &Phi, Step.Constant });
  }
  if (not S.Node)
    return reject(Outer, 7);
  S.Root = S.Node->getIncomingValueForBlock(S.Entry);

  // The key count
  LoadInst *Len = nullptr;
  for (Instruction &I : *Head)
    if (auto *Load = plainLoad(&I, Type::getInt16Ty(I.getContext()))) {
      Linear Address = decompose(Load->getPointerOperand());
      if (Address.is({ { S.Node, 1 } })) {
        Len = Load;
        S.LenOffset = Address.Constant;
      }
    }
  if (not Len)
    return reject(Outer, 9);

  // Inner: the scan, whose header tests for the end of the keys and whose
  // body compares one key, in one or two blocks
  BasicBlock *Scan = Inner->getHeader();
  BasicBlock *Latch = Inner->getLoopLatch();
  BasicBlock *ScanEntry = Inner->getLoopPredecessor();
  auto *ScanBr = dyn_cast<BranchInst>(Scan->getTerminator());
  if (not Latch or not ScanEntry or not ScanBr or not ScanBr->isConditional())
    return reject(Outer, 10);
  BasicBlock *Body = nullptr, *AtEnd = nullptr;
  for (BasicBlock *Successor : ScanBr->successors())
    (Inner->contains(Successor) ? Body : AtEnd) = Successor;
  auto *BodyBr = Body ? dyn_cast<BranchInst>(Body->getTerminator()) : nullptr;
  if (not AtEnd or not BodyBr or not BodyBr->isConditional())
    return reject(Outer, 11);

  // The key compared, i the index it is read at
  ICmpInst::Predicate Predicate;
  Value *KeyI = nullptr;
  if (not match(BodyBr->getCondition(),
                m_ICmp(Predicate, m_Value(KeyI), m_Value(S.Key))))
    return reject(Outer, 12);
  auto Inside = [&](Value *V) {
    auto *I = dyn_cast<Instruction>(V);
    return I and Outer->contains(I);
  };
  if (Inside(S.Key))
    std::swap(KeyI, S.Key);
  if (Inside(S.Key))
    return reject(Outer, 13);
  auto *KeyLoad = plainLoad(KeyI, Type::getInt64Ty(Body->getContext()));
  if (not KeyLoad or KeyLoad->getParent() != Body)
    return reject(Outer, 15);
  Linear KeyAddress = decompose(KeyLoad->getPointerOperand());
  for (auto [V, K] : KeyAddress.Terms)
    if (V != S.Node and K == 8)
      S.Index = dyn_cast<PHINode>(V);
  if (not S.Index or S.Index->getParent() != Scan
      or not KeyAddress.is({ { S.Node, 1 }, { S.Index, 8 } }))
    return reject(Outer, 16);
  S.KeysOffset = KeyAddress.Constant;
  auto *Zero = dyn_cast<ConstantInt>(S.Index->getIncomingValueForBlock(ScanEntry));
  Linear Next = decompose(S.Index->getIncomingValueForBlock(Latch));
  if (not Zero or not Zero->isZero() or not Next.is({ { S.Index, 1 } })
      or Next.Constant != 1)
    return reject(Outer, 17);

  // Where each outcome of comparing the key read with the key searched goes,
  // through the body's branch and possibly a second one on the same keys, in
  // either order: less scans on, equal is found, greater descends
  std::optional<bool> Signed;
  auto Holds = [&](BranchInst *Br, Outcome O) -> std::optional<bool> {
    ICmpInst::Predicate P;
    Value *L = nullptr, *R = nullptr;
    if (not Br->isConditional()
        or not match(Br->getCondition(), m_ICmp(P, m_Value(L), m_Value(R))))
      return std::nullopt;
    if (L == S.Key and R == KeyLoad)
      P = ICmpInst::getSwappedPredicate(P);
    else if (L != KeyLoad or R != S.Key)
      return std::nullopt;
    if (ICmpInst::isRelational(P)) {
      if (Signed and *Signed != ICmpInst::isSigned(P))
        return std::nullopt;
      Signed = ICmpInst::isSigned(P);
    }
    return holds(P, O);
  };
  std::array<BasicBlock *, 3> To{}, From{};
  for (Outcome O : { Less, Equal, Greater }) {
    BranchInst *Br = BodyBr;
    auto H = Holds(Br, O);
    if (not H)
      return reject(Outer, 18);
    BasicBlock *Next = Br->getSuccessor(*H ? 0 : 1);
    auto *NextBr = dyn_cast<BranchInst>(Next->getTerminator());
    if (Next != Scan and Outer->contains(Next)
        and Next->getSinglePredecessor() == Body and NextBr
        and Holds(NextBr, O)) {
      Br = NextBr;
      Next = Br->getSuccessor(*Holds(Br, O) ? 0 : 1);
    }
    To[O] = Next;
    From[O] = Br->getParent();
  }
  S.Signed = Signed.value_or(false);
  if (To[Less] != Scan)
    return reject(Outer, 19);
  if (not Outer->contains(To[Greater]) or Inner->contains(To[Greater]))
    return reject(Outer, 20);
  S.Found = To[Equal];
  S.FoundFrom = From[Equal];
  if (Outer->contains(S.Found))
    return reject(Outer, 21);

  // The scan ends at the key count: i == len, or a counter from 8 * len
  // going down by 8 reaching zero
  bool Ends = false, WhenTrue = false;
  Value *A = nullptr, *B = nullptr;
  if (match(ScanBr->getCondition(), m_ICmp(Predicate, m_Value(A), m_Value(B)))
      and Predicate == ICmpInst::ICMP_EQ) {
    if (stripZExt(A) == S.Index)
      std::swap(A, B);
    Ends = B == S.Index and stripZExt(A) == Len;
    WhenTrue = true;
  }
  for (PHINode &Counter : Scan->phis()) {
    if (Ends or &Counter == S.Index
        or not isZeroTest(ScanBr->getCondition(), &Counter, WhenTrue))
      continue;
    Linear Start = decompose(Counter.getIncomingValueForBlock(ScanEntry));
    Linear Step = decompose(Counter.getIncomingValueForBlock(Latch));
    Ends = Start.is({ { Len, 8 } }) and Start.Constant == 0
           and Step.is({ { &Counter, 1 } }) and Step.Constant == -8;
  }
  if (not Ends)
    return reject(Outer, 23);
  if (ScanBr->getSuccessor(WhenTrue ? 0 : 1) != AtEnd)
    return reject(Outer, 24);

  // Descend, with the index from the end of the scan or from a greater key:
  // either one block tests for a leaf and chooses the index, or each path out
  // of the scan tests for a leaf and the child block chooses the index
  BasicBlock *FromEnd = nullptr, *FromGreater = nullptr;
  BasicBlock *AfterEnd = through(AtEnd, FromEnd);
  BasicBlock *AfterGreater = through(To[Greater], FromGreater);
  if (not AfterEnd or not AfterGreater)
    return reject(Outer, 25);
  auto LeafTest = [&](BasicBlock *BB, BasicBlock *&Leaf, BasicBlock *&Next) {
    auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
    if (not Br or not Br->isConditional())
      return false;
    for (auto [Counter, Step] : S.Counters) {
      bool WhenZero = false;
      if (Step == -1 and isZeroTest(Br->getCondition(), Counter, WhenZero)
          and (not S.Height or S.Height == Counter)) {
        S.Height = Counter;
        Leaf = Br->getSuccessor(WhenZero ? 0 : 1);
        Next = Br->getSuccessor(WhenZero ? 1 : 0);
        return true;
      }
    }
    return false;
  };
  BasicBlock *Descend = nullptr;
  BasicBlock *AfterLeaf = nullptr;
  if (AfterEnd == AfterGreater) {
    Descend = AfterEnd;
    if (not FromEnd)
      FromEnd = Scan;
    if (not FromGreater)
      FromGreater = From[Greater];
    if (not LeafTest(Descend, S.NotFound, AfterLeaf))
      return reject(Outer, 28);
    S.NotFoundFrom = Descend;
  } else {
    BasicBlock *LeafAtGreater = nullptr, *NextAtGreater = nullptr;
    if (not LeafTest(AfterEnd, S.NotFound, AfterLeaf)
        or not LeafTest(AfterGreater, LeafAtGreater, NextAtGreater)
        or LeafAtGreater != S.NotFound or NextAtGreater != AfterLeaf)
      return reject(Outer, 28);
    Descend = AfterLeaf;
    FromEnd = AfterEnd;
    FromGreater = AfterGreater;
    S.NotFoundFrom = AfterEnd;
    S.NotFoundFromGreater = AfterGreater;
  }
  for (PHINode &Phi : Descend->phis()) {
    if (Phi.getNumIncomingValues() != 2)
      return reject(Outer, 26);
    Value *AtEndValue = Phi.getIncomingValueForBlock(FromEnd);
    if (AtEndValue and stripZExt(AtEndValue) == Len
        and Phi.getIncomingValueForBlock(FromGreater) == S.Index)
      S.DescendIndex = &Phi;
  }
  if (not S.DescendIndex)
    return reject(Outer, 27);
  S.Descend = Descend;
  S.FromEnd = FromEnd;
  S.FromGreater = FromGreater;
  S.Len = Len;
  S.Height0 = S.Height->getIncomingValueForBlock(S.Entry);
  if ((S.NotFoundFromGreater ? Descend : AfterLeaf) != Child
      or Outer->contains(S.NotFound))
    return reject(Outer, 29);

  // Child: the edge at the index
  auto *Edge = cast<LoadInst>(S.Node->getIncomingValueForBlock(Child));
  Linear EdgeAddress = decompose(Edge->getPointerOperand());
  if (Edge->getParent() != Child or not Edge->getType()->isIntegerTy(64)
      or not EdgeAddress.is({ { S.Node, 1 }, { S.DescendIndex, 8 } }))
    return reject(Outer, 30);
  S.EdgesOffset = EdgeAddress.Constant;

  // Nothing else leaves the loop nest
  for (BasicBlock *BB : Outer->blocks())
    for (BasicBlock *Successor : successors(BB))
      if (not Outer->contains(Successor) and Successor != S.Found
          and Successor != S.NotFound)
        return reject(Outer, 31);
  return S;
}

Function *searchFunction(Module *M, bool Signed) {
  StringRef Name = Signed ? "btree_search_i64" : "btree_search_u64";
  if (Function *F = M->getFunction(Name))
    return F;
  auto *I64 = Type::getInt64Ty(M->getContext());
  auto *Result = StructType::get(M->getContext(), { I64, I64, I64, I64 });
  auto *Type = FunctionType::get(Result,
                                 { I64, I64, I64, I64, I64, I64 },
                                 false);
  auto *F = Function::Create(Type, GlobalValue::ExternalLinkage, Name, M);
  // The C reads result.found, .node, .height and .index
  LLVMContext &Context = M->getContext();
  F->setMetadata("revng.return-field-names",
                 MDTuple::get(Context,
                              { MDString::get(Context, "found"),
                                MDString::get(Context, "node"),
                                MDString::get(Context, "height"),
                                MDString::get(Context, "index") }));
  F->setOnlyReadsMemory();
  F->setWillReturn();
  F->setDoesNotThrow();
  return F;
}

/// Replace the loop nest with the call, or leave it if a value it computes
/// other than node, height and index is used after it
bool replace(Loop *Outer, const Search &S) {
  BasicBlock *Search = BasicBlock::Create(S.Entry->getContext(),
                                          "btree_search",
                                          S.Entry->getParent(),
                                          Outer->getHeader());
  IRBuilder<> Builder(Search);
  Builder.SetCurrentDebugLocation(S.Entry->getTerminator()->getDebugLoc());
  auto *I64 = Builder.getInt64Ty();
  Function *Callee = searchFunction(S.Entry->getModule(), S.Signed);
  Value *Result = Builder.CreateCall(Callee,
                                     { S.Root,
                                       S.Height0,
                                       S.Key,
                                       ConstantInt::getSigned(I64, S.LenOffset),
                                       ConstantInt::getSigned(I64,
                                                              S.KeysOffset),
                                       ConstantInt::getSigned(I64,
                                                              S.EdgesOffset) });
  Value *Found = Builder.CreateExtractValue(Result, 0);
  Value *Node = Builder.CreateExtractValue(Result, 1);
  Value *Height = Builder.CreateExtractValue(Result, 2);
  Value *Index = Builder.CreateExtractValue(Result, 3);
  Value *IsFound = Builder.CreateICmpNE(Found, ConstantInt::get(I64, 0));
  // Both may lead to one block, which chooses its values by the result
  if (S.Found == S.NotFound)
    Builder.CreateBr(S.Found);
  else
    Builder.CreateCondBr(IsFound, S.Found, S.NotFound);

  DenseMap<Value *, Value *> Map = { { S.Node, Node },
                                     { S.Height, Height },
                                     { S.Index, Index },
                                     { S.DescendIndex, Index } };
  // A counter has changed by its step once per level gone down
  Builder.SetInsertPoint(Search->getTerminator());
  Value *Levels = Builder.CreateSub(S.Height0, Height);
  for (auto [Counter, Step] : S.Counters)
    if (Counter != S.Height)
      Map[Counter] = Builder.CreateAdd(Counter->getIncomingValueForBlock(S.Entry),
                                       Builder.CreateMul(Levels,
                                                         ConstantInt::getSigned(I64,
                                                                                Step)));

  // The value V has after the loop nest: computations of the values above are
  // computed again after the call
  std::function<Value *(Value *)> Mapped;

  // Of a value at the end of the keys and one after a greater key, the one the
  // search ended with: it ended at the end of the keys exactly when the index
  // is the node's key count
  Value *Ended = nullptr;
  auto ByEnd = [&](Value *AtEnd, Value *AtGreater) -> Value * {
    AtEnd = Mapped(AtEnd);
    AtGreater = Mapped(AtGreater);
    if (not AtEnd or not AtGreater)
      return nullptr;
    if (not Ended) {
      Value *Len = Mapped(S.Len);
      if (not Len)
        return nullptr;
      Builder.SetInsertPoint(Search->getTerminator());
      Ended = Builder.CreateICmpEQ(Index, Builder.CreateZExt(Len, I64));
    }
    Builder.SetInsertPoint(Search->getTerminator());
    return Builder.CreateSelect(Ended, AtEnd, AtGreater);
  };

  // What a not-found exit's PHINode receives from the loop nest, each once
  DenseMap<PHINode *, Value *> NotFoundValues;
  auto NotFoundValue = [&](PHINode &Phi) -> Value * {
    if (Value *Known = NotFoundValues.lookup(&Phi))
      return Known;
    Value *AtEnd = Phi.getIncomingValueForBlock(S.NotFoundFrom);
    Value *V = S.NotFoundFromGreater ?
                 ByEnd(AtEnd,
                       Phi.getIncomingValueForBlock(S.NotFoundFromGreater)) :
                 Mapped(AtEnd);
    return V ? NotFoundValues[&Phi] = V : nullptr;
  };

  Mapped = [&](Value *V) -> Value * {
    auto *I = dyn_cast<Instruction>(V);
    if (not I or not Outer->contains(I))
      return V;
    if (Value *Known = Map.lookup(V))
      return Known;

    // A value the block choosing the edge takes from the end of the keys or
    // from a greater key, as a register left from the scan: the scan ended at
    // the end of the keys exactly when the index is the node's key count
    if (auto *Phi = dyn_cast<PHINode>(I); Phi and Phi->getParent() == S.Descend) {
      Value *Chosen = ByEnd(Phi->getIncomingValueForBlock(S.FromEnd),
                            Phi->getIncomingValueForBlock(S.FromGreater));
      return Chosen ? Map[V] = Chosen : nullptr;
    }

    // The loop nest only loads, so a value it loaded is the same loaded again
    // after the call, and so is what it computed from such values
    if (not isa<BinaryOperator, CastInst, CmpInst, SelectInst, LoadInst>(I))
      return nullptr;
    Instruction *Copy = I->clone();
    for (Use &Operand : Copy->operands()) {
      Value *New = Mapped(Operand.get());
      if (not New) {
        Copy->deleteValue();
        return nullptr;
      }
      Operand.set(New);
    }
    Copy->insertBefore(Search->getTerminator());
    return Map[V] = Copy;
  };

  // Check every use first, then rewrite
  SmallVector<Use *, 16> Outside;
  for (BasicBlock *BB : Outer->blocks())
    for (Instruction &I : *BB)
      for (Use &U : I.uses()) {
        auto *User = cast<Instruction>(U.getUser());
        if (Outer->contains(User))
          continue;
        if (auto *Phi = dyn_cast<PHINode>(User);
            Phi and Outer->contains(Phi->getIncomingBlock(U))
            and Phi->getIncomingBlock(U) != S.FoundFrom
            and Phi->getIncomingBlock(U) != S.NotFoundFrom
            and Phi->getIncomingBlock(U) != S.NotFoundFromGreater)
          continue;
        if (not Mapped(&I)) {
          revng_log(Log,
                    "Search at " << Outer->getHeader()->getName()
                                 << " left: " << I.getName()
                                 << " is used after it");
          Search->eraseFromParent();
          return false;
        }
        Outside.push_back(&U);
      }
  for (PHINode &Phi : S.Found->phis())
    if (not Mapped(Phi.getIncomingValueForBlock(S.FoundFrom))) {
      Search->eraseFromParent();
      return false;
    }
  for (PHINode &Phi : S.NotFound->phis())
    if (not NotFoundValue(Phi)) {
      Search->eraseFromParent();
      return false;
    }

  // A PHINode gets an entry from the call's block; its entries from the loop
  // nest go with the nest's blocks, which become unreachable
  auto FromSearch = [&](PHINode &Phi, Value *V) {
    Phi.addIncoming(V, Search);
  };

  for (Use *U : Outside)
    U->set(Mapped(U->get()));
  if (S.Found == S.NotFound) {
    for (PHINode &Phi : S.Found->phis()) {
      Value *IfFound = Mapped(Phi.getIncomingValueForBlock(S.FoundFrom));
      Value *IfNot = NotFoundValue(Phi);
      Builder.SetInsertPoint(Search->getTerminator());
      FromSearch(Phi, Builder.CreateSelect(IsFound, IfFound, IfNot));
    }
  } else {
    // Computed first, as an entry added to one exit's PHINodes is no use of
    // the nest's values but the values read are
    SmallVector<std::pair<PHINode *, Value *>, 8> Entries;
    for (PHINode &Phi : S.Found->phis())
      Entries.push_back({ &Phi,
                          Mapped(Phi.getIncomingValueForBlock(S.FoundFrom)) });
    for (PHINode &Phi : S.NotFound->phis())
      Entries.push_back({ &Phi, NotFoundValue(Phi) });
    for (auto [Phi, V] : Entries)
      FromSearch(*Phi, V);
  }
  S.Entry->getTerminator()->replaceSuccessorWith(Outer->getHeader(), Search);
  return true;
}

/// The helper returning the address of a slot of a node a search returned
Function *slotFunction(Module *M) {
  if (Function *F = M->getFunction("btree_slot"))
    return F;
  auto *I64 = Type::getInt64Ty(M->getContext());
  auto *Type = FunctionType::get(I64, { I64, I64, I64, I64 }, false);
  auto *F = Function::Create(Type,
                             GlobalValue::ExternalLinkage,
                             "btree_slot",
                             M);
  F->setDoesNotAccessMemory();
  F->setWillReturn();
  F->setDoesNotThrow();
  return F;
}

/// Loads and stores at node + offset + stride * index, the node and the index
/// a search's call returned, as a key's or a value's slot, take their address
/// from btree_slot(node, index, offset, stride), so the C names the slot
bool nameSlots(Function &F) {
  // The node and index fields of each search's result
  DenseMap<Value *, std::pair<CallInst *, unsigned>> Fields;
  for (Instruction &I : instructions(F))
    if (auto *Extract = dyn_cast<ExtractValueInst>(&I))
      if (auto *Call = dyn_cast<CallInst>(Extract->getAggregateOperand()))
        if (Function *Callee = Call->getCalledFunction();
            Callee and Callee->getName().starts_with("btree_search_")
            and Extract->getNumIndices() == 1)
          Fields[Extract] = { Call, Extract->getIndices()[0] };

  bool Changed = false;
  for (Instruction &I : llvm::make_early_inc_range(instructions(F))) {
    Value *Pointer = nullptr;
    if (auto *Load = dyn_cast<LoadInst>(&I))
      Pointer = Load->getPointerOperand();
    else if (auto *Store = dyn_cast<StoreInst>(&I))
      Pointer = Store->getPointerOperand();
    if (not Pointer or not isa<IntToPtrInst>(Pointer))
      continue;
    Linear Address = decompose(Pointer);
    if (Address.Terms.size() != 2)
      continue;
    Value *Node = nullptr, *Index = nullptr;
    int64_t Stride = 0;
    CallInst *Search = nullptr;
    for (auto [V, K] : Address.Terms) {
      auto It = Fields.find(V);
      if (It == Fields.end() or (Search and Search != It->second.first))
        break;
      Search = It->second.first;
      if (It->second.second == 1 and K == 1)
        Node = V;
      else if (It->second.second == 3 and K > 0)
        Index = V, Stride = K;
    }
    if (not Node or not Index)
      continue;
    IRBuilder<> Builder(&I);
    auto *I64 = Builder.getInt64Ty();
    Value *Slot = Builder.CreateCall(slotFunction(F.getParent()),
                                     { Node,
                                       Index,
                                       ConstantInt::getSigned(I64,
                                                              Address.Constant),
                                       ConstantInt::get(I64, Stride) });
    I.replaceUsesOfWith(Pointer,
                        Builder.CreateIntToPtr(Slot, Pointer->getType()));
    Changed = true;
  }
  return Changed;
}

class BTreeSearchesPass : public FunctionPass {
public:
  static char ID;
  BTreeSearchesPass() : FunctionPass(ID) {}

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<LoopInfoWrapperPass>();
  }

  bool runOnFunction(Function &F) override {
    LoopInfo &LI = getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
    SmallVector<std::pair<Loop *, Search>, 4> Searches;
    for (Loop *L : LI.getLoopsInPreorder())
      if (auto S = matchSearch(L))
        Searches.push_back({ L, *S });
    bool Changed = false;
    for (auto &[L, S] : Searches)
      Changed |= replace(L, S);
    if (Changed) {
      removeUnreachableBlocks(F);
      nameSlots(F);
    }
    return Changed;
  }
};

} // namespace

char BTreeSearchesPass::ID = 0;
static RegisterPass<BTreeSearchesPass>
  X("btree-searches",
    "Replaces the loop nests searching a BTreeMap with a call",
    false,
    false);

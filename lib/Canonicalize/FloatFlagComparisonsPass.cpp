//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <optional>

#include "llvm/ADT/DenseMap.h"
#include "llvm/ADT/SetVector.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/IR/Constants.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IRBuilder.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/Support/ModRef.h"
#include "llvm/Pass.h"

#include "revng/Support/Assert.h"
#include "revng/Support/IRHelpers.h"

using namespace llvm;

// x86's comisd, ucomisd, comiss and ucomiss set the flags from a comparison of
// two floats: QEMU's helpers call softfloat's float64_compare(_quiet) or
// float32_compare(_quiet), which return -1 for less, 0 for equal, 1 for greater
// and 2 for unordered, and read the flags from the table comis_eflags at that
// result plus one. A conditional jump or set then tests a mask of the flags, so
// the C read `(lookup_comis_eflags(float64_compare_quiet(a, b) + 1) & 0x41)`
// for `a > b`.
//
// This pass evaluates each integer value computed from one such result alone
// for each of the four outcomes. A value that takes at most two values, such as
// a test of the flags or the carry flag shifted into a sign bit, becomes the
// comparison of the two floats that tells them apart, or a select on it. The
// comparison is built from softfloat's lt, le, eq_quiet and unordered_quiet,
// which later become C's `<`, `<=` and `==`, and it is exact, unordered operands
// included. The comparison call goes away with its last use, dropping the
// floating point exception flags it sets, which the C does not show.

namespace {

// comis_eflags in QEMU's target/i386/ops_sse.h: CC_C, CC_Z, 0, and
// CC_Z | CC_P | CC_C, for less, equal, greater and unordered
constexpr uint64_t ComisFlags[] = { 0x1, 0x40, 0x0, 0x45 };
constexpr llvm::StringRef ComisLookup = "lookup_comis_eflags";

enum Outcome : unsigned { Less, Equal, Greater, Unordered };
constexpr int64_t OutcomeResult[] = { -1, 0, 1, 2 };

// The softfloat prefix of a call to a three-way float comparison, such as
// "float64" for float64_compare_quiet
std::optional<llvm::StringRef> comparisonPrefix(const Value *V) {
  auto *Call = dyn_cast<CallInst>(V);
  if (not Call)
    return std::nullopt;
  const Function *Callee = getCallee(Call);
  if (not Callee or Call->arg_size() != 3)
    return std::nullopt;
  llvm::StringRef Name = Callee->getName();
  for (llvm::StringRef Prefix : { "float32", "float64" })
    if (Name == (Prefix + "_compare").str()
        or Name == (Prefix + "_compare_quiet").str())
      return Prefix;
  return std::nullopt;
}

// The value of an integer expression for one outcome of its single three-way
// comparison
class Evaluator {
  CallInst *Comparison = nullptr;
  DenseMap<Value *, std::optional<APInt>> Known[4];

public:
  CallInst *comparison() const { return Comparison; }

  std::optional<APInt> evaluate(Value *V, Outcome O) {
    if (not V->getType()->isIntegerTy())
      return std::nullopt;
    if (auto It = Known[O].find(V); It != Known[O].end())
      return It->second;
    // A placeholder ends a cycle, which unreachable code can hold
    Known[O][V] = std::nullopt;
    std::optional<APInt> Result = compute(V, O);
    Known[O][V] = Result;
    return Result;
  }

private:
  std::optional<APInt> compute(Value *V, Outcome O) {
    if (auto *C = dyn_cast<ConstantInt>(V))
      return C->getValue();

    auto *I = dyn_cast<Instruction>(V);
    if (not I)
      return std::nullopt;

    if (comparisonPrefix(I)) {
      if (Comparison and Comparison != I)
        return std::nullopt;
      Comparison = cast<CallInst>(I);
      return APInt(I->getType()->getIntegerBitWidth(),
                   OutcomeResult[O],
                   /*isSigned=*/true);
    }

    if (auto *Call = dyn_cast<CallInst>(I)) {
      const Function *Callee = getCallee(Call);
      if (not Callee or Callee->getName() != ComisLookup
          or Call->arg_size() != 1)
        return std::nullopt;
      auto Index = evaluate(Call->getArgOperand(0), O);
      if (not Index or Index->getZExtValue() >= std::size(ComisFlags))
        return std::nullopt;
      return APInt(I->getType()->getIntegerBitWidth(),
                   ComisFlags[Index->getZExtValue()]);
    }

    if (auto *Cast = dyn_cast<CastInst>(I)) {
      if (not Cast->getOperand(0)->getType()->isIntegerTy())
        return std::nullopt;
      auto Operand = evaluate(Cast->getOperand(0), O);
      if (not Operand)
        return std::nullopt;
      unsigned Width = Cast->getType()->getIntegerBitWidth();
      switch (Cast->getOpcode()) {
      case Instruction::Trunc:
        return Operand->trunc(Width);
      case Instruction::ZExt:
        return Operand->zext(Width);
      case Instruction::SExt:
        return Operand->sext(Width);
      default:
        return std::nullopt;
      }
    }

    if (auto *Binary = dyn_cast<BinaryOperator>(I)) {
      auto L = evaluate(Binary->getOperand(0), O);
      auto R = evaluate(Binary->getOperand(1), O);
      if (not L or not R)
        return std::nullopt;
      unsigned Width = L->getBitWidth();
      switch (Binary->getOpcode()) {
      case Instruction::Add:
        return *L + *R;
      case Instruction::Sub:
        return *L - *R;
      case Instruction::And:
        return *L & *R;
      case Instruction::Or:
        return *L | *R;
      case Instruction::Xor:
        return *L ^ *R;
      case Instruction::Shl:
        return R->uge(Width) ? std::nullopt : std::optional(L->shl(*R));
      case Instruction::LShr:
        return R->uge(Width) ? std::nullopt : std::optional(L->lshr(*R));
      case Instruction::AShr:
        return R->uge(Width) ? std::nullopt : std::optional(L->ashr(*R));
      default:
        return std::nullopt;
      }
    }

    if (auto *Compare = dyn_cast<ICmpInst>(I)) {
      auto L = evaluate(Compare->getOperand(0), O);
      auto R = evaluate(Compare->getOperand(1), O);
      if (not L or not R)
        return std::nullopt;
      return APInt(1, ICmpInst::compare(*L, *R, Compare->getPredicate()));
    }

    if (auto *Select = dyn_cast<SelectInst>(I)) {
      auto Condition = evaluate(Select->getCondition(), O);
      if (not Condition)
        return std::nullopt;
      Value *Chosen = Condition->isOne() ? Select->getTrueValue() :
                                           Select->getFalseValue();
      auto Result = evaluate(Chosen, O);
      if (not Result)
        return std::nullopt;
      // Both arms must be readable, or the select stays for the other outcomes
      if (not evaluate(Condition->isOne() ? Select->getFalseValue() :
                                            Select->getTrueValue(),
                       O))
        return std::nullopt;
      return Result;
    }

    return std::nullopt;
  }
};

// A call to the softfloat predicate Prefix_Name on X and Y, passing the float
// status of the three-way comparison it replaces
Value *predicate(IRBuilder<> &Builder,
                 CallInst *Comparison,
                 llvm::StringRef Prefix,
                 llvm::StringRef Name,
                 Value *X,
                 Value *Y) {
  Module *M = Comparison->getModule();
  const Function *Template = getCallee(Comparison);
  std::string Symbol = (Prefix + "_" + Name).str();
  Function *F = M->getFunction(Symbol);
  if (not F) {
    auto *Type = FunctionType::get(Builder.getInt1Ty(),
                                   { X->getType(),
                                     Y->getType(),
                                     Comparison->getArgOperand(2)->getType() },
                                   false);
    F = Function::Create(Type, GlobalValue::ExternalLinkage, Symbol, M);
    F->setAttributes(Template->getAttributes());
    F->addRetAttr(Attribute::ZExt);
    // Like the three-way comparison it replaces, apart from the exception
    // flags it sets, which are dropped, so it can stay inside an expression
    F->setMemoryEffects(MemoryEffects::none());
    F->setWillReturn();
    F->setDoesNotThrow();
    F->copyMetadata(Template, 0);
  }
  return Builder.CreateCall(F, { X, Y, Comparison->getArgOperand(2) });
}

// The comparison of the operands of Comparison that holds for the outcomes in
// Set, a mask indexed by Outcome
Value *comparisonFor(IRBuilder<> &Builder,
                     CallInst *Comparison,
                     llvm::StringRef Prefix,
                     unsigned Set) {
  Value *A = Comparison->getArgOperand(0);
  Value *B = Comparison->getArgOperand(1);
  auto P = [&](llvm::StringRef Name, Value *X, Value *Y) {
    return predicate(Builder, Comparison, Prefix, Name, X, Y);
  };

  constexpr unsigned L = 1 << Less, E = 1 << Equal, G = 1 << Greater;
  constexpr unsigned U = 1 << Unordered;

  // A value compared with itself is equal to it unless it is a NaN
  if (A == B) {
    switch (Set & (E | U)) {
    case 0:
      return Builder.getFalse();
    case E:
      return P("eq_quiet", A, A);
    case U:
      return Builder.CreateNot(P("eq_quiet", A, A));
    default:
      return Builder.getTrue();
    }
  }

  // A set holding no ordered outcome
  if ((Set & ~U) == 0)
    return Set ? P("unordered_quiet", A, B) : Builder.getFalse();

  // A set holding unordered is the negation of the ordered outcomes it lacks
  bool Negate = Set & U;
  unsigned Ordered = Negate ? (~Set & (L | E | G)) : Set;

  Value *Result = nullptr;
  switch (Ordered) {
  case 0:
    Result = Builder.getFalse();
    break;
  case L:
    Result = P("lt", A, B);
    break;
  case E:
    Result = P("eq_quiet", A, B);
    break;
  case G:
    Result = P("lt", B, A);
    break;
  case L | E:
    Result = P("le", A, B);
    break;
  case E | G:
    Result = P("le", B, A);
    break;
  case L | G:
    Result = Builder.CreateOr(P("lt", A, B), P("lt", B, A));
    break;
  case L | E | G:
    // The set is every ordered outcome, and it lacks unordered
    revng_assert(not Negate);
    return Builder.CreateNot(P("unordered_quiet", A, B));
  default:
    revng_abort();
  }

  return Negate ? Builder.CreateNot(Result) : Result;
}

class FloatFlagComparisonsPass : public llvm::FunctionPass {
public:
  static char ID;

  FloatFlagComparisonsPass() : llvm::FunctionPass(ID) {}

  bool runOnFunction(llvm::Function &F) override;
};

} // namespace

char FloatFlagComparisonsPass::ID = 0;
static RegisterPass<FloatFlagComparisonsPass>
  X("float-flag-comparisons",
    "Replaces tests of the flags x86's float comparisons set with comparisons "
    "of the floats",
    false,
    false);

// The instructions that read Comparison's result, directly or through others,
// as long as they are of a kind the Evaluator reads
static SetVector<Instruction *> readers(CallInst *Comparison) {
  SetVector<Instruction *> Result;
  SmallVector<Instruction *, 16> Worklist{ Comparison };
  while (not Worklist.empty()) {
    for (User *U : Worklist.pop_back_val()->users()) {
      auto *I = dyn_cast<Instruction>(U);
      if (not I or not I->getType()->isIntegerTy())
        continue;
      bool Readable = isa<CastInst, BinaryOperator, ICmpInst, SelectInst>(I);
      if (auto *Call = dyn_cast<CallInst>(I))
        if (const Function *Callee = getCallee(Call))
          Readable = Callee->getName() == ComisLookup;
      if (Readable and Result.insert(I))
        Worklist.push_back(I);
    }
  }
  return Result;
}

bool FloatFlagComparisonsPass::runOnFunction(Function &F) {
  struct Replacement {
    Instruction *Value;
    CallInst *Comparison;
    // The outcomes for which the value is High, and Low for the others
    unsigned Set;
    APInt High;
    APInt Low;
  };

  SmallVector<CallInst *, 8> Comparisons;
  for (Instruction &I : instructions(F))
    if (comparisonPrefix(&I))
      Comparisons.push_back(cast<CallInst>(&I));

  // Decide every replacement before changing anything
  SmallVector<Replacement, 8> Replacements;
  SetVector<Instruction *> Dead;
  for (CallInst *Comparison : Comparisons) {
    Evaluator Evaluation;
    DenseMap<Instruction *, SmallVector<APInt, 4>> Values;
    for (Instruction *I : readers(Comparison)) {
      SmallVector<APInt, 4> PerOutcome;
      for (Outcome O : { Less, Equal, Greater, Unordered }) {
        auto Value = Evaluation.evaluate(I, O);
        if (not Value)
          break;
        PerOutcome.push_back(*Value);
      }
      if (PerOutcome.size() == 4 and Evaluation.comparison() == Comparison)
        Values[I] = std::move(PerOutcome);
    }

    for (auto &[I, PerOutcome] : Values) {
      Dead.insert(I);

      // Only a value read by something else needs replacing
      if (llvm::all_of(I->users(), [&](User *U) {
            auto *Reader = dyn_cast<Instruction>(U);
            return Reader and Values.count(Reader);
          }))
        continue;

      // A value with two values is High where the first outcome's differs,
      // and with one, High nowhere
      APInt Low = PerOutcome[Less];
      unsigned Set = 0;
      std::optional<APInt> High;
      bool TwoAtMost = true;
      for (Outcome O : { Less, Equal, Greater, Unordered }) {
        if (PerOutcome[O] == Low)
          continue;
        if (High and *High != PerOutcome[O])
          TwoAtMost = false;
        High = PerOutcome[O];
        Set |= 1 << O;
      }
      if (not TwoAtMost)
        continue;

      // A value that is 0 or 1 is the condition for 1. Any other two values
      // are chosen by a condition without the unordered outcome, which reads
      // as a plain comparison
      constexpr unsigned All = (1 << Less) | (1 << Equal) | (1 << Greater)
                               | (1 << Unordered);
      if (High) {
        bool Boolean = (High->isOne() and Low.isZero())
                       or (High->isZero() and Low.isOne());
        if (Boolean ? High->isZero() : bool(Set & (1 << Unordered))) {
          std::swap(Low, *High);
          Set = ~Set & All;
        }
      }
      Replacements.push_back({ I, Comparison, Set, High.value_or(Low), Low });
    }
    Dead.insert(Comparison);
  }

  for (Replacement &R : Replacements) {
    IRBuilder<> Builder(R.Value);
    Builder.SetCurrentDebugLocation(R.Value->getDebugLoc());
    Type *T = R.Value->getType();
    Value *Result = nullptr;
    if (R.Set == 0) {
      Result = ConstantInt::get(T, R.Low);
    } else {
      Value *Condition = comparisonFor(Builder,
                                       R.Comparison,
                                       *comparisonPrefix(R.Comparison),
                                       R.Set);
      if (R.High.isOne() and R.Low.isZero())
        Result = Builder.CreateZExtOrTrunc(Condition, T);
      else
        Result = Builder.CreateSelect(Condition,
                                      ConstantInt::get(T, R.High),
                                      ConstantInt::get(T, R.Low));
    }
    R.Value->replaceAllUsesWith(Result);
  }

  // Erase what nothing reads any more, the three-way comparison included
  bool Erased = true;
  while (Erased) {
    Erased = false;
    for (Instruction *I : Dead) {
      if (I->getParent() and I->use_empty()) {
        I->eraseFromParent();
        Dead.remove(I);
        Erased = true;
        break;
      }
    }
  }

  return not Replacements.empty();
}

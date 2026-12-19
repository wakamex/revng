//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <algorithm>
#include <optional>

#include "llvm/ADT/APInt.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/IR/ValueHandle.h"
#include "llvm/Pass.h"
#include "llvm/Support/KnownBits.h"
#include "llvm/Transforms/Utils/Local.h"

#include "revng/Support/IRBuilder.h"

using namespace llvm;
using namespace llvm::PatternMatch;

namespace {

/// Turn the multiplications by a reciprocal that compilers emit for a division
/// by a constant back into the division, and the subtraction of its multiple
/// from the dividend into the remainder:
///
///     lshr(mul(x, M), S)                       ->  udiv(x, d)
///     add(ashr(mul(x, M), S), x < 0 ? 1 : 0)   ->  sdiv(x, d)
///     add(mul(div(x, d), -d), x)               ->  rem(x, d)
///
/// Compilers spread the shift over several instructions, add x to the high half
/// of the product when M does not fit, and take the sign from x or from the
/// product. Rather than matching each sequence, the pass tracks which multiple
/// of x a value is, and rewrites only when the result is the quotient of every
/// x of its width.
class FoldMagicDivisionWrapperPass : public FunctionPass {
public:
  static char ID;

public:
  FoldMagicDivisionWrapperPass() : FunctionPass(ID) {}

public:
  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesCFG();
  }

public:
  bool runOnFunction(Function &F) override;
};

/// Wide enough for the products of multipliers, divisors and powers involved
constexpr unsigned WideBits = 512;
constexpr unsigned MaxDepth = 8;

unsigned widthOf(const Value *V) { return V->getType()->getIntegerBitWidth(); }

/// Strip from \p V what leaves its low \p Bits bits as they are
Value *lowBitsSource(Value *V, unsigned Bits) {
  while (true) {
    Value *Inner = nullptr;
    const APInt *C = nullptr;
    const APInt *D = nullptr;
    if ((match(V, m_ZExtOrSExt(m_Value(Inner))) or
         match(V, m_Trunc(m_Value(Inner)))) and
        std::min(widthOf(V), widthOf(Inner)) >= Bits) {
      V = Inner;
    } else if (match(V, m_And(m_Value(Inner), m_APInt(C))) and
               C->countTrailingOnes() >= Bits) {
      V = Inner;
    } else if (match(V,
                     m_AShr(m_Shl(m_Value(Inner), m_APInt(C)), m_APInt(D))) and
               *C == *D and C->ult(widthOf(V)) and
               widthOf(V) - C->getZExtValue() >= Bits) {
      V = Inner;
    } else {
      return V;
    }
  }
}

bool sameLowBits(Value *A, Value *B, unsigned Bits) {
  return widthOf(A) >= Bits and widthOf(B) >= Bits and
         lowBitsSource(A, Bits) == lowBitsSource(B, Bits);
}

/// The low `ValidBits` bits of a value are those of floor(X * M / 2^Shift),
/// where X is a signed number of `N` bits
struct SignedMultiple {
  Value *X;
  unsigned N;
  APInt M;
  unsigned Shift;
  unsigned ValidBits;

  /// Whether the multiple is a signed number of \p Bits bits for every X
  bool fits(unsigned Bits) const {
    return M.abs().shl(N - 1).ult(
        APInt::getOneBitSet(WideBits, Shift + Bits - 1));
  }

  /// Whether a value of \p Bits bits is the multiple, sign included
  bool isWhole(unsigned Bits) const { return ValidBits == Bits and fits(Bits); }
};

class Folder {
private:
  const DataLayout &DL;

public:
  Folder(const DataLayout &DL) : DL(DL) {}

public:
  bool run(Function &F);

private:
  std::optional<SignedMultiple> signedMultiple(Value *V, unsigned Depth = 0);
  std::optional<unsigned> signTerm(Value *V, const SignedMultiple &Multiple,
                                   bool &IsNegated);
  bool foldSigned(BinaryOperator &I);
  bool foldUnsigned(BinaryOperator &I);
  bool foldRemainder(BinaryOperator &I);
};

/// Replace \p I, of which only the low \p ValidBits bits are those of
/// \p Result, if its users read no others
bool replaceLowBits(BinaryOperator &I, unsigned ValidBits, bool IsSigned,
                    function_ref<Value *(revng::IRBuilder &)> Build) {
  unsigned Width = widthOf(&I);
  if (ValidBits < Width) {
    for (User *U : I.users()) {
      const APInt *Mask = nullptr;
      bool Masks = match(U, m_And(m_Specific(&I), m_APInt(Mask))) and
                   Mask->getActiveBits() <= ValidBits;
      bool Truncates = isa<TruncInst>(U) and widthOf(U) <= ValidBits;
      if (not Masks and not Truncates)
        return false;
    }
  }

  revng::IRBuilder Builder(&I);
  Value *Result = Build(Builder);

  // Read the result itself where a user truncates to its type
  for (User *U : llvm::make_early_inc_range(I.users())) {
    auto *Truncation = dyn_cast<TruncInst>(U);
    if (Truncation != nullptr and Truncation->getType() == Result->getType()) {
      Truncation->replaceAllUsesWith(Result);
      Truncation->eraseFromParent();
    }
  }

  if (not I.use_empty()) {
    Value *Resized = IsSigned ? Builder.CreateSExtOrTrunc(Result, I.getType())
                              : Builder.CreateZExtOrTrunc(Result, I.getType());
    I.replaceAllUsesWith(Resized);
  }

  return true;
}

/// The type to divide a number of \p Bits bits in
IntegerType *divisionType(LLVMContext &Context, unsigned Bits) {
  return IntegerType::get(Context, Bits <= 32 ? 32 : 64);
}

/// \p X, a number of at most as many bits as \p Type has, in that type
Value *inType(revng::IRBuilder &Builder, Value *X, IntegerType *Type,
              bool Sign) {
  unsigned Bits = Type->getBitWidth();
  if (widthOf(X) >= Bits)
    X = lowBitsSource(X, Bits);
  return Sign ? Builder.CreateSExtOrTrunc(X, Type)
              : Builder.CreateZExtOrTrunc(X, Type);
}

/// The divisor closest to 2^Shift / \p Multiplier, and how much its product
/// with the multiplier exceeds 2^Shift by, if it does not fall short of it
std::optional<std::pair<APInt, APInt>> divisorOf(const APInt &Multiplier,
                                                 unsigned Shift) {
  if (Multiplier.isZero() or Multiplier.isPowerOf2() or Shift + 2 >= WideBits)
    return std::nullopt;

  APInt Power = APInt::getOneBitSet(WideBits, Shift);
  APInt Divisor = (Power + Multiplier.lshr(1)).udiv(Multiplier);
  if (Divisor.ult(2) or Divisor.getActiveBits() > 64)
    return std::nullopt;

  APInt Product = Multiplier * Divisor;
  if (Product.ult(Power))
    return std::nullopt;

  return std::pair{Divisor, Product - Power};
}

std::optional<SignedMultiple> Folder::signedMultiple(Value *V, unsigned Depth) {
  if (Depth > MaxDepth or not V->getType()->isIntegerTy())
    return std::nullopt;

  unsigned Width = widthOf(V);
  Value *A = nullptr;
  Value *B = nullptr;
  const APInt *C = nullptr;

  if (match(V, m_c_Mul(m_Value(A), m_APInt(C)))) {
    unsigned N = Width - ComputeNumSignBits(A, DL) + 1;
    if (N < 2 or N > 64 or Width > 128)
      return std::nullopt;
    return SignedMultiple{A, N, C->sext(WideBits), 0, Width};
  }

  if (match(V, m_Trunc(m_Value(A)))) {
    auto Result = signedMultiple(A, Depth + 1);
    if (Result)
      Result->ValidBits = std::min(Result->ValidBits, Width);
    return Result;
  }

  if (match(V, m_ZExt(m_Value(A))))
    return signedMultiple(A, Depth + 1);

  if (match(V, m_SExt(m_Value(A)))) {
    auto Result = signedMultiple(A, Depth + 1);
    if (Result and Result->isWhole(widthOf(A)))
      Result->ValidBits = Width;
    return Result;
  }

  if (match(V, m_And(m_Value(A), m_APInt(C)))) {
    auto Result = signedMultiple(A, Depth + 1);
    if (Result)
      Result->ValidBits = std::min(Result->ValidBits, C->countTrailingOnes());
    if (Result and Result->ValidBits == 0)
      return std::nullopt;
    return Result;
  }

  if (match(V, m_Shr(m_Value(A), m_APInt(C))) and C->ult(Width)) {
    auto Result = signedMultiple(A, Depth + 1);
    unsigned Amount = C->getZExtValue();
    if (not Result)
      return std::nullopt;

    bool KeepsSign = isa<AShrOperator>(V) and Result->isWhole(Width);
    if (not KeepsSign) {
      if (Result->ValidBits <= Amount)
        return std::nullopt;
      Result->ValidBits -= Amount;
    }
    Result->Shift += Amount;
    return Result;
  }

  if (match(V, m_Add(m_Value(A), m_Value(B)))) {
    for (auto [Product, Other] : {std::pair{A, B}, std::pair{B, A}}) {
      // Comparing the operand first keeps the search linear in the common case
      Value *Shifted = nullptr;
      bool IsShifted =
          match(Other, m_Shl(m_Value(Shifted), m_APInt(C))) and C->ult(Width);
      auto Result = signedMultiple(Product, Depth + 1);
      if (not Result)
        continue;

      // Adding X * 2^K to the whole product
      if (IsShifted and Result->Shift == 0 and Result->ValidBits == Width and
          sameLowBits(Shifted, Result->X, Width - C->getZExtValue())) {
        Result->M += APInt::getOneBitSet(WideBits, C->getZExtValue());
        return Result;
      }

      // Adding X to the product's high bits is adding 2^Shift to M
      unsigned Bits = Result->ValidBits;
      if (Result->Shift != 0 and Bits >= Result->N and
          sameLowBits(Other, Result->X, Bits)) {
        Result->M += APInt::getOneBitSet(WideBits, Result->Shift);
        return Result;
      }
    }
  }

  return std::nullopt;
}

/// If \p V is 1 when \p Multiple is negative and 0 otherwise, or the negation
/// of that, how many of its low bits are known to be so
std::optional<unsigned>
Folder::signTerm(Value *V, const SignedMultiple &Multiple, bool &IsNegated) {
  unsigned Width = widthOf(V);
  Value *A = nullptr;
  const APInt *C = nullptr;

  if (match(V, m_ZExt(m_Value(A)))) {
    // A negated term is all ones, which zero extension does not preserve
    auto Bits = signTerm(A, Multiple, IsNegated);
    if (Bits and *Bits == widthOf(A) and not IsNegated)
      return Width;
    return Bits;
  }

  if (match(V, m_Trunc(m_Value(A)))) {
    auto Bits = signTerm(A, Multiple, IsNegated);
    if (Bits)
      return std::min(*Bits, Width);
    return std::nullopt;
  }

  if (not match(V, m_Shr(m_Value(A), m_APInt(C))) or C->uge(Width))
    return std::nullopt;

  unsigned Amount = C->getZExtValue();
  bool IsTop = Amount == Width - 1;
  IsNegated = isa<AShrOperator>(V);
  if (IsNegated and not IsTop)
    return std::nullopt;
  unsigned ValidBits = IsTop ? Width : 1;

  // The sign of X, which is the multiple's when M is positive
  if (Multiple.M.isStrictlyPositive() and Amount + 1 >= Multiple.N and
      sameLowBits(A, Multiple.X, Amount + 1))
    return ValidBits;

  // The sign of a multiple of X of the same sign
  if (IsTop) {
    auto Other = signedMultiple(A);
    if (Other and Other->isWhole(Width) and
        Other->M.isNegative() == Multiple.M.isNegative() and
        Other->N == Multiple.N and
        sameLowBits(Other->X, Multiple.X, Multiple.N))
      return ValidBits;
  }

  return std::nullopt;
}

bool Folder::foldSigned(BinaryOperator &I) {
  if (I.getOpcode() != Instruction::Add and I.getOpcode() != Instruction::Sub)
    return false;

  bool IsSub = I.getOpcode() == Instruction::Sub;
  for (unsigned Index : {0, 1}) {
    auto Multiple = signedMultiple(I.getOperand(Index));
    if (not Multiple or Multiple->M.isZero())
      continue;

    bool IsNegated = false;
    auto SignBits = signTerm(I.getOperand(1 - Index), *Multiple, IsNegated);
    // Both multiple + sign and multiple - (-sign) round towards zero, and
    // (-sign) - multiple is the negated quotient
    if (not SignBits or IsNegated != IsSub)
      continue;

    unsigned N = Multiple->N;
    unsigned Shift = Multiple->Shift;
    bool IsNegative = Multiple->M.isNegative();
    auto Division = divisorOf(Multiple->M.abs(), Shift);
    if (not Division or Shift + 1 < N)
      continue;

    // With M * d = 2^Shift + E, the floor of X * M / 2^Shift is that of X / d
    // for 0 <= X < 2^(N-1), and one less than the quotient for the negative
    // ones, when 0 < E <= 2^(Shift - N + 1). A negative M divides -X, which
    // reaches 2^(N-1) and excludes the equality.
    auto &&[Divisor, Error] = *Division;
    APInt Limit = APInt::getOneBitSet(WideBits, Shift - N + 1);
    if (Error.isZero() or Error.ugt(Limit) or (IsNegative and Error == Limit) or
        Divisor.getActiveBits() >= N)
      continue;

    if (IsSub and Index == 1)
      IsNegative = not IsNegative;

    IntegerType *Type = divisionType(I.getContext(), N);
    APInt Signed = IsNegative ? -Divisor : Divisor;
    unsigned ValidBits = std::min(Multiple->ValidBits, *SignBits);
    Value *X = Multiple->X;
    return replaceLowBits(I, ValidBits, true, [&](revng::IRBuilder &Builder) {
      return Builder.CreateSDiv(
          inType(Builder, X, Type, true),
          ConstantInt::get(Type, Signed.trunc(Type->getBitWidth())));
    });
  }

  return false;
}

bool Folder::foldUnsigned(BinaryOperator &I) {
  if (I.getOpcode() != Instruction::LShr)
    return false;

  unsigned Width = widthOf(&I);
  Value *X = nullptr;
  const APInt *C = nullptr;
  const APInt *Amount = nullptr;
  const APInt *HighAmount = nullptr;
  Value *High = nullptr;
  Value *Dividend = nullptr;
  APInt M;
  unsigned Shift = 0;

  auto MatchProduct = [&](Value *Product) {
    if (not match(Product, m_c_Mul(m_Value(X), m_APInt(C))))
      return false;
    unsigned ActiveBits = computeKnownBits(X, DL).countMaxActiveBits();
    return ActiveBits + C->getActiveBits() <= widthOf(Product);
  };

  if (not match(I.getOperand(1), m_APInt(Amount)) or Amount->uge(Width))
    return false;

  if (MatchProduct(I.getOperand(0))) {
    M = C->zext(WideBits);
    Shift = Amount->getZExtValue();
  } else if (match(I.getOperand(0),
                   m_c_Add(
                       m_LShr(m_Sub(m_Value(Dividend), m_Value(High)), m_One()),
                       m_Deferred(High))) and
             match(High, m_Trunc(m_LShr(m_Value(X), m_APInt(HighAmount)))) and
             *HighAmount == Width and MatchProduct(X) and
             computeKnownBits(X, DL).countMaxActiveBits() <= Width and
             sameLowBits(Dividend, X, Width)) {
    // The high half H of x * C, then ((x - H) / 2 + H) / 2^K: a multiplier of
    // one bit more than x has
    M = C->zext(WideBits) + APInt::getOneBitSet(WideBits, Width);
    Shift = Width + 1 + Amount->getZExtValue();
  } else {
    return false;
  }

  unsigned N = computeKnownBits(X, DL).countMaxActiveBits();
  if (N == 0 or N > 64 or Shift < N)
    return false;

  // With M * d = 2^Shift + E, the floor of X * M / 2^Shift equals that of X / d
  // for all X < 2^N when E <= 2^(Shift - N)
  auto Division = divisorOf(M, Shift);
  if (not Division or Division->first.getActiveBits() > N or
      Division->second.ugt(APInt::getOneBitSet(WideBits, Shift - N)))
    return false;

  IntegerType *Type = divisionType(I.getContext(), N);
  APInt Divisor = Division->first.trunc(Type->getBitWidth());
  return replaceLowBits(I, Width, false, [&](revng::IRBuilder &Builder) {
    return Builder.CreateUDiv(inType(Builder, X, Type, false),
                              ConstantInt::get(Type, Divisor));
  });
}

bool Folder::foldRemainder(BinaryOperator &I) {
  Value *Multiplied = nullptr;
  Value *X = nullptr;
  const APInt *C = nullptr;
  APInt Factor;
  if (match(&I, m_c_Add(m_Mul(m_Value(Multiplied), m_APInt(C)), m_Value(X))))
    Factor = -*C;
  else if (match(&I, m_Sub(m_Value(X), m_Mul(m_Value(Multiplied), m_APInt(C)))))
    Factor = *C;
  else
    return false;

  // The quotient, possibly resized: only as many low bits as it has matter
  unsigned Width = widthOf(&I);
  for (unsigned Bits : {64U, 32U}) {
    if (Bits > Width)
      continue;

    auto *Quotient = dyn_cast<BinaryOperator>(lowBitsSource(Multiplied, Bits));
    const APInt *Divisor = nullptr;
    if (Quotient == nullptr or widthOf(Quotient) != Bits or
        not match(Quotient, m_IDiv(m_Value(), m_APInt(Divisor))) or
        Factor.trunc(Bits) != *Divisor or
        not sameLowBits(X, Quotient->getOperand(0), Bits))
      continue;

    bool IsSigned = Quotient->getOpcode() == Instruction::SDiv;
    return replaceLowBits(I, Bits, IsSigned, [&](revng::IRBuilder &Builder) {
      Value *Dividend = Quotient->getOperand(0);
      Value *By = Quotient->getOperand(1);
      return IsSigned ? Builder.CreateSRem(Dividend, By)
                      : Builder.CreateURem(Dividend, By);
    });
  }

  return false;
}

bool Folder::run(Function &F) {
  // Definitions first, so that the remainder finds the quotient and a division
  // of a quotient its dividend
  SmallVector<WeakTrackingVH, 32> Worklist;
  for (BasicBlock *BB : ReversePostOrderTraversal<Function *>(&F))
    for (Instruction &I : *BB)
      if (isa<BinaryOperator>(I) and I.getType()->isIntegerTy())
        Worklist.emplace_back(&I);

  bool Changed = false;
  SmallVector<WeakTrackingVH, 8> Dead;
  for (WeakTrackingVH &Handle : Worklist) {
    auto *I = dyn_cast_or_null<BinaryOperator>(Handle);
    if (I == nullptr or I->use_empty())
      continue;

    if (foldUnsigned(*I) or foldSigned(*I) or foldRemainder(*I)) {
      Dead.emplace_back(I);
      Changed = true;
    }
  }

  RecursivelyDeleteTriviallyDeadInstructionsPermissive(Dead);
  return Changed;
}

} // namespace

char FoldMagicDivisionWrapperPass::ID = 0;
using Register = RegisterPass<FoldMagicDivisionWrapperPass>;
static Register X("fold-magic-division",
                  "Turn multiplications by a reciprocal back into divisions",
                  false, false);

bool FoldMagicDivisionWrapperPass::runOnFunction(Function &F) {
  return Folder(F.getParent()->getDataLayout()).run(F);
}

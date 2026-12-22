//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "mlir/IR/PatternMatch.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"

#include "revng/Clift/Clift.h"
#include "revng/Clift/CliftOpHelpers.h"
#include "revng/CliftTransforms/Expressions.h"
#include "revng/CliftTransforms/Passes.h"

namespace clift {
#define GEN_PASS_DEF_CLIFTEXPRESSIONPOSTPROCESSING
#include "revng/CliftTransforms/Passes.h.inc"
} // namespace clift

using namespace clift;

namespace {
namespace expression_post_processing {

/// Whether the immediate \p Value reads better as the negation of another. A
/// byte or a 16-bit word with its top bit set is usually a code or a flag, such
/// as the error code 199, unless it is all ones or a term of some arithmetic
static bool isNegativeImmediate(mlir::Value Value) {
  auto Immediate = Value.getDefiningOp<ImmediateOp>();
  llvm::APInt Bits = Immediate.getValue();
  if (not Bits.isSignBitSet() or Bits.isMinSignedValue())
    return false;

  auto Type = clift::unwrapped_dyn_cast<IntegerType>(Immediate.getType());
  if (not Type or Type.isSigned() or Type.getSize() > 2 or Bits.isAllOnes())
    return true;

  return llvm::any_of(Value.getUsers(), [](mlir::Operation *User) {
    return mlir::isa<AddOp, SubOp, MulOp, PtrAddOp, BitwiseAndOp>(User);
  });
}

static llvm::APInt negateIntegerValue(llvm::APInt Value) {
  Value.negate();
  return Value;
}

#include "revng/CliftTransforms/ExpressionPostProcessing.h.inc"

/// The immediate \p V negates, as in `-N`, if it is one
static ImmediateOp negatedImmediate(mlir::Value V) {
  if (auto Neg = V.getDefiningOp<NegOp>())
    return Neg.getValue().getDefiningOp<ImmediateOp>();
  return nullptr;
}

/// `x + -N` becomes `x - N`, with N in hexadecimal from 0x100 on: an addend
/// with the sign bit set printed as `x + -852643U` where the program checks an
/// event ID, 0xD02A3. A large constant taken from a value is usually an
/// identifier, a bias or an offset, which the reader matches against the
/// machine code in hexadecimal.
struct AddNegatedImmediatePattern : mlir::OpRewritePattern<AddOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(AddOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    mlir::Value Lhs = Op.getLhs();
    ImmediateOp N = negatedImmediate(Op.getRhs());
    if (not N) {
      Lhs = Op.getRhs();
      N = negatedImmediate(Op.getLhs());
    }
    if (not N)
      return mlir::failure();

    if (N.getValue().uge(0x100) and not N->hasAttr("clift.radix")) {
      auto Radix = llvm::APSInt(llvm::APInt(32, 0x10));
      Rewriter.updateRootInPlace(N, [&] {
        N->setAttr("clift.radix",
                   mlir::IntegerAttr::get(Rewriter.getContext(), Radix));
      });
    }
    // The operation's own type: an operand may be const, which a result is not
    Rewriter.replaceOpWithNewOp<SubOp>(Op, Op.getType(), Lhs, N.getResult());
    return mlir::success();
  }
};

/// `p + -N` becomes `p - N`. Beside readability, the C means something else:
/// an unsigned offset with the sign bit set added to a pointer is an offset
/// past the end of the address space, so a compiler may assume the addition
/// does not wrap, and Clang folds `p + -1ULL` to a constant -1.
struct PtrAddNegatedImmediatePattern : mlir::OpRewritePattern<PtrAddOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(PtrAddOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    ImmediateOp N = negatedImmediate(Op.getOffset());
    if (not N)
      return mlir::failure();
    Rewriter.replaceOpWithNewOp<PtrSubOp>(Op,
                                          Op.getType(),
                                          Op.getPointer(),
                                          N.getResult());
    return mlir::success();
  }
};

/// A float read through a pointer to an integer of its size, as from a field
/// the data layout analysis typed by size, printed as
/// `bit_cast(float32_t, *(generic32_t *) p)`; it is `*(float32_t *) p`, the
/// read the machine code makes, without the macro
struct FloatLoadBitCastPattern : mlir::OpRewritePattern<BitCastOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(BitCastOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    if (not clift::unwrapped_isa<FloatType>(Op.getType()))
      return mlir::failure();
    auto Load = Op.getValue().getDefiningOp<IndirectionOp>();
    if (not Load or not Load->hasOneUse())
      return mlir::failure();
    auto Pointer = clift::unwrapped_dyn_cast<PointerType>(Load.getPointer()
                                                            .getType());
    if (not Pointer)
      return mlir::failure();

    auto FloatPointer = PointerType::get(removeConst(Op.getType()),
                                         Pointer.getPointerSize());
    auto Cast = Rewriter.create<BitCastOp>(Op.getLoc(),
                                           FloatPointer,
                                           Load.getPointer());
    Rewriter.replaceOpWithNewOp<IndirectionOp>(Op,
                                               removeConst(Op.getType()),
                                               Cast);
    return mlir::success();
  }
};

struct UnionMember {
  uint64_t Index;
  /// As accessing it gives it: const in a const union
  mlir::Type Type;
};

/// The first member of the union \p Type whose type is \p Member, if \p Type
/// is a union
/// The size of an integer or pointer, types C converts between with a plain
/// cast, or 0 for any other type
static uint64_t castableSize(mlir::Type Type) {
  if (auto Integer = clift::unwrapped_dyn_cast<IntegerType>(Type))
    return Integer.getSize();
  if (auto Pointer = clift::unwrapped_dyn_cast<PointerType>(Type))
    return Pointer.getPointerSize();
  return 0;
}

/// The member of a union of type \p Member or, when there is none, a member a
/// plain C cast converts to and from \p Member: an integer or pointer of its
/// size, of its kind if there is one, such as the pointer_or_number64_t of a
/// union read as generic64_t
static std::optional<UnionMember> unionMemberOfType(mlir::Type Type,
                                                    mlir::Type Member) {
  auto Union = mlir::dyn_cast<UnionType>(collapseTypedefs(Type));
  if (not Union)
    return std::nullopt;
  auto Found = [&](unsigned Index, mlir::Type FieldType) {
    if (isConst(Union))
      FieldType = addConst(FieldType);
    return UnionMember{ Index, FieldType };
  };
  for (auto [Index, Field] : llvm::enumerate(Union.getFields()))
    if (removeConst(Field.getType()) == removeConst(Member))
      return Found(Index, Field.getType());
  uint64_t Size = castableSize(Member);
  if (Size == 0)
    return std::nullopt;
  // An integer read prefers an integer member, a pointer read a pointer one
  auto IsPointer = [](mlir::Type T) {
    return clift::unwrapped_isa<PointerType>(T);
  };
  for (bool SameKind : { true, false })
    for (auto [Index, Field] : llvm::enumerate(Union.getFields()))
      if (castableSize(Field.getType()) == Size
          and (not SameKind or IsPointer(Field.getType()) == IsPointer(Member)))
        return Found(Index, Field.getType());
  return std::nullopt;
}

/// A union read as one of its members' types, printed as
/// `bit_cast(generic64_t, p->x38)`, is that member: `p->x38.member_0`
struct UnionReadBitCastPattern : mlir::OpRewritePattern<BitCastOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(BitCastOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    auto Member = unionMemberOfType(Op.getValue().getType(), Op.getType());
    if (not Member)
      return mlir::failure();
    if (Member->Type == Op.getType()) {
      Rewriter.replaceOpWithNewOp<DirectAccessOp>(Op,
                                                  Op.getValue(),
                                                  Member->Index);
      return mlir::success();
    }
    if (removeConst(Member->Type) == removeConst(Op.getType()))
      return mlir::failure();
    // A member of another type of the same size: read it and cast it, which
    // prints as a C cast
    auto Access = Rewriter.create<DirectAccessOp>(Op.getLoc(),
                                                  Op.getValue(),
                                                  Member->Index);
    Rewriter.replaceOpWithNewOp<BitCastOp>(Op, Op.getType(), Access);
    return mlir::success();
  }
};

/// A value assigned to a union that has a member of its type, printed as
/// `p->x38 = bit_cast(union_839969, 0ULL)`, is assigned to that member:
/// `p->x38.member_0 = 0ULL`, when the assignment is a statement of its own
struct UnionAssignBitCastPattern : mlir::OpRewritePattern<AssignOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(AssignOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    auto Cast = Op.getRhs().getDefiningOp<BitCastOp>();
    if (not Cast or not Cast->hasOneUse())
      return mlir::failure();
    for (mlir::Operation *User : Op->getUsers())
      if (not mlir::isa<YieldOp>(User)
          or not mlir::isa<ExpressionStatementOp>(User->getParentOp()))
        return mlir::failure();
    mlir::Value Value = Cast.getValue();
    auto Member = unionMemberOfType(Op.getLhs().getType(), Value.getType());
    if (not Member or isConst(Member->Type))
      return mlir::failure();
    auto Access = Rewriter.create<DirectAccessOp>(Op.getLoc(),
                                                  Op.getLhs(),
                                                  Member->Index);
    // A member of another type of the same size is assigned the value cast to
    // it, which prints as a C cast
    if (Member->Type != Value.getType())
      Value = Rewriter.create<BitCastOp>(Op.getLoc(), Member->Type, Value);
    Rewriter.replaceOpWithNewOp<AssignOp>(Op, Member->Type, Access, Value);
    Rewriter.eraseOp(Cast);
    return mlir::success();
  }
};

/// The conversion of a call's result nothing reads, as in
/// `(generic64_t) f(x);`, is dropped
struct IgnoredResultCastPattern : mlir::OpRewritePattern<YieldOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(YieldOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    if (not mlir::isa<ExpressionStatementOp>(Op->getParentOp()))
      return mlir::failure();
    auto Cast = Op.getValue().getDefiningOp<CastOpInterface>();
    if (not Cast or not Cast->hasOneUse())
      return mlir::failure();
    mlir::Value Converted = Cast.getValue();
    while (auto Inner = Converted.getDefiningOp<CastOpInterface>())
      Converted = Inner.getValue();
    if (not Converted.getDefiningOp<CallOp>())
      return mlir::failure();
    Rewriter.replaceOpWithNewOp<YieldOp>(Op, Cast.getValue());
    Rewriter.eraseOp(Cast);
    return mlir::success();
  }
};

/// `x & -N` becomes `x & ~(N - 1)`, the same bits: a mask clearing bits
/// printed as `& -33555457U` beside the hexadecimal masks that set them, where
/// `& ~0x2000400U` names the bits it clears
struct AndNegatedImmediatePattern : mlir::OpRewritePattern<BitwiseAndOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(BitwiseAndOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    bool OnRight = true;
    ImmediateOp N = negatedImmediate(Op.getRhs());
    if (not N) {
      OnRight = false;
      N = negatedImmediate(Op.getLhs());
    }
    if (not N)
      return mlir::failure();

    llvm::APInt Bits = N.getValue() - 1;
    auto Kept = Rewriter.create<ImmediateOp>(N.getLoc(), N.getType(), Bits);
    auto Not = Rewriter.create<BitwiseNotOp>(N.getLoc(), N.getType(), Kept);
    mlir::Value Other = OnRight ? Op.getLhs() : Op.getRhs();
    if (OnRight)
      Rewriter.replaceOpWithNewOp<BitwiseAndOp>(Op, Op.getType(), Other, Not);
    else
      Rewriter.replaceOpWithNewOp<BitwiseAndOp>(Op, Op.getType(), Not, Other);
    return mlir::success();
  }
};

/// `(T) x & K`, a truncation masked with a constant, becomes `(T) (x & K)`:
/// the mask keeps only bits the truncation keeps too, so the two commute, and
/// with the mask inside, the truncation of a value that fits in `T` prints as
/// nothing. A pointer tag test then reads `((generic64_t) p & 0x1) != 0`
/// rather than `(generic8_t) ((generic8_t) (generic64_t) p & 0x1) != 0`.
struct MaskTruncatedPattern : mlir::OpRewritePattern<BitwiseAndOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(BitwiseAndOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    auto Truncate = Op.getLhs().getDefiningOp<TruncateOp>();
    auto Mask = Op.getRhs().getDefiningOp<ImmediateOp>();
    if (not Truncate or not Mask) {
      Truncate = Op.getRhs().getDefiningOp<TruncateOp>();
      Mask = Op.getLhs().getDefiningOp<ImmediateOp>();
    }
    if (not Truncate or not Mask or Op->hasAttr("clift.intrinsic"))
      return mlir::failure();

    mlir::Value Wide = Truncate.getValue();
    auto WideType = getUnderlyingIntegerType(Wide.getType());
    if (not WideType)
      return mlir::failure();

    uint64_t Value = Mask.getValue().getZExtValue();
    auto WideMask = Rewriter.create<ImmediateOp>(Mask.getLoc(),
                                                 Wide.getType(),
                                                 Value);
    auto And = Rewriter.create<BitwiseAndOp>(Op.getLoc(),
                                             Wide.getType(),
                                             Wide,
                                             WideMask);
    Rewriter.replaceOpWithNewOp<TruncateOp>(Op, Op.getType(), And);
    return mlir::success();
  }
};

/// \return whether evaluating \p V can do nothing but compute its value: no
/// call, assignment or increment, and no read through a pointer, which a
/// condition before it may be what keeps from faulting
static bool isSkippable(mlir::Value V) {
  mlir::Operation *Op = V.getDefiningOp();
  if (Op == nullptr)
    return true;
  if (mlir::isa<CallOp,
                AssignOp,
                CommaOp,
                IncrementOp,
                DecrementOp,
                PostIncrementOp,
                PostDecrementOp,
                IndirectionOp,
                IndirectAccessOp,
                SubscriptOp>(Op))
    return false;
  return llvm::all_of(Op->getOperands(), isSkippable);
}

/// `(int) a | (int) b`, with `a` and `b` booleans, becomes `(int) (a || b)`,
/// and `&` becomes `&&`: the value is the same 0 or 1, and the condition reads
/// as one, `(p & 1) != 0 || !p` rather than `(p & 1) != 0 | !p`. Only when
/// evaluating `b` has no effect, since `||` and `&&` may skip it.
template<typename BitwiseT, typename LogicalT>
struct BooleanBitwisePattern : mlir::OpRewritePattern<BitwiseT> {
  using mlir::OpRewritePattern<BitwiseT>::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(BitwiseT Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    auto L = Op.getLhs().template getDefiningOp<BoolExtendOp>();
    auto R = Op.getRhs().template getDefiningOp<BoolExtendOp>();
    if (not L or not R or not isSkippable(R.getValue()))
      return mlir::failure();

    auto Logical = Rewriter.create<LogicalT>(Op.getLoc(),
                                             L.getValue(),
                                             R.getValue());
    Rewriter.replaceOpWithNewOp<BoolExtendOp>(Op, Op.getType(), Logical);
    return mlir::success();
  }
};

/// `(int) x == N`, with x of an enum type that has an enumerator of value N,
/// becomes `x == NAME`: a value typed as an enum, such as a message's ID,
/// was read as an integer to compare it with constants, which printed as
/// numbers beside calls passing the same IDs by name
template<typename CmpT>
struct EnumComparisonPattern : mlir::OpRewritePattern<CmpT> {
  using mlir::OpRewritePattern<CmpT>::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(CmpT Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    for (bool CastOnLeft : { true, false }) {
      mlir::Value CastSide = CastOnLeft ? Op.getLhs() : Op.getRhs();
      mlir::Value ImmediateSide = CastOnLeft ? Op.getRhs() : Op.getLhs();
      auto Cast = CastSide.template getDefiningOp<BitCastOp>();
      auto N = ImmediateSide.template getDefiningOp<ImmediateOp>();
      if (not Cast or not N)
        continue;

      mlir::Value Value = Cast.getValue();
      auto Enum = clift::unwrapped_dyn_cast<EnumType>(Value.getType());
      if (not Enum or getObjectSize(Value) != getObjectSize(N.getResult()))
        continue;
      if (N.getValue().getActiveBits() > 64
          or not Enum.getFieldByValue(N.getValue().getZExtValue()))
        continue;

      auto Name = Rewriter.create<ImmediateOp>(N.getLoc(),
                                               removeConst(Value.getType()),
                                               N.getValue());
      if (CastOnLeft)
        Rewriter.replaceOpWithNewOp<CmpT>(Op, Value, Name);
      else
        Rewriter.replaceOpWithNewOp<CmpT>(Op, Name, Value);
      return mlir::success();
    }
    return mlir::failure();
  }
};

/// `test(x - N)` becomes `x != N`, and `!test(x - N)` becomes `x == N`: a
/// compiler tests an equality by subtracting and testing for zero, which
/// printed as `if (!(x - 0xD02A1U))`, and hid the comparison from the rules
/// that name its constant
static mlir::Value subtractedComparison(mlir::PatternRewriter &Rewriter,
                                        TestOp Test,
                                        bool Equal) {
  auto Sub = Test.getValue().getDefiningOp<SubOp>();
  if (not Sub or not Sub.getRhs().getDefiningOp<ImmediateOp>())
    return nullptr;
  if (Equal)
    return Rewriter.create<CmpEqOp>(Test.getLoc(), Sub.getLhs(), Sub.getRhs());
  return Rewriter.create<CmpNeOp>(Test.getLoc(), Sub.getLhs(), Sub.getRhs());
}

struct TestSubtractionPattern : mlir::OpRewritePattern<TestOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(TestOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    mlir::Value Compare = subtractedComparison(Rewriter, Op, false);
    if (not Compare)
      return mlir::failure();
    Rewriter.replaceOp(Op, Compare);
    return mlir::success();
  }
};

struct NotTestSubtractionPattern : mlir::OpRewritePattern<LogicalNotOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(LogicalNotOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    auto Test = Op.getValue().getDefiningOp<TestOp>();
    mlir::Value Compare = Test ? subtractedComparison(Rewriter, Test, true)
                               : nullptr;
    if (not Compare)
      return mlir::failure();
    Rewriter.replaceOp(Op, Compare);
    return mlir::success();
  }
};

/// A switch on an enum value read as an integer switches on the enum value
/// when one of its cases is an enumerator, so the cases print as names
struct EnumSwitchPattern : mlir::OpRewritePattern<SwitchOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(SwitchOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    YieldOp Yield = getYieldOp(Op.getCondition());
    auto Cast = Yield ? Yield.getValue().getDefiningOp<BitCastOp>() : nullptr;
    if (not Cast)
      return mlir::failure();

    mlir::Value Value = Cast.getValue();
    auto Enum = clift::unwrapped_dyn_cast<EnumType>(Value.getType());
    if (not Enum or getObjectSize(Value) != getObjectSize(Cast.getResult()))
      return mlir::failure();
    if (llvm::none_of(Op.getCaseValues(),
                      [&](uint64_t V) { return bool(Enum.getFieldByValue(V)); }))
      return mlir::failure();

    Rewriter.updateRootInPlace(Yield, [&] { Yield->setOperand(0, Value); });
    return mlir::success();
  }
};

/// Given `&p->f0.f1...` (possibly wrapped in pointer-width bitcasts) where
/// every traversed field sits at byte offset 0 from `p`, return `p`.
/// In C, `&p->f0` is undefined behavior when `p` is null, so an optimizing
/// compiler folds `if (&p->f0)` or `&p->f0 == NULL` away.
static mlir::Value stripZeroOffsetIndirectAddressOf(mlir::Value Value) {
  mlir::Value Cur = Value;
  while (auto Cast = Cur.getDefiningOp<BitCastOp>()) {
    if (getObjectSize(Cast.getValue()) != getObjectSize(Cast.getResult()))
      return nullptr;
    Cur = Cast.getValue();
  }
  auto Addressof = Cur.getDefiningOp<AddressofOp>();
  if (not Addressof)
    return nullptr;

  mlir::Value Obj = Addressof.getObject();
  while (auto Direct = Obj.getDefiningOp<DirectAccessOp>()) {
    if (Direct.getClassType().getFields()[Direct.getMemberIndex()].getOffset()
        != 0)
      return nullptr;
    Obj = Direct.getValue();
  }
  auto Indirect = Obj.getDefiningOp<IndirectAccessOp>();
  if (not Indirect)
    return nullptr;
  if (Indirect.getClassType().getFields()[Indirect.getMemberIndex()].getOffset()
      != 0)
    return nullptr;
  return Indirect.getValue();
}

static bool isZeroImmediate(mlir::Value Value) {
  mlir::Value Cur = Value;
  while (auto Cast = Cur.getDefiningOp<BitCastOp>())
    Cur = Cast.getValue();
  auto Imm = Cur.getDefiningOp<ImmediateOp>();
  return Imm and Imm.getValue() == 0;
}

/// `if (&p->offset_0)` becomes `if (p)`: taking `&p->offset_0` when `p` can be
/// null is undefined behavior in C and gets folded to true at `-O1`
struct TestZeroOffsetAddressOfPattern : mlir::OpRewritePattern<TestOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(TestOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    mlir::Value Base = stripZeroOffsetIndirectAddressOf(Op.getValue());
    if (not Base)
      return mlir::failure();
    Rewriter.replaceOpWithNewOp<TestOp>(Op, Base);
    return mlir::success();
  }
};

/// `(&p->offset_0) == NULL` / `!= NULL` becomes `p == NULL` / `!= NULL`
template<typename CmpT>
struct NullCmpZeroOffsetAddressOfPattern : mlir::OpRewritePattern<CmpT> {
  using mlir::OpRewritePattern<CmpT>::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(CmpT Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    mlir::Value Lhs = Op.getLhs();
    mlir::Value Rhs = Op.getRhs();
    bool BaseOnLeft = isZeroImmediate(Rhs);
    bool BaseOnRight = not BaseOnLeft and isZeroImmediate(Lhs);
    if (not BaseOnLeft and not BaseOnRight)
      return mlir::failure();
    mlir::Value Base = stripZeroOffsetIndirectAddressOf(BaseOnLeft ? Lhs : Rhs);
    if (not Base)
      return mlir::failure();
    mlir::Value Zero = Rewriter.create<ImmediateOp>(Op.getLoc(),
                                                    clift::IntegerType::get(
                                                      Op.getContext(),
                                                      IntegerKind::Unsigned,
                                                      getObjectSize(Base)),
                                                    0);
    if (Zero.getType() != Base.getType())
      Zero = Rewriter.create<BitCastOp>(Op.getLoc(), Base.getType(), Zero);
    if (BaseOnLeft)
      Rewriter.replaceOpWithNewOp<CmpT>(Op, Base, Zero);
    else
      Rewriter.replaceOpWithNewOp<CmpT>(Op, Zero, Base);
    return mlir::success();
  }
};

/// `(S *) &p->offset_0` where `p` already has type `S *` becomes `p`
struct SameTypeBitCastZeroOffsetAddressOfPattern
  : mlir::OpRewritePattern<BitCastOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult matchAndRewrite(BitCastOp Op,
                                      mlir::PatternRewriter &Rewriter) const
    override {
    mlir::Value Base = stripZeroOffsetIndirectAddressOf(Op.getValue());
    if (not Base or Base.getType() != Op.getType())
      return mlir::failure();
    Rewriter.replaceOp(Op, Base);
    return mlir::success();
  }
};

} // namespace expression_post_processing

struct ExpressionPostProcessingPass
  : impl::CliftExpressionPostProcessingBase<ExpressionPostProcessingPass> {

  mlir::FrozenRewritePatternSet Patterns;

  mlir::LogicalResult initialize(mlir::MLIRContext *Context) override {
    mlir::RewritePatternSet Set(Context);

    expression_post_processing::populateWithGenerated(Set);
    Set.add<expression_post_processing::AddNegatedImmediatePattern,
            expression_post_processing::AndNegatedImmediatePattern,
            expression_post_processing::MaskTruncatedPattern,
            expression_post_processing::BooleanBitwisePattern<BitwiseOrOp,
                                                              LogicalOrOp>,
            expression_post_processing::BooleanBitwisePattern<BitwiseAndOp,
                                                              LogicalAndOp>,
            expression_post_processing::PtrAddNegatedImmediatePattern,
            expression_post_processing::FloatLoadBitCastPattern,
            expression_post_processing::IgnoredResultCastPattern,
            expression_post_processing::UnionReadBitCastPattern,
            expression_post_processing::UnionAssignBitCastPattern>(Context);
    {
      using namespace expression_post_processing;
      Set.add<TestSubtractionPattern,
              NotTestSubtractionPattern,
              TestZeroOffsetAddressOfPattern,
              NullCmpZeroOffsetAddressOfPattern<CmpEqOp>,
              NullCmpZeroOffsetAddressOfPattern<CmpNeOp>,
              SameTypeBitCastZeroOffsetAddressOfPattern,
              EnumSwitchPattern>(Context);
      Set.add<EnumComparisonPattern<CmpEqOp>,
              EnumComparisonPattern<CmpNeOp>,
              EnumComparisonPattern<SCmpLtOp>,
              EnumComparisonPattern<UCmpLtOp>,
              EnumComparisonPattern<SCmpGtOp>,
              EnumComparisonPattern<UCmpGtOp>,
              EnumComparisonPattern<SCmpLeOp>,
              EnumComparisonPattern<UCmpLeOp>,
              EnumComparisonPattern<SCmpGeOp>,
              EnumComparisonPattern<UCmpGeOp>>(Context);
    }
    populateWithCastCanonicalizations(Set);

    Patterns = mlir::FrozenRewritePatternSet(std::move(Set),
                                             disabledPatterns,
                                             enabledPatterns);

    return mlir::success();
  }

  void runOnOperation() override {
    FunctionOp Function = getOperation();
    mlir::Region &Body = Function.getBody();

    if (Body.empty())
      return;

    mlir::GreedyRewriteConfig Config;
    Config.maxIterations = mlir::GreedyRewriteConfig::kNoLimit;
    if (mlir::applyPatternsAndFoldGreedily(Function, Patterns, Config).failed())
      signalPassFailure();
  }
};

} // namespace

PassPtr<FunctionOp> clift::createExpressionPostProcessingPass() {
  return std::make_unique<ExpressionPostProcessingPass>();
}

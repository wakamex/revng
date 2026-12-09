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

static bool isNegativeImmediateValue(llvm::APInt Value) {
  return Value.isSignBitSet() and not Value.isMinSignedValue();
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

} // namespace expression_post_processing

struct ExpressionPostProcessingPass
  : impl::CliftExpressionPostProcessingBase<ExpressionPostProcessingPass> {

  mlir::FrozenRewritePatternSet Patterns;

  mlir::LogicalResult initialize(mlir::MLIRContext *Context) override {
    mlir::RewritePatternSet Set(Context);

    expression_post_processing::populateWithGenerated(Set);
    Set.add<expression_post_processing::AddNegatedImmediatePattern,
            expression_post_processing::AndNegatedImmediatePattern,
            expression_post_processing::PtrAddNegatedImmediatePattern>(Context);
    {
      using namespace expression_post_processing;
      Set.add<TestSubtractionPattern,
              NotTestSubtractionPattern,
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

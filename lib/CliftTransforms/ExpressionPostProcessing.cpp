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
    Rewriter.replaceOpWithNewOp<SubOp>(Op, Lhs, N.getResult());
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
    auto Not = Rewriter.create<BitwiseNotOp>(N.getLoc(), Kept);
    mlir::Value Other = OnRight ? Op.getLhs() : Op.getRhs();
    if (OnRight)
      Rewriter.replaceOpWithNewOp<BitwiseAndOp>(Op, Other, Not);
    else
      Rewriter.replaceOpWithNewOp<BitwiseAndOp>(Op, Not, Other);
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
                                               Value.getType(),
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

} // namespace expression_post_processing

struct ExpressionPostProcessingPass
  : impl::CliftExpressionPostProcessingBase<ExpressionPostProcessingPass> {

  mlir::FrozenRewritePatternSet Patterns;

  mlir::LogicalResult initialize(mlir::MLIRContext *Context) override {
    mlir::RewritePatternSet Set(Context);

    expression_post_processing::populateWithGenerated(Set);
    Set.add<expression_post_processing::AddNegatedImmediatePattern,
            expression_post_processing::AndNegatedImmediatePattern>(Context);
    {
      using namespace expression_post_processing;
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

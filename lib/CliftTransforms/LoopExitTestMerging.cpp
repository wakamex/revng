//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "mlir/IR/PatternMatch.h"
#include "mlir/Pass/Pass.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"

#include "revng/Clift/Clift.h"
#include "revng/Clift/CliftOpHelpers.h"
#include "revng/CliftTransforms/Passes.h"
#include "revng/CliftTransforms/RewriteHelpers.h"

namespace clift {
#define GEN_PASS_DEF_CLIFTLOOPEXITTESTMERGING
#include "revng/CliftTransforms/Passes.h.inc"
} // namespace clift

using namespace clift;

namespace {

/// The only operation using \p Label besides \p Assignment, if there is one
mlir::Operation *getOnlyJump(mlir::Value Label, mlir::Operation *Assignment) {
  mlir::Operation *Result = nullptr;
  for (mlir::Operation *User : Label.getUsers()) {
    if (User == Assignment)
      continue;
    if (Result != nullptr)
      return nullptr;
    Result = User;
  }
  return Result;
}

bool hasJumps(mlir::Value Label, mlir::Operation *Assignment) {
  return llvm::any_of(Label.getUsers(),
                      [&](auto *User) { return User != Assignment; });
}

/// Skip label assignments from \p Op on
mlir::Operation *skipAssignments(mlir::Operation *Op) {
  while (Op != nullptr and mlir::isa<AssignLabelOp>(Op))
    Op = Op->getNextNode();
  return Op;
}

/// Merges a test right after a loop that jumps back into the loop with the test
/// that leaves the loop.
///
/// A lookup in a linked list leaves its loop when two tests hold, and both fail
/// into the step to the next node. The second one ends up after the loop:
///
///     while (a) { L: body }           while (a || b) { body }
///     if (b) goto L;           ->     rest
///     rest
///
///     while (true) {                  while (true) {
///       head                            head
///       if (c) break;                   if (c && !b) break;
///       L: tail                ->       tail
///     }                               }
///     if (b) goto L;                  rest
///     rest
///
/// `b` is evaluated exactly when it was, provided the test it is merged with
/// is the only way to reach the end of the loop.
struct LoopExitTestMergingPattern : mlir::OpRewritePattern<IfOp> {
  using OpRewritePattern::OpRewritePattern;

  mlir::LogicalResult
  matchAndRewrite(IfOp If, mlir::PatternRewriter &Rewriter) const override {
    auto While = mlir::dyn_cast_or_null<WhileOp>(If->getPrevNode());
    if (not While or While.getBody().empty())
      return mlir::failure();

    // Find the jump back: one branch of the if statement, or the statement
    // after it if its only branch does not reach that statement.
    GotoOp Goto = getOnlyOp<GotoOp>(If.getThen());
    mlir::Region *Rest = &If.getElse();
    bool JumpsIfTrue = true;
    if (not Goto) {
      Rest = &If.getThen();
      JumpsIfTrue = false;
      Goto = getOnlyOp<GotoOp>(If.getElse());
      if (not Goto and isEmptyRegionOrBlock(If.getElse())
          and isIndirectlyNoFallthrough(If.getThen()))
        Goto = mlir::dyn_cast_or_null<GotoOp>(If->getNextNode());
    }
    if (not Goto)
      return mlir::failure();

    // The jump must go to the body of the loop itself, not deeper in it.
    mlir::Value Label = Goto.getLabel();
    auto Assignment = Goto.getLabelOp().getAssignment();
    mlir::Block *Body = &While.getBody().front();
    if (not Assignment or not mlir::isa<AssignLabelOp>(Assignment)
        or Assignment->getBlock() != Body)
      return mlir::failure();
    mlir::Operation *Target = skipAssignments(Assignment);

    // Find the test that leaves the loop.
    mlir::Value Break = While.getBreakLabel();
    IfOp Exit;
    bool ExitsIfTrue = false;
    if (not isTriviallyTrue(While.getCondition())) {
      if (Break and hasJumps(Break, While))
        return mlir::failure();
      if (skipAssignments(&Body->front()) != Target)
        return mlir::failure();
    } else {
      if (not Break)
        return mlir::failure();
      auto Jump = mlir::dyn_cast_or_null<BreakToOp>(getOnlyJump(Break, While));
      if (not Jump)
        return mlir::failure();
      Exit = mlir::dyn_cast<IfOp>(Jump->getParentOp());
      if (not Exit or Exit->getBlock() != Body
          or skipAssignments(Exit->getNextNode()) != Target)
        return mlir::failure();
      ExitsIfTrue = getOnlyOp<BreakToOp>(Exit.getThen()) == Jump;
      mlir::Region &Leaving = ExitsIfTrue ? Exit.getThen() : Exit.getElse();
      mlir::Region &Staying = ExitsIfTrue ? Exit.getElse() : Exit.getThen();
      if (getOnlyOp<BreakToOp>(Leaving) != Jump
          or not isEmptyRegionOrBlock(Staying))
        return mlir::failure();
    }

    // The loop goes on where its own test says so or the second one does, and
    // a conditional break is taken where both say so.
    mlir::Location Loc = If.getLoc();
    bool Disjunction = not Exit or not ExitsIfTrue;
    if (Disjunction != JumpsIfTrue)
      invertBooleanExpression(Rewriter, Loc, If.getCondition());
    auto Merge = [&](mlir::Value Second, mlir::Value First) -> mlir::Value {
      if (Disjunction)
        return Rewriter.create<LogicalOrOp>(Loc, First, Second);
      return Rewriter.create<LogicalAndOp>(Loc, First, Second);
    };
    mergeExpressionInto(Rewriter,
                        If.getCondition(),
                        Exit ? Exit.getCondition() : While.getCondition(),
                        Merge);

    // What the if statement does when it does not jump back follows the loop.
    Rewriter.eraseOp(Goto);
    if (not isEmptyRegionOrBlock(*Rest))
      inlineBlockBefore(Rewriter,
                        &Rest->front(),
                        If->getBlock(),
                        std::next(If->getIterator()));
    Rewriter.eraseOp(If);

    if (not hasJumps(Label, Assignment)) {
      Rewriter.eraseOp(Assignment);
      Rewriter.eraseOp(Label.getDefiningOp());
    }

    return mlir::success();
  }
};

struct LoopExitTestMergingPass
  : impl::CliftLoopExitTestMergingBase<LoopExitTestMergingPass> {

  void runOnOperation() override {
    FunctionOp Function = getOperation();
    if (Function.getBody().empty())
      return;

    mlir::RewritePatternSet Patterns(&getContext());
    Patterns.add<LoopExitTestMergingPattern>(&getContext());
    mlir::GreedyRewriteConfig Config;
    Config.maxIterations = mlir::GreedyRewriteConfig::kNoLimit;
    if (mlir::applyPatternsAndFoldGreedily(Function,
                                           std::move(Patterns),
                                           Config)
          .failed())
      signalPassFailure();
  }
};

} // namespace

PassPtr<FunctionOp> clift::createLoopExitTestMergingPass() {
  return std::make_unique<LoopExitTestMergingPass>();
}

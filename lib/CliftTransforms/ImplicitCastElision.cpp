//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <optional>

#include "revng/ADT/ScopedExchange.h"
#include "revng/Clift/CliftC.h"
#include "revng/Clift/CliftOpHelpers.h"
#include "revng/CliftTransforms/Passes.h"

namespace clift {
#define GEN_PASS_DEF_CLIFTIMPLICITCASTELISION
#include "revng/CliftTransforms/Passes.h.inc"
} // namespace clift

using namespace clift;

namespace {

static bool isBooleanTestedRegion(mlir::Region *R) {
  if (auto For = mlir::dyn_cast<ForOp>(R->getParentOp()))
    return R == &For.getCondition();

  return mlir::isa<IfOp, WhileOp, DoWhileOp>(R->getParentOp());
}

class ImplicitCastElider {
  const CDataModel &DataModel;

  llvm::SmallVector<CastOpInterface> ImplicitConversions;

public:
  static void elide(FunctionOp Function) {
    ImplicitCastElider(getDataModel(Function)).walkAndElide(Function);
  }

private:
  explicit ImplicitCastElider(const CDataModel &DataModel) :
    DataModel(DataModel) {}

  mlir::Type getIntType(mlir::MLIRContext *Context) {
    return IntegerType::get(Context,
                            IntegerKind::Signed,
                            DataModel.getIntSize());
  }

  void addImplicitConversion(CastOpInterface Cast) {
    ImplicitConversions.push_back(Cast);
  }

  bool isVoidToNonVoidPointerCast(CastOpInterface Cast) {
    if (not mlir::isa<BitCastOp>(Cast))
      return false;

    auto TP = clift::unwrapped_dyn_cast<PointerType>(Cast.getType());
    if (not TP or clift::unwrapped_isa<VoidType>(TP.getPointeeType()))
      return false;

    auto SP = clift::unwrapped_dyn_cast<PointerType>(Cast.getValueType());
    return SP and clift::unwrapped_isa<VoidType>(SP.getPointeeType());
  }

  bool isImplicitConversion(CastOpInterface Cast) {
    if (not isImplicitConversionInC(Cast))
      return false;

    // TODO: Add a configuration to enable elision of void* to T* casts.
    if (isVoidToNonVoidPointerCast(Cast))
      return false;

    return true;
  }

  class OperatorType {
  public:
    mlir::Type T1;
    mlir::Type T2;

  public:
    OperatorType() = default;
    OperatorType(mlir::Type T1) : T1(T1), T2() {}
    OperatorType(mlir::Type T1, mlir::Type T2) : T1(T1), T2(T2) {}

    [[nodiscard]] explicit operator bool() const {
      return static_cast<bool>(T1);
    }

    [[nodiscard]] friend bool operator==(const OperatorType &,
                                         const OperatorType &) = default;
  };

  mlir::Type promote(mlir::Type T) {
    auto IntType = getUnderlyingIntegerType(T);
    if (IntType.getSize() < DataModel.getIntSize())
      T = getIntType(T.getContext());

    return T;
  }

  mlir::Type getCommonIntegerType(mlir::MLIRContext *Context,
                                  llvm::ArrayRef<mlir::Type> Types) {
    uint64_t MaxSize = 0;
    uint64_t MaxIsUnsigned = false;

    for (mlir::Type T : Types) {
      auto IntType = getUnderlyingIntegerType(T);
      auto IntSize = IntType.getSize();

      if (IntSize > MaxSize) {
        MaxSize = IntSize;
        MaxIsUnsigned = false;
      }

      if (IntSize == MaxSize)
        MaxSize |= IntType.isUnsigned();
    }

    if (MaxSize < DataModel.getIntSize()) {
      MaxSize = DataModel.getIntSize();
      MaxIsUnsigned = false;
    }

    return IntegerType::get(Context,
                            MaxIsUnsigned ? IntegerKind::Unsigned :
                                            IntegerKind::Signed,
                            MaxSize);
  }

  OperatorType getArithmeticOperatorType(mlir::Operation *Op,
                                         llvm::ArrayRef<mlir::Type> Types) {
    if (mlir::isa<NegOp, BitwiseNotOp>(Op))
      return promote(Types.front());

    if (mlir::isa<ShlOp, ShrOp, SarOp>(Op))
      return { promote(Types.front()), promote(Types.back()) };

    if (mlir::isa<AddOp,
                  SubOp,
                  MulOp,
                  SDivOp,
                  UDivOp,
                  SRemOp,
                  URemOp,
                  BitwiseAndOp,
                  BitwiseOrOp,
                  BitwiseXorOp,
                  CmpEqOp,
                  CmpNeOp,
                  SCmpLtOp,
                  UCmpLtOp,
                  SCmpGtOp,
                  UCmpGtOp,
                  SCmpLeOp,
                  UCmpLeOp,
                  SCmpGeOp,
                  UCmpGeOp>(Op))
      return getCommonIntegerType(Op->getContext(), Types);

    revng_abort();
  }

  void elideBooleanTestingCasts(mlir::OpOperand &Operand) {
    if (auto Test = Operand.get().getDefiningOp<TestOp>())
      addImplicitConversion(Test);
  }

  /// Returns true if the expression is a real boolean expression, potentially
  /// having type bool in C, as opposed to a boolean expression with type int.
  bool isRealBooleanExpression(mlir::Value Value) {
    revng_assert(mlir::isa<BoolType>(Value.getType()));

    mlir::Operation *Op = Value.getDefiningOp();

    // Boolean values always have a defining operation.
    revng_assert(Op != nullptr);

    return mlir::isa<TestOp, TrueOp, FalseOp>(Op);
  }

  void elideBooleanExtensionCasts(BoolExtendOp Extend) {
    if (not isRealBooleanExpression(Extend.getValue())) {
      if (Extend.getType() == getIntType(Extend.getContext()))
        addImplicitConversion(Extend);
    }
  }

  void elideCoercingContextCasts(mlir::OpOperand &Operand) {
    if (auto Cast = Operand.get().getDefiningOp<CastOpInterface>()) {
      if (isImplicitConversion(Cast))
        addImplicitConversion(Cast);
    }
  }

  void elideDecayCasts(mlir::OpOperand &Operand) {
    if (auto Cast = Operand.get().getDefiningOp<DecayOp>()) {
      // Decay casts in non-coercing contexts may only be elided if the
      // conversion applies no change in typing. The operand type (or element
      // type in the case of an array) must match the decayed pointee type
      // exactly, including qualification. Typedefs may be ignored, as they are
      // simple aliases in C, but any qualifiers introduced by typedefs must be
      // collapsed.

      auto Element = collapseTypedefs(Cast.getValueType());
      if (auto Array = mlir::dyn_cast<ArrayType>(Element))
        Element = collapseTypedefs(Array.getElementType());

      auto Pointer = clift::unwrapped_cast<PointerType>(Cast.getType());
      if (Element == collapseTypedefs(Pointer.getPointeeType()))
        addImplicitConversion(Cast);
    }
  }

  void elideAssignmentCasts(AssignOp Op) {
    elideCoercingContextCasts(Op->getOpOperand(1));
  }

  void elideCallCasts(CallOp Op) {
    elideDecayCasts(Op->getOpOperand(0));

    auto FuncType = Op.getFunctionType();
    for (auto [I, T] : llvm::enumerate(FuncType.getArgumentTypes()))
      elideCoercingContextCasts(Op->getOpOperand(I + 1));
  }

  /// \return whether every value of \p From is a value of \p To.
  static bool holdsAllValues(IntegerType From, IntegerType To) {
    if (From.isSigned() == To.isSigned())
      return To.getSize() >= From.getSize();
    return To.isSigned() and To.getSize() > From.getSize();
  }

  /// \return whether converting a value of \p From to \p Operator gives the
  /// same value as converting it to \p Cast first. An operator converts its
  /// operands to its own type, so a cast to a type at least as wide changes
  /// nothing it computes, and neither does a cast that keeps every value.
  /// Any other cast changes values: casting an unsigned byte to `int8_t`
  /// before comparing makes 255 compare as -1.
  static bool isRedundantBefore(mlir::Type From,
                                mlir::Type Cast,
                                mlir::Type Operator) {
    auto FromInt = getUnderlyingIntegerType(From);
    auto CastInt = getUnderlyingIntegerType(Cast);
    auto OperatorInt = getUnderlyingIntegerType(Operator);
    if (not FromInt or not CastInt or not OperatorInt)
      return false;
    return CastInt.getSize() >= OperatorInt.getSize()
           or holdsAllValues(FromInt, CastInt);
  }

  void elideArithmeticCasts(mlir::Operation *Op) {
    llvm::SmallVector<mlir::Type> Types(Op->getOperandTypes());
    auto OperatorType = getArithmeticOperatorType(Op, Types);
    revng_assert(OperatorType);

    for (auto [I, T] : llvm::enumerate(Types)) {
      auto Cast = Op->getOperand(I).getDefiningOp<CastOpInterface>();
      if (not Cast)
        continue;

      mlir::Type CastOperandType = Cast.getValueType();
      if (not unwrapped_isa<IntegralType>(CastOperandType))
        continue;

      mlir::Type OperandOperatorType = I != 0 and OperatorType.T2 ?
                                         OperatorType.T2 :
                                         OperatorType.T1;
      if (not isRedundantBefore(CastOperandType,
                                Cast.getType(),
                                OperandOperatorType))
        continue;

      ScopedExchange Transaction(T, CastOperandType);
      if (getArithmeticOperatorType(Op, Types) != OperatorType)
        continue;

      Transaction.commit();
      addImplicitConversion(Cast);
    }
  }

  /// \return how many low bits hold every value of \p V, when \p V is known
  /// never to be negative
  static std::optional<uint64_t> valueBits(mlir::Value V) {
    auto Int = getUnderlyingIntegerType(V.getType());
    if (not Int)
      return std::nullopt;

    std::optional<uint64_t> Own;
    if (not Int.isSigned())
      Own = 8 * Int.getSize();

    auto Narrower = [&](std::optional<uint64_t> Bits) {
      if (Bits and Own)
        return std::optional(std::min(*Bits, *Own));
      return Bits ? Bits : Own;
    };

    mlir::Operation *Op = V.getDefiningOp();
    if (Op == nullptr)
      return Own;

    if (auto Immediate = mlir::dyn_cast<ImmediateOp>(Op)) {
      const llvm::APInt &Value = Immediate.getValue();
      if (Int.isSigned() and Value.isNegative())
        return std::nullopt;
      return Value.getActiveBits();
    }

    if (mlir::isa<BoolExtendOp>(Op))
      return 1;

    if (auto Extend = mlir::dyn_cast<ZeroExtendOp>(Op)) {
      auto From = getUnderlyingIntegerType(Extend.getValue().getType());
      return Narrower(From ? std::optional(8 * From.getSize()) : std::nullopt);
    }

    if (auto Cast = mlir::dyn_cast<ImplicitCastOp>(Op))
      return Narrower(valueBits(Cast.getValue()));

    if (auto Truncate = mlir::dyn_cast<TruncateOp>(Op)) {
      // Truncating keeps a value that already fits, and otherwise leaves
      // the type's own bits, which may be negative in a signed type
      auto Bits = valueBits(Truncate.getValue());
      uint64_t Limit = 8 * Int.getSize() - (Int.isSigned() ? 1 : 0);
      if (Bits and *Bits <= Limit)
        return Bits;
      return Own;
    }

    if (mlir::isa<BitwiseAndOp>(Op)) {
      // Masking with a value that is never negative bounds the result by it
      auto L = valueBits(Op->getOperand(0));
      auto R = valueBits(Op->getOperand(1));
      if (L and R)
        return Narrower(std::min(*L, *R));
      return Narrower(L ? L : R);
    }

    if (mlir::isa<BitwiseOrOp, BitwiseXorOp>(Op)) {
      auto L = valueBits(Op->getOperand(0));
      auto R = valueBits(Op->getOperand(1));
      if (L and R)
        return Narrower(std::max(*L, *R));
      return Own;
    }

    if (mlir::isa<ShrOp>(Op)) {
      auto Bits = valueBits(Op->getOperand(0));
      auto Amount = Op->getOperand(1).getDefiningOp<ImmediateOp>();
      if (Bits and Amount and Amount.getValue().ult(*Bits))
        return Narrower(*Bits - Amount.getValue().getZExtValue());
      return Narrower(Bits);
    }

    return Own;
  }

  /// A truncation from `int` of a value that already fits in the narrower
  /// type changes no value, whatever the context: C converts the value
  /// implicitly where a conversion is due, and promotes the narrower type
  /// back to `int` in any arithmetic, so only the type's rank differs. Masks,
  /// booleans and bitwise combinations of narrow operands are such values,
  /// which promotion to `int` otherwise prints as `(generic8_t) ((generic8_t)
  /// X & 0x1F)`. A truncation from a type wider than `int` stays: without it
  /// the arithmetic using the value would be done in the wider type, and a
  /// product that wraps at 32 bits would not.
  void elideValuePreservingTruncation(TruncateOp Truncate) {
    auto Int = getUnderlyingIntegerType(Truncate.getType());
    auto From = getUnderlyingIntegerType(Truncate.getValue().getType());
    if (not Int or not From or From.getSize() > DataModel.getIntSize())
      return;

    auto Bits = valueBits(Truncate.getValue());
    if (Bits and *Bits <= 8 * Int.getSize() - (Int.isSigned() ? 1 : 0))
      addImplicitConversion(Truncate);
  }

  void elideCastsInContext(mlir::Operation *Op) {
    if (Op->hasAttr("clift.intrinsic"))
      return;

    if (auto Truncate = mlir::dyn_cast<TruncateOp>(Op))
      elideValuePreservingTruncation(Truncate);

    if (auto Yield = mlir::dyn_cast<YieldOp>(Op)) {
      if (isBooleanTestedRegion(Yield->getParentRegion()))
        return elideBooleanTestingCasts(Yield->getOpOperand(0));

      if (mlir::isa<LocalVariableOp, ReturnOp>(Yield->getParentOp()))
        return elideCoercingContextCasts(Yield->getOpOperand(0));
    }

    if (auto Extend = mlir::dyn_cast<BoolExtendOp>(Op))
      return elideBooleanExtensionCasts(Extend);

    if (mlir::isa<TernaryOp, LogicalNotOp>(Op))
      return elideBooleanTestingCasts(Op->getOpOperand(0));

    if (mlir::isa<LogicalAndOp, LogicalOrOp>(Op)) {
      elideBooleanTestingCasts(Op->getOpOperand(0));
      elideBooleanTestingCasts(Op->getOpOperand(1));
      return;
    }

    if (mlir::isa<IndirectionOp, IndirectAccessOp, SubscriptOp>(Op))
      return elideDecayCasts(Op->getOpOperand(0));

    if (auto E = mlir::dyn_cast<AssignOp>(Op))
      return elideAssignmentCasts(E);

    if (auto E = mlir::dyn_cast<CallOp>(Op))
      return elideCallCasts(E);

    if (mlir::isa<NegOp,
                  AddOp,
                  SubOp,
                  MulOp,
                  SDivOp,
                  UDivOp,
                  SRemOp,
                  URemOp,
                  BitwiseNotOp,
                  BitwiseAndOp,
                  BitwiseOrOp,
                  BitwiseXorOp,
                  ShlOp,
                  ShrOp,
                  SarOp>(Op))
      return elideArithmeticCasts(Op);

    if (mlir::isa<CmpEqOp,
                  CmpNeOp,
                  SCmpLtOp,
                  UCmpLtOp,
                  SCmpGtOp,
                  UCmpGtOp,
                  SCmpLeOp,
                  UCmpLeOp,
                  SCmpGeOp,
                  UCmpGeOp>(Op)) {
      if (clift::unwrapped_isa<IntegralType>(Op->getOperand(0).getType()))
        elideArithmeticCasts(Op);
    }
  }

  void walkAndElide(FunctionOp Function) {
    Function->walk([this](mlir::Operation *Op) { elideCastsInContext(Op); });

    if (ImplicitConversions.empty())
      return;

    std::ranges::sort(ImplicitConversions);
    ImplicitConversions.erase(std::unique(ImplicitConversions.begin(),
                                          ImplicitConversions.end()),
                              ImplicitConversions.end());

    mlir::OpBuilder Builder(Function.getContext());
    for (CastOpInterface Cast : ImplicitConversions) {
      mlir::OpOperand *Use = getOnlyUse(Cast);
      revng_assert(Use != nullptr);

      Builder.setInsertionPoint(Cast);
      Use->set(Builder.create<ImplicitCastOp>(Cast->getLoc(),
                                              Cast.getType(),
                                              Cast.getValue()));
      Cast->erase();
    }
  }
};

template<typename T>
using PassBase = clift::impl::CliftImplicitCastElisionBase<T>;

struct ImplicitCastElisionPass : PassBase<ImplicitCastElisionPass> {
  void runOnOperation() override { ImplicitCastElider::elide(getOperation()); }
};

} // namespace

PassPtr<FunctionOp> clift::createImplicitCastElisionPass() {
  return std::make_unique<ImplicitCastElisionPass>();
}

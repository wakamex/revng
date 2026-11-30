//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <limits>
#include <optional>
#include <string>

#include "llvm/ADT/SmallVector.h"

#include "mlir/IR/PatternMatch.h"
#include "mlir/Transforms/GreedyPatternRewriteDriver.h"

#include "revng/Clift/Clift.h"
#include "revng/Clift/CliftOpHelpers.h"
#include "revng/Clift/CliftTypes.h"
#include "revng/Clift/LocationAddresses.h"
#include "revng/CliftPipes/EmitReadOnlyConstants.h"
#include "revng/Model/Binary.h"
#include "revng/SegmentReferences/StringConstants.h"
#include "revng/Support/Debug.h"

using namespace clift;

static Logger Log("emit-read-only-constants");

namespace {

/// The address \p Pointer holds, when it is a fixed place in a segment: a
/// segment's address, through member accesses, subscripts and pointer
/// arithmetic by constants, and casts between pointers
static MetaAddress constantPointer(mlir::Value Pointer);

/// The address of the object \p Object designates, as for constantPointer
static MetaAddress constantObject(mlir::Value Object) {
  mlir::Operation *Op = Object.getDefiningOp();
  if (Op == nullptr)
    return MetaAddress::invalid();

  if (auto E = mlir::dyn_cast<UseOp>(Op)) {
    auto Global = mlir::cast<GlobalVariableOp>(E.getUsedGlobal());
    auto Location = pipeline::locationFromString(revng::ranks::Segment,
                                                 Global.getHandle());
    if (not Location)
      return MetaAddress::invalid();
    return std::get<0>(Location->at(revng::ranks::Segment));
  }

  if (auto E = mlir::dyn_cast<DirectAccessOp>(Op)) {
    MetaAddress Base = constantObject(E.getValue());
    if (not Base.isValid())
      return MetaAddress::invalid();
    return Base + E.getFieldAttr().getOffset();
  }

  if (auto E = mlir::dyn_cast<SubscriptOp>(Op)) {
    auto Index = E.getIndex().getDefiningOp<ImmediateOp>();
    MetaAddress Base = constantPointer(E.getPointer());
    uint64_t Size = getObjectSizeOrZero(E.getType());
    if (not Index or not Base.isValid() or Size == 0)
      return MetaAddress::invalid();
    return Base + Index.getValue().getSExtValue() * static_cast<int64_t>(Size);
  }

  if (auto E = mlir::dyn_cast<IndirectionOp>(Op))
    return constantPointer(E.getPointer());

  return MetaAddress::invalid();
}

static MetaAddress constantPointer(mlir::Value Pointer) {
  mlir::Operation *Op = Pointer.getDefiningOp();
  if (Op == nullptr)
    return MetaAddress::invalid();

  if (auto E = mlir::dyn_cast<AddressofOp>(Op))
    return constantObject(E.getObject());

  if (auto E = mlir::dyn_cast<DecayOp>(Op))
    return constantObject(E.getValue());

  if (auto E = mlir::dyn_cast<BitCastOp>(Op)) {
    if (not unwrapped_isa<PointerType>(E.getValue().getType()))
      return MetaAddress::invalid();
    return constantPointer(E.getValue());
  }

  if (auto E = mlir::dyn_cast<ImplicitCastOp>(Op))
    return constantPointer(E.getValue());

  bool Add = mlir::isa<PtrAddOp>(Op);
  if (Add or mlir::isa<PtrSubOp>(Op)) {
    mlir::Value Base = Add ? mlir::cast<PtrAddOp>(Op).getPointer() :
                             mlir::cast<PtrSubOp>(Op).getPointer();
    mlir::Value Offset = Add ? mlir::cast<PtrAddOp>(Op).getOffset() :
                               mlir::cast<PtrSubOp>(Op).getOffset();
    auto Index = Offset.getDefiningOp<ImmediateOp>();
    auto PointerT = unwrapped_dyn_cast<PointerType>(Base.getType());
    MetaAddress Address = constantPointer(Base);
    if (not Index or not PointerT or not Address.isValid())
      return MetaAddress::invalid();
    uint64_t Size = getObjectSizeOrZero(PointerT.getPointeeType());
    if (Size == 0)
      return MetaAddress::invalid();
    int64_t Bytes = Index.getValue().getSExtValue()
                    * static_cast<int64_t>(Size);
    return Address + (Add ? Bytes : -Bytes);
  }

  return MetaAddress::invalid();
}

/// Whether a use of \p Value reads it, rather than writing it or taking its
/// address
static bool onlyRead(mlir::Value Value) {
  for (mlir::OpOperand &Use : Value.getUses()) {
    mlir::Operation *User = Use.getOwner();
    if (mlir::isa<AddressofOp,
                  IncrementOp,
                  DecrementOp,
                  PostIncrementOp,
                  PostDecrementOp>(User))
      return false;
    if (mlir::isa<AssignOp>(User) and Use.getOperandNumber() == 0)
      return false;
  }
  return true;
}

/// A float literal of type \p Type with the value \p Value, negated when
/// negative; none for an infinity or a NaN
static mlir::Value makeFloat(mlir::PatternRewriter &Rewriter,
                             mlir::Location Loc,
                             FloatType Type,
                             llvm::APFloat Value) {
  if (not Value.isFinite())
    return {};
  bool Negative = Value.isNegative();
  if (Negative)
    Value.changeSign();
  auto Attribute = mlir::FloatAttr::get(Type.getBuiltinFloatType(), Value);
  mlir::Value Result = Rewriter.create<FImmediateOp>(Loc, Type, Attribute);
  if (Negative)
    Result = Rewriter.create<FNegOp>(Loc, Type, Result);
  return Result;
}

/// Whether some segment holds \p Value, read as an address
static bool isSegmentAddress(const model::Binary &Binary, uint64_t Value) {
  for (const model::Segment &Segment : Binary.Segments())
    if (Segment.StartAddress().address() <= Value
        and Value < Segment.StartAddress().address() + Segment.VirtualSize())
      return true;
  return false;
}

/// A scalar read from a fixed place in a read-only segment is the value the
/// binary holds there: an integer becomes an integer literal, and a float, or
/// an integer whose only use reinterprets it as a float, a float literal. An
/// integer of pointer size whose value is an address in a segment stays a
/// read, since it is more likely a pointer the loader relocates than a number.
/// The read is an indirection, a member access or a subscript.
template<typename ReadOp>
class ReadOnlyConstantPattern : public mlir::OpRewritePattern<ReadOp> {
  RawBinaryView &BinaryView;

public:
  ReadOnlyConstantPattern(mlir::MLIRContext *Context,
                          RawBinaryView &BinaryView) :
    mlir::OpRewritePattern<ReadOp>(Context), BinaryView(BinaryView) {}

  mlir::LogicalResult
  matchAndRewrite(ReadOp Read, mlir::PatternRewriter &Rewriter) const override {
    mlir::Type Type = Read.getType();
    auto Integer = unwrapped_dyn_cast<IntegerType>(Type);
    auto Float = unwrapped_dyn_cast<FloatType>(Type);
    if (not Integer and not Float)
      return mlir::failure();

    uint64_t Size = getObjectSizeOrZero(Type);
    if (Size != 1 and Size != 2 and Size != 4 and Size != 8)
      return mlir::failure();

    const model::Binary &Binary = BinaryView.binary();
    if (not model::Architecture::isLittleEndian(Binary.Architecture()))
      return mlir::failure();

    MetaAddress Address = constantObject(Read.getResult());
    if (not Address.isValid())
      return mlir::failure();
    // A read at a fixed place that is not folded says why
    auto Reject = [&](llvm::StringRef Why) {
      revng_log(Log, "Not folding the read at " << Address.toString() << ": "
                                                 << Why);
      return mlir::failure();
    };
    if (not BinaryView.isReadOnly(Address, Size))
      return Reject("not in a read-only segment");
    if (BinaryView.isInRelro(Address, Size))
      return Reject("in a RELRO range");
    if (not onlyRead(Read))
      return Reject("written or its address taken");

    auto Bytes = BinaryView.getByAddress(Address, Size);
    if (not Bytes or Bytes->size() != Size)
      return Reject("no bytes in the file");
    uint64_t Raw = 0;
    for (uint64_t I = 0; I < Size; ++I)
      Raw |= static_cast<uint64_t>((*Bytes)[I]) << (8 * I);
    llvm::APInt Bits(Size * 8, Raw);

    // A float read through an integer's type
    if (Integer and Read->hasOneUse())
      if (auto Cast = mlir::dyn_cast<BitCastOp>(*Read->user_begin()))
        if (auto Target = unwrapped_dyn_cast<FloatType>(Cast.getType());
            Target and getObjectSizeOrZero(Target) == Size) {
          Rewriter.setInsertionPoint(Cast);
          llvm::APFloat Value(Target.getFloatSemantics(), Bits);
          if (mlir::Value Literal = makeFloat(Rewriter,
                                              Cast.getLoc(),
                                              removeConst(Target),
                                              Value)) {
            revng_log(Log, "Float constant at " << Address.toString());
            Rewriter.replaceOp(Cast, Literal);
            Rewriter.eraseOp(Read);
            return mlir::success();
          }
          return Reject("not a finite float");
        }

    Rewriter.setInsertionPoint(Read);
    if (Float) {
      llvm::APFloat Value(Float.getFloatSemantics(), Bits);
      mlir::Value Literal = makeFloat(Rewriter,
                                      Read.getLoc(),
                                      removeConst(Float),
                                      Value);
      if (not Literal)
        return Reject("not a finite float");
      revng_log(Log, "Float constant at " << Address.toString());
      Rewriter.replaceOp(Read, Literal);
      return mlir::success();
    }

    // A pointer read as an integer, as from a table of pointers: a null one
    // becomes a null pointer, and any other stays a read, being an address
    if (Read->hasOneUse())
      if (auto Cast = mlir::dyn_cast<BitCastOp>(*Read->user_begin()))
        if (unwrapped_isa<PointerType>(Cast.getType())) {
          if (not Bits.isZero())
            return Reject("a pointer");
          Rewriter.setInsertionPoint(Cast);
          revng_log(Log, "Null pointer at " << Address.toString());
          Rewriter.replaceOpWithNewOp<NullOp>(Cast, Cast.getType());
          Rewriter.eraseOp(Read);
          return mlir::success();
        }

    uint64_t
      PointerSize = model::Architecture::getPointerSize(Binary.Architecture());
    if (Size == PointerSize and isSegmentAddress(Binary, Raw))
      return Reject("an address in a segment");

    revng_log(Log, "Integer constant at " << Address.toString());
    Rewriter.replaceOpWithNewOp<ImmediateOp>(Read, removeConst(Integer), Bits);
    return mlir::success();
  }
};

} // namespace

namespace revng::pypeline::piperuns {

void EmitReadOnlyConstants::runOnCliftFunction(const model::Function &Function,
                                               clift::FunctionOp MLIRFunction) {
  mlir::MLIRContext *Context = MLIRFunction.getContext();

  mlir::RewritePatternSet Patterns(Context);
  Patterns.add<ReadOnlyConstantPattern<IndirectionOp>,
               ReadOnlyConstantPattern<DirectAccessOp>,
               ReadOnlyConstantPattern<SubscriptOp>>(Context, BinaryView);

  if (mlir::applyPatternsAndFoldGreedily(MLIRFunction, std::move(Patterns))
        .failed())
    revng_abort("emit-read-only-constants did not converge");
}

} // namespace revng::pypeline::piperuns

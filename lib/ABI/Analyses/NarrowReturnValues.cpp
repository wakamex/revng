//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <map>
#include <set>

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/DemandedBits.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"

#include "revng/ABI/Analyses/NarrowReturnValues.h"
#include "revng/Model/Binary.h"
#include "revng/Model/CABIFunctionDefinition.h"
#include "revng/Model/IRHelpers.h"
#include "revng/Model/PrimitiveType.h"
#include "revng/Model/StructDefinition.h"
#include "revng/Support/Debug.h"
#include "revng/Support/IRHelpers.h"

using namespace llvm;
using namespace llvm::PatternMatch;

// A function returning a flag or an Option's tag sets the low byte of a
// register and leaves the rest of it as it was, which the C printed as
// `x & -0x100 | flag` wherever the full register is returned, as callers read
// only the low byte. This analysis reads every function's isolated IR, finds
// for each function called directly which bits of its return value its
// callers use, and narrows a 64-bit return value, or a 64-bit field of a
// returned struct, that callers read only the low byte of to 8 bits in the
// model; the passes before the C then drop what computed the other bits.
//
// A caller stores a returned struct into a stack slot and loads its fields;
// the bits of a load that matter are what DemandedBits says the function uses
// of it. A function whose address is used for anything but a direct call
// keeps its return value, as does a prototype or a returned struct shared
// with a function that does not qualify. A call through a function pointer
// kept in data, such as a vtable's, is not seen: for a value this narrows,
// the other bits are what the register held before, in the binary too.

static Logger Log("narrow-return-values");

namespace {

/// The bits of each function's return value its callers use, by bit
struct Demand {
  BitVector Bits;
  bool Unknown = false;

  void use(uint64_t BitOffset, const APInt &Used) {
    if (Bits.size() < BitOffset + Used.getBitWidth())
      Bits.resize(BitOffset + Used.getBitWidth());
    for (unsigned I = 0; I < Used.getBitWidth(); ++I)
      if (Used[I])
        Bits.set(BitOffset + I);
  }

  bool usesAny(uint64_t BitOffset, uint64_t Width) const {
    for (uint64_t I = BitOffset; I < BitOffset + Width; ++I)
      if (I < Bits.size() and Bits.test(I))
        return true;
    return false;
  }

  bool usesBeyond(uint64_t BitOffset, uint64_t Width, uint64_t Low) const {
    for (uint64_t I = BitOffset + Low; I < BitOffset + Width; ++I)
      if (I < Bits.size() and Bits.test(I))
        return true;
    return false;
  }
};

/// The constant offset of \p Pointer from \p Base, if it is one
std::optional<int64_t>
offsetFrom(Value *Pointer, Value *Base, const DataLayout &DL) {
  int64_t Offset = 0;
  for (unsigned Depth = 0; Depth < 4; ++Depth) {
    if (Pointer == Base)
      return Offset;
    Value *X = nullptr;
    const APInt *K = nullptr;
    if (match(Pointer, m_IntToPtr(m_Value(X)))
        or match(Pointer, m_PtrToInt(m_Value(X)))) {
      Pointer = X;
    } else if (match(Pointer, m_Add(m_Value(X), m_APInt(K)))) {
      Offset += K->getSExtValue();
      Pointer = X;
    } else if (auto *GEP = dyn_cast<GEPOperator>(Pointer)) {
      APInt Delta(64, 0);
      if (not GEP->accumulateConstantOffset(DL, Delta))
        return std::nullopt;
      Offset += Delta.getSExtValue();
      Pointer = GEP->getPointerOperand();
    } else {
      return std::nullopt;
    }
  }
  return std::nullopt;
}

/// Record what \p Caller uses of each direct call's return value
void gather(Function &Caller, std::map<const Function *, Demand> &Demands) {
  if (Caller.isDeclaration())
    return;
  DominatorTree DT(Caller);
  AssumptionCache AC(Caller);
  DemandedBits DB(Caller, AC, DT);

  // The stack slots each call's returned struct is stored in
  std::map<AllocaInst *, SmallVector<const Function *, 2>> Slots;
  for (Instruction &I : instructions(Caller)) {
    auto *Call = dyn_cast<CallInst>(&I);
    Function *Callee = Call ? Call->getCalledFunction() : nullptr;
    if (not Callee or not Callee->getMetadata(FunctionEntryMDName)
        or Call->getType()->isVoidTy())
      continue;
    Demand &D = Demands[Callee];
    if (Call->getType()->isIntegerTy()) {
      D.use(0, DB.getDemandedBits(Call));
      continue;
    }
    for (User *U : Call->users()) {
      auto *Store = dyn_cast<StoreInst>(U);
      auto *Slot = Store ? dyn_cast<AllocaInst>(Store->getPointerOperand()) :
                           nullptr;
      if (not Slot) {
        D.Unknown = true;
        continue;
      }
      Slots[Slot].push_back(Callee);
    }
  }

  // Each load from such a slot counts for every function whose result the slot
  // holds; any other use of the slot's address counts as all of it
  for (auto &[Slot, Callees] : Slots) {
    SmallVector<Value *, 8> Worklist{ Slot };
    SmallPtrSet<Value *, 8> Seen;
    bool Escapes = false;
    while (not Worklist.empty() and not Escapes) {
      Value *V = Worklist.pop_back_val();
      if (not Seen.insert(V).second)
        continue;
      for (User *U : V->users()) {
        if (auto *Load = dyn_cast<LoadInst>(U)) {
          auto Offset = offsetFrom(Load->getPointerOperand(),
                                   Slot,
                                   Caller.getParent()->getDataLayout());
          if (not Offset or *Offset < 0 or not Load->getType()->isIntegerTy()) {
            Escapes = true;
            break;
          }
          for (const Function *Callee : Callees)
            Demands[Callee].use(*Offset * 8, DB.getDemandedBits(Load));
        } else if (auto *Store = dyn_cast<StoreInst>(U);
                   Store and Store->getValueOperand() != V) {
          continue;
        } else if (isa<PtrToIntInst, IntToPtrInst, GetElementPtrInst>(U)
                   or match(U, m_Add(m_Value(), m_ConstantInt()))) {
          Worklist.push_back(U);
        } else if (auto *Intrinsic = dyn_cast<IntrinsicInst>(U);
                   Intrinsic and Intrinsic->isLifetimeStartOrEnd()) {
          continue;
        } else {
          Escapes = true;
          break;
        }
      }
    }
    if (Escapes)
      for (const Function *Callee : Callees)
        Demands[Callee].Unknown = true;
  }

  // A function whose address is used for anything but a direct call
  for (Function &F : *Caller.getParent())
    if (F.getMetadata(FunctionEntryMDName))
      for (User *U : F.users())
        if (auto *Call = dyn_cast<CallInst>(U);
            not Call or Call->getCalledOperand() != &F)
          Demands[&F].Unknown = true;
}

/// A 64-bit primitive that is only read as its low byte becomes 8 bits wide
bool narrow(model::UpcastableType &Type) {
  auto *Primitive = llvm::dyn_cast<model::PrimitiveType>(Type.get());
  if (not Primitive or Primitive->Size() != 8 or Primitive->IsConst())
    return false;
  using PK = model::PrimitiveKind::Values;
  PK Kind = Primitive->PrimitiveKind();
  if (Kind == PK::Float or Kind == PK::Void)
    return false;
  if (Kind == PK::PointerOrNumber)
    Kind = PK::Number;
  Type = model::PrimitiveType::make(Kind, 1);
  return true;
}

} // namespace

namespace revng::pypeline::analyses {

llvm::Error NarrowReturnValues::run(Model &Model,
                                    const Request &Incoming,
                                    llvm::StringRef Configuration,
                                    LLVMFunctionContainer &Modules) {
  model::Binary &Binary = *Model.get().get();

  // What callers use, by the address of the function they call
  std::map<MetaAddress, Demand> ByEntry;
  for (const ObjectID *Object : Incoming[0]) {
    llvm::Module &M = Modules.getModule(*Object);
    std::map<const Function *, Demand> Demands;
    for (Function &F : M)
      gather(F, Demands);
    for (auto &[F, D] : Demands) {
      MetaAddress Entry = getMetaAddressMetadata(F, FunctionEntryMDName);
      if (not Entry.isValid())
        continue;
      Demand &Total = ByEntry[Entry];
      Total.Unknown |= D.Unknown;
      if (Total.Bits.size() < D.Bits.size())
        Total.Bits.resize(D.Bits.size());
      Total.Bits |= D.Bits;
    }
  }

  // How many functions share each prototype, and prototypes each struct
  std::map<const model::TypeDefinition *, unsigned> Users, Returned;
  for (model::Function &F : Binary.Functions())
    if (auto *Prototype = F.prototype()) {
      if (++Users[Prototype] > 1)
        continue;
      if (auto *CABI = llvm::dyn_cast<model::CABIFunctionDefinition>(Prototype))
        if (not CABI->ReturnType().isEmpty())
          if (auto *Struct = CABI->ReturnType()->skipToDefinition())
            ++Returned[Struct];
    }

  // A copy of a definition of the model, recorded under a new ID
  auto Copy = [&](const model::TypeDefinition &Definition) {
    auto Original = Binary.TypeDefinitions().at(Definition.key()).copy();
    Original->ID() = uint64_t(-1);
    return Binary.recordNewType(std::move(Original));
  };

  unsigned Narrowed = 0;
  for (model::Function &F : Binary.Functions()) {
    auto *CABI = llvm::dyn_cast_or_null<model::CABIFunctionDefinition>(
      F.prototype());
    if (not CABI or CABI->ReturnType().isEmpty())
      continue;
    auto It = ByEntry.find(F.Entry());
    if (It == ByEntry.end() or It->second.Unknown)
      continue;
    const Demand &D = It->second;

    // What can narrow: the return value, or the struct's fields
    auto *Return = CABI->ReturnType().get();
    auto *Struct = llvm::dyn_cast_or_null<model::StructDefinition>(
      CABI->ReturnType()->skipToDefinition());
    auto Narrows = [&](uint64_t Offset, const model::UpcastableType &Type) {
      auto *Primitive = llvm::dyn_cast<model::PrimitiveType>(Type.get());
      // Callers read its low byte and nothing more: a value nobody reads
      // stays as it is
      return Primitive and Primitive->Size() == 8
             and D.usesAny(Offset * 8, 8)
             and not D.usesBeyond(Offset * 8, 64, 8);
    };
    bool Any = false;
    if (llvm::isa<model::PrimitiveType>(Return))
      Any = Narrows(0, CABI->ReturnType());
    else if (Struct)
      for (const model::StructField &Field : Struct->Fields())
        Any |= Narrows(Field.Offset(), Field.Type());
    if (not Any)
      continue;

    // A function sharing its prototype or its struct gets copies of its own
    model::CABIFunctionDefinition *Target = const_cast<
      model::CABIFunctionDefinition *>(CABI);
    if (Users[CABI] > 1 or (Struct and Returned[Struct] > 1)) {
      auto &&[Definition, Type] = Copy(*CABI);
      Target = llvm::cast<model::CABIFunctionDefinition>(&Definition);
      F.Prototype() = Type;
      if (Struct) {
        auto &&[StructCopy, StructType] = Copy(*Struct);
        Target->ReturnType() = StructType;
        Struct = llvm::cast<model::StructDefinition>(&StructCopy);
      }
    }

    if (llvm::isa<model::PrimitiveType>(Target->ReturnType().get())) {
      Narrowed += narrow(Target->ReturnType());
    } else if (Struct) {
      auto &Fields = const_cast<model::StructDefinition *>(Struct)->Fields();
      for (model::StructField &Field : Fields)
        if (Narrows(Field.Offset(), Field.Type()))
          Narrowed += narrow(Field.Type());
    }
    revng_log(Log, "Narrowed the return value of " << F.Entry().toString());
  }
  revng_log(Log, "Narrowed " << Narrowed << " return values and fields");
  return llvm::Error::success();
}

} // namespace revng::pypeline::analyses

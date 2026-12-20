//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <map>
#include <set>
#include <string>

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/SmallPtrSet.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/DemandedBits.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instructions.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/Support/KnownBits.h"

#include "revng/ABI/Analyses/NarrowPrototypes.h"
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
// An argument is narrowed the same way from what the function itself reads of
// it: DemandedBits of each use, or, where the function passes the argument
// on unchanged to another function, what that function reads of it, solved
// over all functions. A 64-bit argument read only as its low byte becomes 8
// bits wide, and trailing arguments nothing reads are dropped, so callers stop
// computing what they passed, as a register a loop merged a flag into that
// two functions pass on unread. An argument in the middle keeps its place, as
// later ones are placed by position.
//
// A caller stores a returned struct into a stack slot and loads its fields;
// the bits of a load that matter are what DemandedBits says the function uses
// of it. A function whose address is used for anything but a direct call
// keeps its return value, as does a prototype or a returned struct shared
// with a function that does not qualify.
//
// A call through a pointer, such as a vtable's, has no callee to read, but its
// caller shows the argument's width: setting only the low byte of an argument
// register, as `mov r8b, 1` does, keeps the rest of whatever the register held,
// which the C printed as `x & ~0xFFULL | 0x1ULL`; a compiler does that only for
// an argument of at most 8 bits. A call-site prototype gets an 8-bit argument
// where every call using it passes such a merge; when a function has the same
// prototype, its call sites get a narrowed copy.
// For a value this narrows, the other bits are what the register held before,
// in the binary too.

static Logger Log("narrow-prototypes");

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

/// What a function reads of each of its arguments itself, and the callee
/// arguments it passes each one to unchanged
struct ArgumentUse {
  std::vector<APInt> Own;
  /// For each argument, the callees' entries and argument indices
  std::vector<std::vector<std::pair<MetaAddress, unsigned>>> PassedTo;
};

/// Record what \p Caller uses of each direct call's return value, and of its
/// own arguments
/// Whether \p V sets only the low byte of a register: `(X & ~0xFF) | Y`, with
/// Y known to fit in 8 bits
bool mergesLowByte(Value *V, const DataLayout &DL) {
  Value *Low = nullptr;
  if (not match(V,
                m_c_Or(m_c_And(m_Value(), m_SpecificInt(~uint64_t(0xFF))),
                       m_Value(Low))))
    return false;
  return computeKnownBits(Low, DL).countMinLeadingZeros()
         >= Low->getType()->getIntegerBitWidth() - 8;
}

/// For each call-site prototype, by its reference, which arguments every
/// indirect call using it passes as a low-byte merge
using IndirectMerges = std::map<std::string, std::vector<bool>>;

void gather(Function &Caller,
            std::map<const Function *, Demand> &Demands,
            std::map<MetaAddress, ArgumentUse> &Arguments,
            IndirectMerges &Merges) {
  if (Caller.isDeclaration())
    return;
  DominatorTree DT(Caller);
  AssumptionCache AC(Caller);
  DemandedBits DB(Caller, AC, DT);

  const DataLayout &DL = Caller.getParent()->getDataLayout();
  for (Instruction &I : instructions(Caller)) {
    auto *Call = dyn_cast<CallInst>(&I);
    if (not Call or Call->getCalledFunction() != nullptr
        or not Call->hasMetadata(PrototypeMDName))
      continue;
    std::string Key = fromStringMetadata(Call, PrototypeMDName).str();
    std::vector<bool> Here;
    for (Value *Argument : Call->args())
      Here.push_back(Argument->getType()->isIntegerTy(64)
                     and mergesLowByte(Argument, DL));
    auto [It, New] = Merges.try_emplace(Key, Here);
    if (New)
      continue;
    if (It->second.size() != Here.size())
      It->second.assign(It->second.size(), false);
    else
      for (unsigned Index = 0; Index < Here.size(); ++Index)
        It->second[Index] = It->second[Index] and Here[Index];
  }

  MetaAddress Self = getMetaAddressMetadata(&Caller, FunctionEntryMDName);
  if (Self.isValid()) {
    ArgumentUse &Use = Arguments[Self];
    for (Argument &A : Caller.args()) {
      unsigned Width = A.getType()->isIntegerTy() ?
                         A.getType()->getIntegerBitWidth() :
                         64;
      APInt Own(Width, 0);
      std::vector<std::pair<MetaAddress, unsigned>> Passed;
      for (llvm::Use &U : A.uses()) {
        auto *Call = dyn_cast<CallInst>(U.getUser());
        Function *Callee = Call ? Call->getCalledFunction() : nullptr;
        MetaAddress Target = Callee ? getMetaAddressMetadata(Callee,
                                                            FunctionEntryMDName) :
                                      MetaAddress::invalid();
        if (Call and Call->isArgOperand(&U) and Target.isValid()) {
          Passed.push_back({ Target, Call->getArgOperandNo(&U) });
          continue;
        }
        // DemandedBits answers for users with an integer result; a store, a
        // return or another call reads all of it
        if (A.getType()->isIntegerTy() and U.getUser()->getType()->isIntegerTy())
          Own |= DB.getDemandedBits(&U);
        else
          Own.setAllBits();
      }
      Use.Own.push_back(Own);
      Use.PassedTo.push_back(std::move(Passed));
    }
  }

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

llvm::Error NarrowPrototypes::run(Model &Model,
                                  const Request &Incoming,
                                  llvm::StringRef Configuration,
                                  LLVMFunctionContainer &Modules) {
  model::Binary &Binary = *Model.get().get();

  // What callers use, by the address of the function they call, and what each
  // function reads of its arguments
  std::map<MetaAddress, Demand> ByEntry;
  std::map<MetaAddress, ArgumentUse> Arguments;
  IndirectMerges Merges;
  for (const ObjectID *Object : Incoming[0]) {
    llvm::Module &M = Modules.getModule(*Object);
    std::map<const Function *, Demand> Demands;
    for (Function &F : M)
      gather(F, Demands, Arguments, Merges);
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

  // An argument passed on unchanged is read as much as the argument it
  // becomes: grow each argument's bits by its callees' until nothing changes.
  // A callee or an argument index without its own record reads everything.
  std::map<MetaAddress, std::vector<APInt>> Reads;
  for (auto &[Entry, Use] : Arguments)
    Reads[Entry] = Use.Own;
  for (bool Changed = true; Changed;) {
    Changed = false;
    for (auto &[Entry, Use] : Arguments)
      for (unsigned I = 0; I < Use.PassedTo.size(); ++I)
        for (auto [Callee, Index] : Use.PassedTo[I]) {
          APInt &Mine = Reads[Entry][I];
          APInt Before = Mine;
          auto It = Reads.find(Callee);
          if (It == Reads.end() or Index >= It->second.size()
              or It->second[Index].getBitWidth() != Mine.getBitWidth())
            Mine.setAllBits();
          else
            Mine |= It->second[Index];
          Changed |= Mine != Before;
        }
  }

  // How many functions share each prototype, which prototypes calls through
  // pointers use, and how many prototypes share each struct. What a function
  // reads says nothing about the other functions such a call reaches.
  std::map<const model::TypeDefinition *, unsigned> Users, Returned;
  std::set<const model::TypeDefinition *> CallSiteTypes;
  auto CountStruct = [&Returned](const model::TypeDefinition *Prototype) {
    auto *CABI = llvm::dyn_cast<model::CABIFunctionDefinition>(Prototype);
    if (CABI != nullptr and not CABI->ReturnType().isEmpty())
      if (auto *Struct = CABI->ReturnType()->skipToDefinition())
        ++Returned[Struct];
  };
  for (model::Function &F : Binary.Functions())
    if (auto *Prototype = F.prototype())
      if (++Users[Prototype] == 1)
        CountStruct(Prototype);
  for (model::Function &F : Binary.Functions())
    for (model::CallSitePrototype &Site : F.CallSitePrototypes())
      if (auto *Prototype = Site.prototype())
        if (CallSiteTypes.insert(Prototype).second
            and not Users.contains(Prototype))
          CountStruct(Prototype);

  // A copy of a definition of the model, recorded under a new ID
  auto Copy = [&](const model::TypeDefinition &Definition) {
    auto Original = Binary.TypeDefinitions().at(Definition.key()).copy();
    Original->ID() = uint64_t(-1);
    return Binary.recordNewType(std::move(Original));
  };

  auto IsWide = [](const model::UpcastableType &Type) {
    auto *Primitive = llvm::dyn_cast<model::PrimitiveType>(Type.get());
    return Primitive and Primitive->Size() == 8
           and Primitive->PrimitiveKind() != model::PrimitiveKind::Float;
  };

  unsigned NarrowedReturns = 0, NarrowedArguments = 0, Dropped = 0;
  for (model::Function &F : Binary.Functions()) {
    auto *CABI = llvm::dyn_cast_or_null<model::CABIFunctionDefinition>(
      F.prototype());
    if (not CABI)
      continue;

    // The return value, or the struct's fields, that callers read only the
    // low byte of; a value nobody reads stays as it is
    const model::StructDefinition *Struct = nullptr;
    std::set<uint64_t> ReturnOffsets;
    if (auto It = ByEntry.find(F.Entry());
        not CABI->ReturnType().isEmpty() and It != ByEntry.end()
        and not It->second.Unknown) {
      const Demand &D = It->second;
      auto Narrows = [&](uint64_t Offset, const model::UpcastableType &Type) {
        return IsWide(Type) and D.usesAny(Offset * 8, 8)
               and not D.usesBeyond(Offset * 8, 64, 8);
      };
      Struct = llvm::dyn_cast_or_null<model::StructDefinition>(
        CABI->ReturnType()->skipToDefinition());
      if (llvm::isa<model::PrimitiveType>(CABI->ReturnType().get())) {
        if (Narrows(0, CABI->ReturnType()))
          ReturnOffsets.insert(0);
      } else if (Struct) {
        for (const model::StructField &Field : Struct->Fields())
          if (Narrows(Field.Offset(), Field.Type()))
            ReturnOffsets.insert(Field.Offset());
      }
    }

    // The arguments the function reads only the low byte of, and the trailing
    // ones it does not read at all, when its IR has one argument for each
    std::set<uint64_t> ArgumentIndices;
    uint64_t KeepArguments = CABI->Arguments().size();
    if (auto It = Reads.find(F.Entry());
        It != Reads.end() and It->second.size() == CABI->Arguments().size()) {
      const std::vector<APInt> &Read = It->second;
      for (const model::Argument &Argument : CABI->Arguments()) {
        const APInt &Bits = Read[Argument.Index()];
        if (IsWide(Argument.Type()) and Bits.getBitWidth() == 64
            and not Bits.isZero() and Bits.getActiveBits() <= 8)
          ArgumentIndices.insert(Argument.Index());
      }
      while (KeepArguments > 0) {
        const model::Argument &Last = CABI->Arguments().at(KeepArguments - 1);
        if (not IsWide(Last.Type()) or not Read[KeepArguments - 1].isZero())
          break;
        --KeepArguments;
      }
    }
    bool DropsArguments = KeepArguments < CABI->Arguments().size();
    if (ReturnOffsets.empty() and ArgumentIndices.empty() and not DropsArguments)
      continue;

    // A function sharing its prototype, with a function or with a call through
    // a pointer, or its struct gets copies of its own
    auto *Target = const_cast<model::CABIFunctionDefinition *>(CABI);
    bool CopyStruct = Struct and not ReturnOffsets.empty()
                      and Returned[Struct] > 1;
    if (Users[CABI] > 1 or CallSiteTypes.contains(CABI) or CopyStruct) {
      auto &&[Definition, Type] = Copy(*CABI);
      Target = llvm::cast<model::CABIFunctionDefinition>(&Definition);
      F.Prototype() = Type;
      if (Struct and not ReturnOffsets.empty()) {
        auto &&[StructCopy, StructType] = Copy(*Struct);
        Target->ReturnType() = StructType;
        Struct = llvm::cast<model::StructDefinition>(&StructCopy);
      }
    }

    if (not ReturnOffsets.empty()) {
      if (llvm::isa<model::PrimitiveType>(Target->ReturnType().get())) {
        NarrowedReturns += narrow(Target->ReturnType());
      } else {
        auto &Fields = const_cast<model::StructDefinition *>(Struct)->Fields();
        for (model::StructField &Field : Fields)
          if (ReturnOffsets.contains(Field.Offset()))
            NarrowedReturns += narrow(Field.Type());
      }
    }
    for (model::Argument &Argument : Target->Arguments())
      if (ArgumentIndices.contains(Argument.Index())
          and Argument.Index() < KeepArguments)
        NarrowedArguments += narrow(Argument.Type());
    while (Target->Arguments().size() > KeepArguments) {
      Target->Arguments().erase(Target->Arguments().size() - 1);
      ++Dropped;
    }
    revng_log(Log, "Narrowed the prototype of " << F.Entry().toString());
  }
  // Call-site prototypes no function has, from what their callers pass
  unsigned NarrowedCallSiteArguments = 0;
  for (auto &[Key, Merged] : Merges) {
    if (llvm::find(Merged, true) == Merged.end())
      continue;
    auto Reference = model::TypeDefinitionReference::fromString(&Binary, Key);
    auto *CABI = llvm::dyn_cast_or_null<model::CABIFunctionDefinition>(
      Reference.get());
    if (not CABI or CABI->Arguments().size() != Merged.size())
      continue;
    bool Narrows = false;
    for (const model::Argument &Argument : CABI->Arguments())
      Narrows |= Merged[Argument.Index()] and IsWide(Argument.Type());
    if (not Narrows)
      continue;

    // A prototype a function also has stays as it is for the function: the
    // call sites get a narrowed copy
    auto *Target = CABI;
    if (Users.contains(CABI)) {
      auto &&[Definition, Type] = Copy(*CABI);
      Target = llvm::cast<model::CABIFunctionDefinition>(&Definition);
      for (model::Function &F : Binary.Functions())
        for (model::CallSitePrototype &Site : F.CallSitePrototypes())
          if (Site.prototype() == CABI)
            Site.Prototype() = Type.copy();
    }
    for (model::Argument &Argument : Target->Arguments())
      if (Merged[Argument.Index()] and IsWide(Argument.Type()))
        NarrowedCallSiteArguments += narrow(Argument.Type());
  }

  revng_log(Log,
            "Narrowed " << NarrowedReturns << " return values and fields, "
                        << NarrowedArguments << " arguments, dropped "
                        << Dropped << " unread trailing arguments, narrowed "
                        << NarrowedCallSiteArguments
                        << " arguments of call-site prototypes");
  return llvm::Error::success();
}

} // namespace revng::pypeline::analyses

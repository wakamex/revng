//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "revng/ABI/FunctionType/Layout.h"
#include "revng/ABI/ModelHelpers.h"
#include "revng/Model/FunctionTags.h"
#include "revng/Model/IRHelpers.h"
#include "revng/Model/NameBuilder.h"
#include "revng/SegmentReferences/EmitFunctionPointers.h"
#include "revng/SegmentReferences/SegmentUsesEnumerator.h"
#include "revng/Pipebox/Helpers.h"
#include "revng/Support/IRBuilder.h"
#include "revng/Support/IRHelpers.h"
#include "revng/Support/MetaAddress/MetaAddressRange.h"

using namespace llvm;

static Logger Log("emit-function-pointers");

using Target = revng::pypeline::piperuns::EmitFunctionPointers::Target;
using SlotMap = revng::pypeline::piperuns::EmitFunctionPointers::SlotMap;

/// Replaces segment uses that happen to point to existing model functions with
/// references to the function itself.
///
/// \note Do not run this before segregate-stack-access, this function needs to
///       create LLVM functions on the fly and it does so assuming we're dealing
///       with the final form of LLVM functions.
class EmitFunctionPointers {
private:
  const model::Binary &Binary;
  MetaAddressRangeSet ExecutableRanges;
  SegmentUsesEnumerator SegmentUses;
  const SlotMap &Slots;

public:
  EmitFunctionPointers(const model::Binary &Binary, const SlotMap &Slots) :
    Binary(Binary),
    ExecutableRanges(Binary.executableRanges()),
    SegmentUses(Binary, SegmentUsesEnumerator::SegmentAccess::ExecutableOnly),
    Slots(Slots) {}

  void run(llvm::Module &M,
           model::Architecture::Values Architecture,
           llvm::Function *LimitTo = nullptr) {
    revng::IRBuilder B(M.getContext());

    if (not Slots.empty())
      replaceSlotReads(M, LimitTo);

    for (auto &&SegmentUse : SegmentUses.getUses(M, LimitTo)) {
      auto Address = SegmentUse.Address;
      auto &Use = SegmentUse.TheUse;
      revng_log(Log,
                "Considering segment use " << getName(Use->getUser())
                                           << ". Address is "
                                           << Address.toString() << ".");
      LoggerIndent Indent(Log);

      // Check if it falls in an executable segment
      //
      // We could skip doing this, but this reduces the amount of invalidation
      // data we track due to the next check.
      if (not ExecutableRanges.contains(Address)) {
        revng_log(Log, "Not executable, bailing out");
        continue;
      }

      // Check if it matches a function entry
      using model::Function;
      auto PC = MetaAddress::fromPC(Architecture,
                                    Address.address(),
                                    Address.epoch(),
                                    Address.addressSpace());
      revng_log(Log, "Looking for function " << PC.toString());
      const Function *Function = Binary.Functions().tryGet(PC);
      if (Function == nullptr) {
        revng_log(Log, "No corresponding function entry, bailing out");
        continue;
      }

      // A call through this address uses the call-site prototype. Turning it
      // into a direct call is only valid if that matches the function's own
      // prototype: the rest of the pipeline takes a direct call's arguments
      // and return values from the callee.
      FunctionType &FT = functionTypeFor(M, *Function);
      auto *Call = dyn_cast<CallBase>(Use->getUser());
      if (Call != nullptr and Call->isCallee(Use)
          and Call->getFunctionType() != &FT) {
        revng_log(Log,
                  "Called with a different prototype than the function's, "
                  "bailing out");
        continue;
      }

      // OK, this is a pointer to a function entry, let's get the LLVM
      // function
      llvm::Function &LLVMFunction = getOrCreateFunctionFor(M, *Function, FT);

      // And let's emit a reference to it
      B.SetInsertPoint(cast<Instruction>(Use->getUser()));
      Type *UseType = Use->get()->getType();
      Value *NewValue = nullptr;
      if (UseType->isIntegerTy()) {
        NewValue = B.CreatePtrToInt(&LLVMFunction, UseType);
      } else {
        revng_assert(UseType->isPointerTy());
        NewValue = &LLVMFunction;
      }

      revng_log(Log, "Replacing with function reference");
      Use->set(NewValue);
    }
  }

private:
  /// Compilers call through a slot whose value they keep in a register, as in a
  /// loop that frees a list, so the read of the slot and its call can be apart
  void replaceSlotReads(llvm::Module &M, llvm::Function *LimitTo) const {
    using Enumerator = SegmentUsesEnumerator;
    Enumerator AllUses(Binary, Enumerator::SegmentAccess::All);
    uint64_t PointerSize = getPointerSize(Binary.Architecture());
    const DataLayout &DL = M.getDataLayout();

    for (auto &&[Use, Address] : AllUses.getUses(M, LimitTo)) {
      auto *Load = dyn_cast<LoadInst>(Use->getUser());
      if (Load == nullptr or Load->isVolatile()
          or DL.getTypeStoreSize(Load->getType()) != PointerSize
          or not(Load->getType()->isIntegerTy()
                 or Load->getType()->isPointerTy()))
        continue;

      auto It = Slots.find(Address.toGeneric());
      if (It == Slots.end())
        continue;
      const Target &Pointee = It->second;

      // A weak import the loader does not find leaves zero in its slot, and
      // the program checks for that
      auto IsCheck = [](const User *U) { return isa<ICmpInst>(U); };
      llvm::Function *Reference = nullptr;
      if (Pointee.Entry.isValid()) {
        const auto *Function = Binary.Functions().tryGet(Pointee.Entry);
        if (Function == nullptr)
          continue;
        Reference = &getOrCreateFunctionFor(M,
                                            *Function,
                                            functionTypeFor(M, *Function));
      } else {
        if (llvm::any_of(Load->users(), IsCheck))
          continue;
        Reference = &getOrCreateDynamicFunctionFor(M, Pointee.DynamicFunction);
      }

      revng_log(Log,
                "The slot at " << Address.toString() << " holds "
                               << getName(Reference));
      Constant *Pointer = Reference;
      if (Load->getType()->isIntegerTy())
        Pointer = ConstantExpr::getPtrToInt(Reference, Load->getType());
      Load->replaceAllUsesWith(Pointer);
      Load->eraseFromParent();
    }
  }

  llvm::Function &getOrCreateDynamicFunctionFor(llvm::Module &M,
                                                const std::string &Name) const {
    std::string LLVMName = "dynamic_" + Name;
    if (llvm::Function *Result = M.getFunction(LLVMName))
      return *Result;

    const auto &Imported = Binary.ImportedDynamicFunctions().at(Name);
    auto *Result = llvm::Function::Create(&functionTypeFor(M, Imported),
                                    GlobalValue::ExternalLinkage,
                                    LLVMName,
                                    M);
    FunctionTags::DynamicFunction.addTo(Result);
    return *Result;
  }

  template<typename T>
  FunctionType &functionTypeFor(llvm::Module &M, const T &ModelFunction) const {
    auto *Prototype = Binary.prototypeOrDefault(ModelFunction.prototype());
    auto TheLayout = abi::FunctionType::Layout::make(notNull(Prototype));
    return layoutToLLVMFunctionType(M.getContext(),
                                    Binary.Architecture(),
                                    TheLayout);
  }

  llvm::Function &getOrCreateFunctionFor(llvm::Module &M,
                                         const model::Function &ModelFunction,
                                         FunctionType &FT) const {
    std::string LLVMName = llvmName(ModelFunction);
    llvm::Function *Result = M.getFunction(LLVMName);

    if (Result != nullptr) {
      revng_assert(Result->getFunctionType() == &FT);
    } else {
      Result = Function::Create(&FT, GlobalValue::ExternalLinkage, LLVMName, M);

      // Mark the new declaration exactly like the ones emitted by `Isolate`:
      // the rest of the pipeline recognizes an isolated function through the
      // `Isolated` tag and the function entry metadata. Without them the
      // Clifter treats this declaration as a helper and names it after its
      // LLVM symbol instead of using the name coming from the model.
      FunctionTags::Isolated.addTo(Result);
      setMetaAddressMetadata(Result,
                             FunctionEntryMDName,
                             ModelFunction.Entry());
    }

    return *Result;
  }
};

/// The slots of \p Binary the program cannot change that the loader fills, with
/// one relocation, with the address of a function
static SlotMap collectSlots(const model::Binary &Binary,
                            const RawBinaryView &View) {
  SlotMap Result;
  if (Binary.Architecture() == model::Architecture::Invalid)
    return Result;

  uint64_t PointerSize = getPointerSize(Binary.Architecture());
  std::set<MetaAddress> Ambiguous;
  auto Record = [&](const model::Relocation &Relocation, Target &&Pointee) {
    MetaAddress Address = Relocation.Address();
    if (not Address.isValid())
      return;
    bool IsPointer = Relocation.Type() == model::RelocationType::Absolute
                     and Relocation.Size() == PointerSize;
    bool IsFixed = View.isReadOnly(Address, PointerSize)
                   or View.isInRelro(Address, PointerSize);
    bool New = Result.try_emplace(Address.toGeneric(), std::move(Pointee))
                 .second;
    if (not New or not IsPointer or not IsFixed)
      Ambiguous.insert(Address.toGeneric());
  };

  for (const model::Segment &Segment : Binary.Segments())
    for (const model::Relocation &Relocation : Segment.Relocations()) {
      MetaAddress Pointee = Segment.StartAddress() + Relocation.Addend();
      if (Pointee.isValid())
        Pointee = Pointee.toPC(Binary.Architecture());
      if (Pointee.isValid() and Binary.Functions().contains(Pointee))
        Record(Relocation, { Pointee, "" });
    }

  for (const auto &Function : Binary.ImportedDynamicFunctions())
    for (const model::Relocation &Relocation : Function.Relocations())
      if (Relocation.Addend() == 0)
        Record(Relocation, { MetaAddress::invalid(), Function.Name() });

  for (const MetaAddress &Address : Ambiguous)
    Result.erase(Address);

  return Result;
}

namespace revng::pypeline::piperuns {

EmitFunctionPointers::EmitFunctionPointers(const class Model &Model,
                                           llvm::StringRef Config,
                                           llvm::StringRef DynamicConfig,
                                           const BinariesContainer &Binaries,
                                           LLVMFunctionContainer
                                             &ModuleContainer) :
  LLVMFunctionMixin(ModuleContainer),
  Binary(*Model.get().get()),
  Slots(collectSlots(Binary, makeBinaryView(Model, Binaries))) {
}

void EmitFunctionPointers::runOnLLVMFunction(const model::Function &Function,
                                             llvm::Function &LLVMFunction) {
  ::EmitFunctionPointers Replacer(Binary, Slots);
  Replacer.run(*LLVMFunction.getParent(),
               Function.Entry().arch(),
               &LLVMFunction);
}

} // namespace revng::pypeline::piperuns

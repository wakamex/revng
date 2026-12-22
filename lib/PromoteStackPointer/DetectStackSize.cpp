//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <optional>
#include <string>

#include "llvm/IR/Constants.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/Support/Progress.h"

#include "revng/Model/ABI/Definition.h"
#include "revng/ABI/FunctionType/Layout.h"
#include "revng/Model/FunctionTags.h"
#include "revng/Model/IRHelpers.h"
#include "revng/Model/NameBuilder.h"
#include "revng/Model/Ordering.h"
#include "revng/Model/VerifyHelper.h"
#include "revng/PromoteStackPointer/DetectStackSize.h"
#include "revng/PromoteStackPointer/InstrumentStackAccessesPass.h"
#include "revng/PromoteStackPointer/Markers.h"
#include "revng/Support/Debug.h"

#include "Helpers.h"

using namespace llvm;
using model::RawFunctionDefinition;

static Logger Log("detect-stack-size");

static bool isValidStackSize(uint64_t Size) {
  return 0 < Size and Size < 10 * 1024 * 1024;
}

/// \note The bound collection is performed using signed comparisons
template<bool IsUpperBound>
class BoundCollector {
private:
  std::optional<APInt> Value;

public:
  bool hasValue() const { return Value.has_value(); }

  const APInt &value() const {
    revng_assert(hasValue());
    return *Value;
  }

public:
  void record(const APInt &NewValue) {
    if (not Value.has_value()) {
      Value = NewValue;
    } else {
      if constexpr (IsUpperBound) {
        if (NewValue.sgt(*Value))
          Value = NewValue;
      } else {
        if (NewValue.slt(*Value))
          Value = NewValue;
      }
    }
  }
};

using UpperBoundCollector = BoundCollector<true>;
using LowerBoundCollector = BoundCollector<false>;

template<bool IsUpper>
static void setBound(BoundCollector<IsUpper> &BoundCollector, Value *V) {
  if (isa<UndefValue>(V))
    return;

  const APInt &Bound = cast<ConstantInt>(V)->getValue();
  if (Bound.isMaxSignedValue() or Bound.isMinSignedValue())
    return;

  BoundCollector.record(Bound);
}

struct CallSite {
  std::optional<uint64_t> StackSize;
  model::TypeDefinition::Key CallType{};
};

class FunctionStackInfo {
public:
  model::Function &Function;
  std::optional<uint64_t> MaxStackSize;
  std::vector<CallSite> CallSites;

public:
  FunctionStackInfo(model::Function &Function) : Function(Function) {}
};

struct PrototypeCallSites {
  RawFunctionDefinition *Prototype = nullptr;
  std::vector<CallSite> CallSites;
};

namespace Architecture = model::Architecture;

class DetectStackSize {
private:
  TupleTree<model::Binary> &Binary;
  std::vector<FunctionStackInfo> FunctionsStackInfo;
  std::vector<PrototypeCallSites> PrototypeStackArgCallSites;
  /// Keyed by ID, since electing a stack arguments size creates a type
  model::TypeDefinitionMap<RawFunctionDefinition, UpperBoundCollector>
    FunctionTypeStackArguments;
  const size_t CallInstructionPushSize = 0;
  /// Helper for fast model::TypeDefinition size computation
  model::VerifyHelper VH;

public:
  DetectStackSize(TupleTree<model::Binary> &B) :
    Binary(B),
    CallInstructionPushSize(Architecture::getCallPushSize(B->Architecture())) {}

public:
  void run(Module &M) {
    // Collect information about the stack of each function
    auto Functions = FunctionTags::Isolated.functions(&M);
    llvm::Task T(3, "Detect stack size");
    T.advance("Collect stack bounds", true);
    {
      llvm::Task Collect(std::distance(Functions.begin(), Functions.end()),
                         "Collect stack bounds");
      for (llvm::Function &F : Functions) {
        Collect.advance(F.getName(), true);
        collectStackBounds(F);
      }
    }

    elect(T);
  }

  void run(llvm::ArrayRef<const ObjectID *> Objects,
           revng::pypeline::LLVMFunctionContainer &Modules) {
    // Collect information about the stack of each function
    llvm::Task T(3, "Detect stack size");
    T.advance("Collect stack bounds", true);
    {
      llvm::Task Collect(Objects.size(), "Collect stack bounds");
      for (const ObjectID *Object : Objects) {
        MetaAddress Address = std::get<MetaAddress>(Object->key());
        Collect.advance(Address.toString(), true);
        llvm::Module &Module = Modules.getModule(*Object);
        llvm::Function &F = getUniqueIsolatedFunction(Module, Address);
        collectStackBounds(F);
      }
    }

    elect(T);
  }

private:
  /// Elect the stack arguments size of each prototype, then the stack frame
  /// size of each function, as the last two steps of \p T
  void elect(llvm::Task &T) {
    // At this point we have populated two data structures:
    //
    // * FunctionTypeStackArguments: we can use it to elect stack arguments size
    // * FunctionsStackInfo: we can use it to elect stack frame size

    // Propagate stack argument sizes across tail calls (and any call site whose
    // stack depth is smaller than the callee's stack arguments area), where the
    // callee reads directly from the caller's incoming stack arguments.
    bool Changed = true;
    while (Changed) {
      Changed = false;
      for (const auto &[CallerProto, CallSites] : PrototypeStackArgCallSites) {
        for (const CallSite &CS : CallSites) {
          if (not CS.StackSize)
            continue;
          uint64_t CalleeSize = currentStackArgumentsSize(CS.CallType);
          if (CalleeSize <= *CS.StackSize)
            continue;
          uint64_t Needed = CalleeSize - *CS.StackSize;
          if (not isValidStackSize(Needed))
            continue;
          APInt Bound(64, Needed + CallInstructionPushSize + 1);
          auto &Collector = FunctionTypeStackArguments[CallerProto];
          if (not Collector.hasValue() or Bound.sgt(Collector.value())) {
            Collector.record(Bound);
            Changed = true;
          }
        }
      }
    }

    // Elect stack arguments size for prototypes
    T.advance("Elect stack arguments sizes", true);
    {
      llvm::Task Elect(FunctionTypeStackArguments.size(),
                       "Elect stack arguments sizes");
      for (auto &&[Prototype, UpperBound] : FunctionTypeStackArguments) {
        Elect.advance(std::to_string(Prototype->ID()), true);
        electStackArgumentsSize(*Prototype, UpperBound);
      }
    }

    // Now all prototypes have a definitive stack arguments size, we can elect
    // stack frame size
    T.advance("Elect stack frame sizes", true);
    llvm::Task Elect(FunctionsStackInfo.size(), "Elect stack frame sizes");
    for (FunctionStackInfo &FSI : FunctionsStackInfo) {
      Elect.advance(FSI.Function.Entry().toString(), true);
      electFunctionStackFrameSize(FSI);
    }
  }

private:
  void collectStackBounds(Function &F);
  uint64_t currentStackArgumentsSize(const model::TypeDefinition::Key &Key);
  void recordStoredStackArguments(llvm::CallInst &Call, uint64_t StackSize);
  void electStackArgumentsSize(RawFunctionDefinition &Prototype,
                               const UpperBoundCollector &Bound) const;
  void electFunctionStackFrameSize(FunctionStackInfo &FSI);
  std::optional<uint64_t> handleCallSite(const CallSite &CallSite);
};

void DetectStackSize::collectStackBounds(Function &F) {

  // Obtain model::Function corresponding to this llvm::Function
  MetaAddress Entry = getMetaAddressMetadata(&F, "revng.function.entry");
  model::Function &ModelFunction = Binary->Functions().at(Entry);
  revng_log(Log,
            "Collecting stack bounds for "
              << model::CNameBuilder(*Binary).name(ModelFunction));

  LoggerIndent Indent(Log);

  // Check if this function already has information about stack
  // frame/arguments
  bool NeedsStackFrame = ModelFunction.StackFrame().Type().isEmpty();
  bool NeedsStackArguments = false;
  auto &Prototype = *Binary->prototypeOrDefault(ModelFunction.prototype());

  // We only upgrade the stack size of RawFunctionDefinition
  RawFunctionDefinition *RawPrototype = nullptr;
  if ((RawPrototype = llvm::dyn_cast<RawFunctionDefinition>(&Prototype)))
    NeedsStackArguments = RawPrototype->StackArgumentsType().isEmpty();

  revng_log(Log, "NeedsStackFrame: " << NeedsStackFrame);
  revng_log(Log, "NeedsStackArguments: " << NeedsStackArguments);

  FunctionStackInfo FSI(ModelFunction);

  // Go over all stack accesses and record the extremes
  UpperBoundCollector UpperBound;
  LowerBoundCollector LowerBound;
  for (llvm::BasicBlock &BB : F) {
    for (Instruction &I : BB) {
      if (auto *Call = dyn_cast<CallInst>(&I)) {
        auto *CalledValue = skipCasts(Call->getCalledOperand());
        if (auto *CalledFunction = dyn_cast<llvm::Function>(CalledValue)) {
          if (FunctionTags::StackOffsetMarker.isTagOf(CalledFunction)) {
            if (Call->use_empty())
              continue;
            revng_log(Log, "Considering stack offset marker " << getName(Call));
            // This is a call to a stack_offset function, let's record the
            // offset
            setBound(LowerBound, Call->getArgOperand(1));
            setBound(UpperBound, Call->getArgOperand(2));
          } else if (StackSizeAtCallSite.getCall(&I).has_value()) {
            // The optimizer can delete the call a marker precedes, for
            // instance as undefined behavior when its target is undefined:
            // such a marker describes no call
            llvm::CallInst *Associated = findAssociatedCall(Call);
            if (Associated == nullptr) {
              revng_log(Log, "Ignoring " << getName(Call) << ": no call");
              continue;
            }

            revng_log(Log, "Considering call site " << getName(Call));
            auto &NewCallSite = FSI.CallSites.emplace_back();

            // Try to get the stack offset
            Value *StackOffsetArgument = Call->getArgOperand(0);
            if (auto *Offset = dyn_cast<ConstantInt>(StackOffsetArgument))
              NewCallSite.StackSize = Offset->getLimitedValue();

            // Get the prototype
            const auto &Proto = *getCallSitePrototype(*Binary.get(),
                                                      Associated);
            NewCallSite.CallType = Proto.key();

            auto *Callee = Associated->getCalledFunction();
            bool HasOwnCallSitePrototype = Callee == nullptr;
            if (not HasOwnCallSitePrototype)
              if (const auto *ModelCallee = llvmToModelFunction(*Binary,
                                                                *Callee))
                HasOwnCallSitePrototype = (&Proto != ModelCallee->prototype());

            if (NewCallSite.StackSize and HasOwnCallSitePrototype)
              recordStoredStackArguments(*Associated, *NewCallSite.StackSize);
          }
        }
      }
    }
  }

  auto DumpBound = [](const char *Name, auto &BoundCollector) {
    if (Log.isEnabled()) {
      Log << Name << ": ";
      if (BoundCollector.hasValue())
        Log << std::to_string(BoundCollector.value().getLimitedValue());
      else
        Log << "n/a";
      Log << DoLog;
    }
  };

  DumpBound("UpperBound", UpperBound);
  DumpBound("LowerBound", LowerBound);

  if (NeedsStackArguments and not FSI.CallSites.empty())
    PrototypeStackArgCallSites.push_back({ RawPrototype, FSI.CallSites });

  if (NeedsStackFrame) {
    if (LowerBound.hasValue()) {
      int64_t Size = -LowerBound.value().sext(64).getSExtValue();
      if (Size > 0)
        FSI.MaxStackSize = Size;
    }

    // Record FSI for later processing
    revng_log(Log, "This function needs a stack frame for later processing");
    FunctionsStackInfo.push_back(std::move(FSI));
  }

  if (NeedsStackArguments and UpperBound.hasValue()) {
    // For stack arguments, we reason prototype-wise, not function-wise.
    // Record for processing later.
    revng_log(Log, "Recording UpperBound for type " << RawPrototype->ID());
    FunctionTypeStackArguments[RawPrototype].record(UpperBound.value());
  }
}

using DSSI = DetectStackSize;

uint64_t DSSI::currentStackArgumentsSize(const model::TypeDefinition::Key &Key) {
  auto &Prototype = *Binary->TypeDefinitions().at(Key).get();
  if (auto *Raw = llvm::dyn_cast<RawFunctionDefinition>(&Prototype)) {
    if (auto It = FunctionTypeStackArguments.find(Raw);
        It != FunctionTypeStackArguments.end() and It->second.hasValue()) {
      APInt Value = It->second.value();
      Value -= 1;
      Value -= CallInstructionPushSize;
      auto Size = Value.getLimitedValue();
      if (Value.sgt(0) and isValidStackSize(Size))
        return Size;
    }
  }

  using namespace abi::FunctionType;
  uint64_t StackArgumentSize = 0;
  for (Layout::Argument &Argument : Layout::make(Prototype).Arguments)
    if (Argument.Stack.has_value())
      StackArgumentSize = std::max(StackArgumentSize,
                                   Argument.Stack->Offset
                                     + Argument.Stack->Size);
  return StackArgumentSize;
}

/// An indirect call's prototype is built at its call site by detect-abi, which
/// knows its register arguments but not, before stack sizes are known, its
/// stack ones, so the C dropped them and left the caller's stores as dead
/// writes to its frame. Its stack arguments are what the caller stores, before
/// the call and since the previous one, to consecutive slots from the first one
/// a stack argument takes, past the 32 bytes of home space under Microsoft's
/// x64 ABI, and never reads; they are recorded as a callee would see them, from
/// its entry stack pointer, past the return address
void DSSI::recordStoredStackArguments(llvm::CallInst &Call,
                                      uint64_t StackSize) {
  using namespace llvm;
  auto *Prototype = dyn_cast<RawFunctionDefinition>(
    getCallSitePrototype(*Binary.get(), &Call));
  if (Prototype == nullptr or not Prototype->StackArgumentsType().isEmpty())
    return;

  const uint64_t SlotSize = 8;
  uint64_t First = abi::Definition::get(Binary->DefaultABI())
                     .UnusedStackArgumentBytes();

  auto StackOffsetOf = [](Value *Pointer) -> std::optional<int64_t> {
    auto *Marker = dyn_cast<CallInst>(skipCasts(Pointer));
    if (Marker == nullptr or Marker->getCalledFunction() == nullptr
        or not FunctionTags::StackOffsetMarker.isTagOf(Marker
                                                         ->getCalledFunction()))
      return std::nullopt;
    if (auto *Low = dyn_cast<ConstantInt>(Marker->getArgOperand(1)))
      return Low->getSExtValue();
    return std::nullopt;
  };

  // A caller does not read back what it stores for a call: a slot it reads
  // anywhere holds one of its locals
  std::set<int64_t> Read;
  for (Instruction &I : instructions(*Call.getFunction()))
    if (auto *Load = dyn_cast<LoadInst>(&I))
      if (auto Offset = StackOffsetOf(Load->getPointerOperand()))
        Read.insert(*Offset);

  // The slots stored to, as offsets from the stack pointer at the call
  std::set<uint64_t> Stored;
  for (Instruction *I = Call.getPrevNode(); I != nullptr; I = I->getPrevNode()) {
    if (getCallToIsolatedFunction(I) != nullptr)
      break;
    auto *Store = dyn_cast<StoreInst>(I);
    if (Store == nullptr)
      continue;
    auto Low = StackOffsetOf(Store->getPointerOperand());
    if (not Low or Read.contains(*Low))
      continue;
    // The stack size at a call site includes what the call pushes
    int64_t Offset = *Low + static_cast<int64_t>(StackSize)
                     - static_cast<int64_t>(CallInstructionPushSize);
    if (Offset >= 0 and Offset % SlotSize == 0)
      Stored.insert(Offset);
  }

  uint64_t End = First;
  while (Stored.contains(End))
    End += SlotSize;
  if (End == First)
    return;

  revng_log(Log,
            "Call site " << getName(&Call) << " stores stack arguments up "
                         << "to " << End);
  APInt Bound(64, End + CallInstructionPushSize + 1);
  FunctionTypeStackArguments[Prototype].record(Bound);
}

void DSSI::electStackArgumentsSize(RawFunctionDefinition &Prototype,
                                   const UpperBoundCollector &Bound) const {
  revng_assert(Prototype.StackArgumentsType().isEmpty());
  revng_assert(Bound.hasValue());

  APInt Value = Bound.value();

  // Upper bound is excluded
  Value -= 1;

  // The return address is not a stack argument
  Value -= CallInstructionPushSize;

  auto Size = Value.getLimitedValue();
  if (Value.sgt(0) and isValidStackSize(Size)) {
    revng_log(Log,
              "electStackArgumentsSize for " << Prototype.ID() << ": " << Size);

    auto EmptyStruct = Binary->makeStructDefinition(Size).second;
    Prototype.StackArgumentsType() = std::move(EmptyStruct);
  }
}

void DetectStackSize::electFunctionStackFrameSize(FunctionStackInfo &FSI) {
  model::Function &ModelFunction = FSI.Function;
  revng_log(Log,
            "electFunctionStackFrameSize: "
              << model::CNameBuilder(*Binary).name(ModelFunction));

  LoggerIndent Indent(Log);

  if (FSI.MaxStackSize)
    revng_log(Log, "MaxStackSize: " << *FSI.MaxStackSize);

  std::optional<uint64_t> StackSize;
  uint64_t MaxCallSiteDepth = 0;

  // If we have call site, the stack size is the highest value of the
  // following expression:
  //
  //     StackSizeAtCallSite - CallSiteStackArgumentsSize
  //
  for (const CallSite &CallSite : FSI.CallSites) {
    if (CallSite.StackSize and *CallSite.StackSize >= CallInstructionPushSize)
      MaxCallSiteDepth = std::max(MaxCallSiteDepth,
                                  *CallSite.StackSize
                                    - CallInstructionPushSize);
    auto MaybeNewCandidate = handleCallSite(CallSite);
    if (MaybeNewCandidate) {
      uint64_t NewCandidate = *MaybeNewCandidate;
      revng_log(Log, "Considering new candidate: " << NewCandidate);
      StackSize = std::max(StackSize.value_or(NewCandidate), NewCandidate);
    }
  }

  if (not StackSize and FSI.MaxStackSize) {
    // No call sites, let's just use the extreme memory access
    StackSize = *FSI.MaxStackSize;
  } else if (StackSize and FSI.MaxStackSize
             and *FSI.MaxStackSize > MaxCallSiteDepth) {
    // Live stack accesses deeper than every call site's stack depth belong to
    // the local frame (for example temporary pushes below the prologue's frame
    // size) and cannot be outgoing stack arguments of any call.
    StackSize = std::max(*StackSize, *FSI.MaxStackSize);
  }

  if (StackSize and isValidStackSize(*StackSize)) {
    revng_log(Log, "Final StackSize: " << *StackSize);

    // A stack frame's struct belongs to this function alone.
    auto &&[Struct, Type] = Binary->makeStructDefinition(*StackSize);
    Struct.IsSingleton() = true;
    ModelFunction.StackFrame().Type() = std::move(Type);
  } else {
    if (Log.isEnabled()) {
      Log << "No valid stack size: ";
      if (StackSize.has_value())
        Log << "(none)";
      else
        Log << *StackSize;
      Log << DoLog;
    }
  }
}

std::optional<uint64_t>
DetectStackSize::handleCallSite(const CallSite &CallSite) {
  revng_log(Log, "CallSite");
  LoggerIndent Indent2(Log);
  revng_log(Log, "CallSite.StackSize: " << CallSite.StackSize.value_or(0));
  revng_log(Log, "StackArgumentsSize: " << std::get<0>(CallSite.CallType));

  if (not CallSite.StackSize)
    return std::nullopt;

  using namespace abi::FunctionType;
  uint64_t StackArgumentSize = 0;
  for (auto &Prototype = *Binary->TypeDefinitions().at(CallSite.CallType).get();
       Layout::Argument & Argument : Layout::make(Prototype).Arguments) {
    if (Argument.Stack.has_value()) {
      StackArgumentSize = std::max(StackArgumentSize,
                                   Argument.Stack->Offset
                                     + Argument.Stack->Size);
    }
  }
  revng_log(Log, "StackArgumentSize: " << StackArgumentSize);

  int64_t Result = (*CallSite.StackSize - StackArgumentSize
                    - CallInstructionPushSize);

  revng_log(Log, "Result: " << Result);

  if (Result >= 0)
    return static_cast<uint64_t>(Result);
  else
    return std::nullopt;
}

namespace revng::pypeline::analyses {

llvm::Error DetectStackSize::run(Model &Model,
                                 const Request &Incoming,
                                 llvm::StringRef Configuration,
                                 LLVMFunctionContainer &ModuleContainer) {
  //
  // Overview:
  //
  // * Collect stack argument boundaries on a per-prototype basis
  // * Collect stack frame boundaries for each function
  // * Collect stack frame size at each call site and record it along with the
  //   prototype
  // * Elect stack arguments size for each prototype
  // * Elect stack frame size for each function as the maximum stack size,
  //   considering stack sizes at each call site *minus* the size of stack
  //   arguments for that call site
  //
  ::DetectStackSize StackSizeDetector(Model.get());
  StackSizeDetector.run(Incoming[0], ModuleContainer);
  return llvm::Error::success();
}

} // namespace revng::pypeline::analyses

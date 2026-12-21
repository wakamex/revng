//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Module.h"

#include "revng/ABI/FunctionType/Layout.h"
#include "revng/ADT/STLExtras.h"
#include "revng/BasicAnalyses/CSVGlobals.h"
#include "revng/EarlyFunctionAnalysis/FunctionSummaryOracle.h"
#include "revng/EarlyFunctionAnalysis/PreliminaryAnalysisCache.h"
#include "revng/Model/Register.h"

static Logger Log("efa-import-model");

namespace efa {

FunctionSummary
PrototypeImporter::prototype(const AttributesSet &Attributes,
                             const model::TypeDefinition *Prototype) {
  FunctionSummary Summary(Attributes, ABICSVs, {}, {}, {});
  if (Prototype == nullptr)
    return Summary;

  // Drop known to be preserved registers from `Summary.ClobberedRegisters`.
  auto ToVar = std::views::transform([this](model::Register::CSV const &CSV) {
    return M.getGlobalVariable(CSV.Name, true);
  });
  auto IgnoreNullptr = std::views::filter([](const auto *Pointer) -> bool {
    return Pointer != nullptr;
  });
  for (auto Register : abi::FunctionType::calleeSavedRegisters(*Prototype))
    for (auto *CSV : model::Register::getCSVs(Register) | ToVar | IgnoreNullptr)
      Summary.ClobberedRegisters.erase(CSV);

  // Stop importing prototype here, if `ClobberedRegisters` is the only
  // information callee needs.
  if (Level == PrototypeImportLevel::None)
    return Summary;

  Summary.ElectedFSO = abi::FunctionType::finalStackOffset(*Prototype);

  // Stop importing prototype here, if callee also needs final stack offset.
  if (Level == PrototypeImportLevel::Partial)
    return Summary;

  for (llvm::GlobalVariable *CSV : ABICSVs) {
    Summary.ABIResults.ArgumentsRegisters.erase(CSV);
    Summary.ABIResults.ReturnValuesRegisters.erase(CSV);
  }

  auto &&[ArgumentRegisters,
          ReturnValueRegisters] = abi::FunctionType::usedRegisters(*Prototype);

  // A value narrower than its register, such as a double in `zmm0`, is in the
  // CSVs its bytes are in. Taking the whole register would have a caller that
  // writes only those pass the others on from its own caller.
  auto Holding = [](const model::Register::Portion &Portion) {
    return std::views::filter([Portion](const model::Register::CSV &CSV) {
      return Portion.Size == 0
             or (CSV.StartOffset < Portion.StartOffset + Portion.Size
                 and Portion.StartOffset < CSV.StartOffset + CSV.Size);
    });
  };

  for (const model::Register::Portion &Portion : ArgumentRegisters)
    for (auto *CSV : model::Register::getCSVs(Portion.Register)
                       | Holding(Portion) | ToVar | IgnoreNullptr)
      Summary.ABIResults.ArgumentsRegisters.insert(CSV);

  for (const model::Register::Portion &Portion : ReturnValueRegisters)
    for (auto *CSV : model::Register::getCSVs(Portion.Register)
                       | Holding(Portion) | ToVar | IgnoreNullptr)
      Summary.ABIResults.ReturnValuesRegisters.insert(CSV);

  // This point is only ever reached on the "full" import (like the one
  // DetectABI does) - the proper function summary in extracted.
  return Summary;
}

std::pair<const FunctionSummary *, bool>
FunctionSummaryOracle::getCallSite(MetaAddress Function,
                                   BasicBlockID CallerBlockAddress,
                                   MetaAddress CalledLocalFunction,
                                   llvm::StringRef CalledSymbol) {
  auto Select = [&]() -> std::pair<const FunctionSummary *, bool> {
    auto &&[Summary, IsTailCall] = getExactCallSite(Function,
                                                    CallerBlockAddress);
    if (Summary != nullptr) {
      return { Summary, IsTailCall };
    } else if (not CalledSymbol.empty()) {
      return { &getDynamicFunction(CalledSymbol), false };
    } else if (CalledLocalFunction.isValid()
               and Binary.Functions().contains(CalledLocalFunction)) {
      return { &getLocalFunction(CalledLocalFunction), false };
    } else {
      return { &getDefault(), false };
    }
  };

  auto Result = Select();
  if (Recorder != nullptr)
    Recorder->recordCallSite({ Function,
                               CallerBlockAddress,
                               CalledLocalFunction,
                               CalledSymbol.str() },
                             *Result.first,
                             Result.second);
  return Result;
}

bool FunctionSummaryOracle::registerCallSite(MetaAddress Function,
                                             BasicBlockID CallSite,
                                             FunctionSummary &&New,
                                             bool IsTailCall) {
  revng_assert(Function.isValid());
  revng_assert(CallSite.isValid());
  std::pair<MetaAddress, BasicBlockID> Key = { Function, CallSite };
  auto It = CallSites.find(Key);
  if (It != CallSites.end()) {
    auto &Recorded = It->second.first;
    bool Changed = not New.containedOrEqual(Recorded);
    New.combine(Recorded);
    Recorded = std::move(New);
    return Changed;
  } else {
    CallSiteDescriptor CSD = { std::move(New), IsTailCall };
    CallSites.emplace(Key, std::move(CSD));
    return true;
  }
}

bool callsAnything(const SortedVector<efa::BasicBlock> &CFG) {
  // Only branches within the function and returns: a call, a tail call, a
  // long jump or a jump to an unknown target runs code whose effects other
  // summaries tell
  using namespace efa::FunctionEdgeType;
  for (const efa::BasicBlock &Block : CFG)
    for (const auto &Edge : Block.Successors())
      if (Edge->Type() != DirectBranch and Edge->Type() != Return)
        return true;
  return false;
}

bool returns(const SortedVector<efa::BasicBlock> &CFG) {
  for (const efa::BasicBlock &Block : CFG)
    for (const auto &Edge : Block.Successors())
      if (Edge->Type() == efa::FunctionEdgeType::Return)
        return true;
  return false;
}

static bool returnsOrTailCalls(const SortedVector<efa::BasicBlock> &CFG) {
  for (const efa::BasicBlock &Block : CFG) {
    for (const auto &Edge : Block.Successors()) {
      if (Edge->Type() == efa::FunctionEdgeType::Return)
        return true;
      if (auto *Call = llvm::dyn_cast<efa::CallEdge>(Edge.get()))
        if (Call->IsTailCall())
          return true;
    }
  }
  return false;
}

/// How many changes of a function's final stack offset have its callers
/// analyzed again
static constexpr unsigned MaxStackOffsetChanges = 4;

bool FunctionSummaryOracle::registerLocalFunction(MetaAddress PC,
                                                  FunctionSummary &&New,
                                                  Clobbers How) {
  revng_assert(PC.isValid());

  if (Log.isEnabled()) {
    Log << "registerLocalFunction " << PC.toString() << " with summary:\n";
    New.dump(Log);
    Log << DoLog;
  }

  auto It = LocalFunctions.find(PC);
  bool Changed = It == LocalFunctions.end();
  if (not Changed) {
    auto &Recorded = It->second;
    const auto NoReturn = model::FunctionAttribute::NoReturn;
    CSVSet OldClobbers = Recorded.ClobberedRegisters;
    bool OldNoReturn = Recorded.Attributes.contains(NoReturn);
    std::optional<int64_t> OldFSO = Recorded.ElectedFSO;

    std::optional<CSVSet> Joined;
    if (How == Clobbers::Exact)
      Joined = New.ClobberedRegisters;

    // A function found to return (directly or through a tail call), such as a
    // caller of the stack probe once the probe is known to preserve rax, is no
    // longer NoReturn, and does not become NoReturn again, so that the
    // summaries keep moving one way
    if (not New.Attributes.contains(NoReturn)
        and not New.Attributes.contains(model::FunctionAttribute::HasOneBrokenReturn)
        and returnsOrTailCalls(New.CFG)
        and OldNoReturn)
      FoundReturning.insert(PC);

    New.combine(Recorded);
    if (Joined)
      New.ClobberedRegisters = std::move(*Joined);
    if (FoundReturning.contains(PC))
      New.Attributes.erase(NoReturn);

    Changed = New.ClobberedRegisters != OldClobbers
              or New.Attributes.contains(NoReturn) != OldNoReturn;

    // Callers add the final stack offset to the stack pointer after the call: a
    // caller analyzed with another one does not recognize its own return. The
    // offsets of functions that call each other may keep moving, so only the
    // first changes count.
    if (New.ElectedFSO != OldFSO
        and StackOffsetChanges[PC] < MaxStackOffsetChanges) {
      ++StackOffsetChanges[PC];
      Changed = true;
    }
    Recorded = std::move(New);
  } else {
    LocalFunctions.emplace(PC, std::move(New));
  }

  return Changed;
}

bool FunctionSummaryOracle::registerDynamicFunction(llvm::StringRef Name,
                                                    FunctionSummary &&New) {
  auto It = DynamicFunctions.find(Name.str());
  if (It != DynamicFunctions.end()) {
    auto &Recorded = It->second;
    bool Changed = not New.containedOrEqual(Recorded);
    New.combine(Recorded);
    Recorded = std::move(New);
    return Changed;
  } else {
    DynamicFunctions.emplace(Name, std::move(New));
    return true;
  }
}

const FunctionSummary &FunctionSummaryOracle::getDefault() {
  if (not Default.has_value())
    setDefault(Importer.prototype({}, Binary.defaultPrototype()));
  return Default.value();
}

bool FunctionSummaryOracle::isLocalFunction(MetaAddress PC) {
  bool Result = Binary.Functions().contains(PC);
  if (Recorder != nullptr)
    Recorder->recordIsFunction(PC, Result);
  return Result;
}

FunctionSummary &FunctionSummaryOracle::getLocalFunction(MetaAddress PC) {
  if (not LocalFunctions.contains(PC)) {
    const model::Function &Function = Binary.Functions().at(PC);
    AttributesSet Attributes;
    for (auto &ToCopy : Function.Attributes())
      Attributes.insert(ToCopy);

    const auto *Prototype = Binary.prototypeOrDefault(Function.prototype());
    auto Summary = Importer.prototype(Attributes, Prototype);
    registerLocalFunction(Function.Entry(), std::move(Summary));
  }

  return LocalFunctions.at(PC);
}

const FunctionSummary &
FunctionSummaryOracle::getDynamicFunction(llvm::StringRef Name) {
  if (not DynamicFunctions.contains(Name.str())) {
    const auto &DynamicFunction = Binary.ImportedDynamicFunctions()
                                    .at(Name.str());
    auto *Prototype = Binary.prototypeOrDefault(DynamicFunction.prototype());

    AttributesSet Attributes;
    for (auto &ToCopy : DynamicFunction.Attributes())
      Attributes.insert(ToCopy);

    registerDynamicFunction(DynamicFunction.Name(),
                            Importer.prototype(Attributes, Prototype));
  }
  return DynamicFunctions.at(Name.str());
}

std::pair<FunctionSummary *, bool>
FunctionSummaryOracle::getExactCallSite(MetaAddress Entry,
                                        BasicBlockID CallSiteAddress) {
  auto It = CallSites.find({ Entry, CallSiteAddress });
  if (It == CallSites.end()) {
    // Note: in case of absence we're doing the lookup every time, not super
    // efficient.

    const model::Function &Function = Binary.Functions().at(Entry);

    // TODO: should CallSitePrototypes be index by BasicBlockID?
    if (auto *CallSite = Function.CallSitePrototypes()
                           .tryGet(CallSiteAddress.start())) {

      AttributesSet Attributes;
      for (auto &ToCopy : CallSite->Attributes())
        Attributes.insert(ToCopy);
      registerCallSite(Function.Entry(),
                       BasicBlockID(CallSite->CallerBlockAddress()),
                       Importer.prototype(Attributes, CallSite->prototype()),
                       CallSite->IsTailCall());
    }
  }
  It = CallSites.find({ Entry, CallSiteAddress });
  if (It == CallSites.end()) {
    return { nullptr, false };
  } else {
    return { &It->second.first, It->second.second };
  }
}

template<PrototypeImportLevel Level>
FunctionSummaryOracle importImpl(llvm::Module &M,
                                 const CSVGlobals &Globals,
                                 const model::Binary &Binary) {
  using GV = llvm::GlobalVariable;
  auto RegisterFilter = std::views::filter([SP = Globals.spReg()](GV *CSV) {
    return CSV != nullptr && CSV != SP;
  });
  PrototypeImporter Importer{ .Level = Level,
                              .M = M,
                              .ABICSVs = Globals.abiRegisters() | RegisterFilter
                                         | revng::to<CSVSet>() };

  return FunctionSummaryOracle(Binary, std::move(Importer));
}

FunctionSummaryOracle
FunctionSummaryOracle::importFullPrototypes(llvm::Module &M,
                                            const CSVGlobals &Globals,
                                            const model::Binary &Binary) {
  revng_log(Log,
            "Importing from the model, while taking prototypes into the "
            "account");
  return importImpl<PrototypeImportLevel::Full>(M, Globals, Binary);
}

FunctionSummaryOracle
FunctionSummaryOracle::importBasicPrototypeData(llvm::Module &M,
                                                const CSVGlobals &Globals,
                                                const model::Binary &Binary) {
  revng_log(Log,
            "Importing from the model, but ignoring some of the prototype "
            "data");
  return importImpl<PrototypeImportLevel::Partial>(M, Globals, Binary);
}

FunctionSummaryOracle
FunctionSummaryOracle::importWithoutPrototypes(llvm::Module &M,
                                               const CSVGlobals &Globals,
                                               const model::Binary &Binary) {
  revng_log(Log, "Importing from the model, but ignoring prototypes");
  return importImpl<PrototypeImportLevel::None>(M, Globals, Binary);
}

} // namespace efa

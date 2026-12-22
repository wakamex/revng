//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <chrono>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <string>
#include <thread>

#include "llvm/ADT/DenseSet.h"
#include "llvm/ADT/Hashing.h"
#include "llvm/ADT/PostOrderIterator.h"
#include "llvm/ADT/STLExtras.h"
#include "llvm/ADT/SetOperations.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/IR/GlobalVariable.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/LegacyPassManager.h"
#include "llvm/IR/Module.h"
#include "llvm/Passes/PassBuilder.h"
#include "llvm/Support/GraphWriter.h"
#include "llvm/Support/Progress.h"
#include "llvm/Transforms/Utils/Mem2Reg.h"

#include "revng/ABI/FunctionType/Layout.h"
#include "revng/ADT/Queue.h"
#include "revng/ADT/SpeculativeWorklist.h"
#include "revng/BasicAnalyses/CSVGlobals.h"
#include "revng/BasicAnalyses/RootFunction.h"
#include "revng/EarlyFunctionAnalysis/CFGAnalyzer.h"
#include "revng/EarlyFunctionAnalysis/CallEdge.h"
#include "revng/EarlyFunctionAnalysis/CallGraph.h"
#include "revng/EarlyFunctionAnalysis/ChainCSVWrites.h"
#include "revng/EarlyFunctionAnalysis/CollectFunctionsFromUnusedAddresses.h"
#include "revng/EarlyFunctionAnalysis/ControlFlowGraph.h"
#include "revng/EarlyFunctionAnalysis/ControlFlowGraphCache.h"
#include "revng/EarlyFunctionAnalysis/DetectABI.h"
#include "revng/EarlyFunctionAnalysis/FunctionEdgeBase.h"
#include "revng/EarlyFunctionAnalysis/FunctionSummaryOracle.h"
#include "revng/EarlyFunctionAnalysis/IgnorePreservedBits.h"
#include "revng/EarlyFunctionAnalysis/PreliminaryAnalysisCache.h"
#include "revng/EarlyFunctionAnalysis/PromoteGlobalToLocalVars.h"
#include "revng/InlineHelpers/InlineHelpers.h"
#include "revng/InlineHelpers/LinkHelpersToInline.h"
#include "revng/Lift/JumpTargetReason.h"
#include "revng/Model/ABI/Definition.h"
#include "revng/Model/Binary.h"
#include "revng/Model/IRHelpers.h"
#include "revng/Model/Pass/DeduplicateCollidingNames.h"
#include "revng/Model/Register.h"
#include "revng/Support/BasicBlockID.h"
#include "revng/Support/CommonOptions.h"
#include "revng/Support/ConvergenceMonitor.h"
#include "revng/Support/Debug.h"
#include "revng/Support/FunctionCallMarker.h"
#include "revng/Support/IRBuilder.h"
#include "revng/Support/IRHelpers.h"
#include "revng/Support/MetaAddress.h"
#include "revng/Support/NewPC.h"
#include "revng/Support/OpaqueRegisterUser.h"
#include "revng/Support/Tag.h"

using namespace llvm;
using namespace llvm::cl;

static opt<std::string> CallGraphOutputPath("cg-output",
                                            desc("Dump to disk the recovered "
                                                 "call graph."),
                                            value_desc("filename"));

enum ABIEnforcementOption {
  NoABIEnforcement = 0,
  SoftABIEnforcement,
  FullABIEnforcement,
};

using ABIOpt = ABIEnforcementOption;
static opt<ABIOpt> ABIEnforcement("abi-enforcement-level",
                                  desc("ABI refinement preferences."),
                                  values(clEnumValN(NoABIEnforcement,
                                                    "no",
                                                    "Do not enforce "
                                                    "ABI-specific "
                                                    "information."),
                                         clEnumValN(SoftABIEnforcement,
                                                    "soft",
                                                    "Enforce ABI-specific "
                                                    "information, but allows "
                                                    "for incompatibility, if "
                                                    "unsure about the ABI."),
                                         clEnumValN(FullABIEnforcement,
                                                    "full",
                                                    "Enforce ABI-specific "
                                                    "information, and do not "
                                                    "allow for any possible "
                                                    "violations of the ABI "
                                                    "found.")),
                                  init(ABIOpt::FullABIEnforcement));

static opt<std::string> DumpPostInline("detect-abi-dump-post-helpers-inlining",
                                       desc("Path of a file the whole "
                                            "module is written to once "
                                            "`analyzeABI` has prepared it, "
                                            "just before the register usage "
                                            "analysis reads it (for "
                                            "debugging and testing)"),
                                       init(""));

static opt<bool> ReusePreliminary("detect-abi-reuse-preliminary",
                                  desc("Reuse the previous preliminary "
                                       "analysis of a function when "
                                       "everything it read from the oracle "
                                       "and the model is unchanged"),
                                  init(true));

static opt<bool> CheckReuse("detect-abi-check-reuse",
                            desc("Analyze a function even when its previous "
                                 "preliminary analysis could be reused, use "
                                 "the new result and log whether the two "
                                 "differ (for testing)"),
                            init(false));

static opt<unsigned> Jobs("detect-abi-jobs",
                          desc("Threads running the optimization pipeline of "
                               "the preliminary function analysis. With more "
                               "than one, the pipeline runs on each function "
                               "moved through bitcode into a context of its "
                               "own, as with -detect-abi-round-trip, and the "
                               "model is the one -detect-abi-round-trip gives. "
                               "Enabling a logger, -aa-writer, "
                               "-indirect-branch-info-summary or "
                               "-detect-abi-check-reuse forces one."),
                          init(1));

static opt<unsigned> AnalysesAhead("detect-abi-analyses-ahead",
                                   desc("How many functions the preliminary "
                                        "function analysis prepares ahead "
                                        "of the one it commits next, with "
                                        "-detect-abi-jobs above one (0: "
                                        "sixteen per job)"),
                                   init(0));

static opt<size_t> WorkerInstructions("detect-abi-worker-instructions",
                                      desc("With -detect-abi-jobs above one, "
                                           "stop preparing functions ahead "
                                           "while the prepared ones not yet "
                                           "committed hold this many "
                                           "instructions in all"),
                                      init(8'000'000));

static opt<unsigned> WorkerDelay("detect-abi-worker-delay",
                                 desc("With -detect-abi-jobs above one, delay "
                                      "each worker result by up to this many "
                                      "microseconds, by a function of the "
                                      "function's address and its attempt "
                                      "(for testing)"),
                                 init(0));

static Logger Log("detect-abi");

/// The debug logs of a whole program's ABI detection are too large to keep;
/// with this option they cover only the analyses of the functions listed
static llvm::cl::list<std::string>
  LogOnly("detect-abi-log-only",
          llvm::cl::desc("Write the debug logs of detect-abi only while "
                         "analyzing the functions at these addresses, such "
                         "as 0x141e3bd00"),
          llvm::cl::CommaSeparated);

/// While alive, focuses the debug logs on this thread on the function at the
/// given entry, if -detect-abi-log-only lists it
class LogFocus {
  bool Old = Logger::Focused;

public:
  explicit LogFocus(const MetaAddress &Entry) {
    static const std::set<uint64_t> Listed = [] {
      std::set<uint64_t> Result;
      for (const std::string &Address : LogOnly)
        Result.insert(std::stoull(Address, nullptr, 0));
      if (not Result.empty())
        Logger::FocusOnly = true;
      return Result;
    }();
    Logger::Focused = Listed.contains(Entry.address());
  }
  ~LogFocus() { Logger::Focused = Old; }
  LogFocus(const LogFocus &) = delete;
  LogFocus &operator=(const LogFocus &) = delete;
};
static Logger ReuseLog("detect-abi-reuse");

struct Changes {
  bool Function = false;
  std::set<MetaAddress> Callees;
};

namespace efa {

static model::Architecture::Values getCodeArchitecture(const MetaAddress &MA) {
  const auto Architecture = MetaAddressType::arch(MA.type());
  revng_assert(Architecture != model::Architecture::Invalid,
               "The architecture is available for code addresses");
  return Architecture;
}

static bool isWritingToMemory(llvm::Instruction &I) {
  if (auto *StoreInst = dyn_cast<llvm::StoreInst>(&I)) {
    auto *Destination = StoreInst->getPointerOperand();

    return isMemory(Destination);
  }

  return false;
}

using BasicBlockQueue = UniquedQueue<const BasicBlockNode *>;

static void hashCSVs(llvm::hash_code &Hash, const efa::CSVSet &Set) {
  Hash = llvm::hash_combine(Hash, Set.size());
  for (const llvm::GlobalVariable *CSV : Set)
    Hash = llvm::hash_combine(Hash, CSV->getName());
}

/// The part of a function summary that registerLocalFunction decides changes
/// on, and that it only ever grows: attributes and clobbered registers, with
/// the elected stack offset that the preliminary analysis replaces.
static uint64_t summaryState(const efa::FunctionSummary &Summary) {
  llvm::hash_code Hash = llvm::hash_combine(Summary.Attributes.size(),
                                            Summary.ElectedFSO.has_value(),
                                            Summary.ElectedFSO.value_or(0));
  for (model::FunctionAttribute::Values Attribute : Summary.Attributes)
    Hash = llvm::hash_combine(Hash, static_cast<int>(Attribute));
  hashCSVs(Hash, Summary.ClobberedRegisters);
  return Hash;
}

/// The register usage results of a function, which the ABI fixed point only
/// ever grows.
static uint64_t abiState(const efa::RUAResults &Results) {
  llvm::hash_code Hash = llvm::hash_combine(Results.CallSites.size());
  hashCSVs(Hash, Results.ArgumentsRegisters);
  hashCSVs(Hash, Results.ReturnValuesRegisters);
  hashCSVs(Hash, Results.ReadReturnValuesRegisters);
  hashCSVs(Hash, Results.ConsumedRegisters);
  hashCSVs(Hash, Results.ProducedRegisters);
  hashCSVs(Hash, Results.VariadicRegisters);
  hashCSVs(Hash, Results.LeftWrittenRegisters);
  for (const auto &[Block, CallSite] : Results.CallSites) {
    // Indirect call sites have no callee address
    const MetaAddress &Callee = CallSite.CalleeAddress;
    Hash = llvm::hash_combine(Hash, Block, Callee.isValid());
    if (Callee.isValid())
      Hash = llvm::hash_combine(Hash, Callee);
    hashCSVs(Hash, CallSite.ArgumentsRegisters);
    hashCSVs(Hash, CallSite.ReturnValuesRegisters);
  }
  return Hash;
}

/// A task with one step per element of a worklist, whose total follows the
/// worklist as it grows.
class WorklistTask : public llvm::Task {
public:
  WorklistTask(size_t Size, const llvm::Twine &Name) : Task(Size, Name) {}

public:
  /// Start the step of the element just taken from a worklist that still
  /// holds \p Remaining elements.
  void advance(size_t Remaining, const llvm::Twine &StepName) {
    TotalSteps = StepIndex + 2 + Remaining;
    Task::advance(StepName);
  }
};

class DetectABI {
private:
  using BasicBlockToNodeMap = llvm::DenseMap<llvm::BasicBlock *,
                                             BasicBlockNode *>;

private:
  llvm::Module &M;
  llvm::LLVMContext &Context;
  RootFunction &Root;
  const CSVGlobals &Globals;
  ControlFlowGraphCache &FMC;
  TupleTree<model::Binary> &Binary;
  FunctionSummaryOracle &Oracle;
  CFGAnalyzer &Analyzer;
  PreliminaryAnalysisCache &Analyses;

  CallGraph ApproximateCallGraph;
  BasicBlockToNodeMap BasicBlockNodeMap;

  /// The functions whose callers are not all known: those that no direct call
  /// in the binary reaches, which are called through pointers, and those it
  /// exports
  std::set<MetaAddress> UnknownCallers;

public:
  DetectABI(llvm::Module &M,
            RootFunction &Root,
            const CSVGlobals &Globals,
            ControlFlowGraphCache &FMC,
            TupleTree<model::Binary> &Binary,
            FunctionSummaryOracle &Oracle,
            CFGAnalyzer &Analyzer,
            PreliminaryAnalysisCache &Analyses) :
    M(M),
    Context(M.getContext()),
    Root(Root),
    Globals(Globals),
    FMC(FMC),
    Binary(Binary),
    Oracle(Oracle),
    Analyzer(Analyzer),
    Analyses(Analyses) {}

public:
  void run() {
    llvm::Task Task(6, "DetectABI");
    Task.advance("computeApproximateCallGraph");
    computeApproximateCallGraph();

    // Perform a preliminary analysis of the function
    //
    // We're interested:
    //
    // 1. the function being noreturn or not;
    // 2. the list of callee-saved registers;
    // 3. the final stack offset;
    // 4. the CFG (specifically, which indirect jumps are returns);
    Task.advance("preliminaryFunctionAnalysis");
    preliminaryFunctionAnalysis();
    findSlotCallees();

    // Run the (fixed-point) analysis of the ABI of each function
    Task.advance("analyzeABI");
    analyzeABI();

    // Refine results with ABI-specific information
    Task.advance("applyABIDeductions");
    applyABIDeductions();

    // Commit the results onto the model. A non-const model is taken as
    // argument to be written.
    Task.advance("finalizeModel");
    finalizeModel();

    // Propagate prototypes
    Task.advance("propagatePrototypes");
    propagatePrototypes();
  }

private:
  /// For each call whose callee is loaded from writable memory holding only
  /// known functions, keyed by caller and block: those functions
  std::map<std::pair<MetaAddress, BasicBlockID>, std::set<MetaAddress>>
    SlotCallees;

  /// For each function, the functions that may call it through such memory
  std::map<MetaAddress, std::set<MetaAddress>> SlotCallers;

private:
  void computeApproximateCallGraph();
  void findSlotCallees();
  void preliminaryFunctionAnalysis();
  void preliminaryFunctionAnalysisInParallel(BasicBlockQueue &Queue,
                                             revng::ConvergenceMonitor &C,
                                             unsigned Workers);
  FunctionSummary analyzeOrReuse(const MetaAddress &Entry);
  FunctionSummary analyzeKnowingReturns(const MetaAddress &Entry,
                                        PreliminaryAnalysisInputs *Inputs
                                        = nullptr);
  FunctionSummary knowingReturns(const MetaAddress &Entry,
                                 FunctionSummary &&Result);
  void commitPreliminary(const BasicBlockNode *EntryNode,
                         FunctionSummary &&AnalysisResult,
                         revng::ConvergenceMonitor &Convergence,
                         llvm::function_ref<void(const BasicBlockNode *)>
                           Enqueue);
  void analyzeABI();
  Changes analyzeFunctionABI(const model::Function &Function,
                             OutlinedFunction &OutlinedFunction,
                             OpaqueRegisterUser &Clobberer);
  void applyABIDeductions();

  /// Under the Microsoft x64 ABI a function returns in `rax` or in `xmm0`,
  /// never in both.
  ///
  /// \param Returned the registers each function may return a value in
  ///
  /// \return for each function that may return in both, the registers to drop,
  ///         if the calls to it show which one it returns in
  std::map<MetaAddress, CSVSet>
  surplusReturnRegisters(const std::map<MetaAddress, CSVSet> &Returned) const;

  /// \return the registers any of \p CSVs belongs to
  abi::Definition::RegisterSet registersOf(const CSVSet &CSVs) const;

  /// \return the CSVs that compose \p Registers
  CSVSet csvsOf(const abi::Definition::RegisterSet &Registers) const;
  CSVSet csvsOf(const abi::Definition::RegisterSet &Registers,
                const CSVSet &Used) const;

  /// \return the arguments or the return values that the raw \p Registers
  ///         become once `applyABIDeductions` has run
  CSVSet deducedArguments(const CSVSet &Registers) const;
  CSVSet deducedReturnValues(const CSVSet &Registers) const;

  /// Finish the population of the model by building the prototype
  void finalizeModel();

  // Calls propagatePrototypesInFunction for all functions in Binary
  void propagatePrototypes();

  /// Propagate prototypes to callers, returning true if the function was renamed
  bool propagatePrototypesInFunction(model::Function &Function);

private:
  /// Record in \p Inserter the registers whose lowest CSV is in \p CSVs.
  void recordRegisters(const efa::CSVSet &CSVs, auto Inserter);

  CSVSet computePreservedCSVs(const CSVSet &ClobberedRegisters) const;

  TrackingSortedVector<model::Register::Values>
  computePreservedRegisters(const CSVSet &ClobberedRegisters) const;

  Changes runAnalyses(MetaAddress EntryAddress,
                      OutlinedFunction &OutlinedFunction);

  CSVSet findWrittenRegisters(llvm::Function *F);

  /// \return the argument registers \p F stores to the register save area of
  /// a variadic function, if it has one
  CSVSet findVariadicRegisters(llvm::Function &F);

  /// \return the prototype of the call ending \p CallerBlock to the variadic
  /// function \p Callee: its fixed arguments and the variable ones the caller
  /// sets, or nothing if the callee has no raw prototype
  model::UpcastableType
  buildPrototypeForVariadicCall(const FunctionSummary &CallerSummary,
                                const efa::BasicBlock &CallerBlock,
                                const model::Function &Callee);

  model::UpcastableType
  buildPrototypeForIndirectCall(const FunctionSummary &CallerSummary,
                                const efa::BasicBlock &CallerBlock,
                                const std::set<MetaAddress> *Targets);
};

/// A call whose callee is loaded from writable memory, such as a function
/// pointer a program selects at run time among implementations for the CPU,
/// may call any function stored there: the one the memory starts with, from
/// its relocation, and every one the program stores to it. When every store
/// to that address stores known functions, the call calls one of them.
void DetectABI::findSlotCallees() {
  // What each constant address may hold, from every function's stores
  std::map<uint64_t, std::optional<std::set<uint64_t>>> Stored;
  for (const model::Function &Function : Binary->Functions()) {
    const auto &Summary = Oracle.getLocalFunction(Function.Entry());
    for (const auto &[Address, Values] : Summary.SlotStores) {
      auto [It, New] = Stored.try_emplace(Address, std::set<uint64_t>{});
      if (not It->second)
        continue;
      if (not Values)
        It->second.reset();
      else
        It->second->insert(Values->begin(), Values->end());
    }
  }

  auto Architecture = Binary->Architecture();
  auto PointerSize = getPointerSize(Architecture);
  auto FunctionAt = [&](MetaAddress Address) -> MetaAddress {
    MetaAddress Entry = Address.toPC(Architecture);
    if (Entry.isInvalid() or Binary->Functions().count(Entry) == 0)
      return MetaAddress::invalid();
    return Entry;
  };
  auto InitialFunction = [&](uint64_t Address) -> MetaAddress {
    for (const model::Segment &Segment : Binary->Segments())
      for (const model::Relocation &Relocation : Segment.Relocations())
        if (Relocation.Address().address() == Address
            and Relocation.Type() == model::RelocationType::Absolute
            and Relocation.Size() == PointerSize)
          return FunctionAt(Segment.StartAddress() + Relocation.Addend());
    return MetaAddress::invalid();
  };

  for (const model::Function &Function : Binary->Functions()) {
    const auto &Summary = Oracle.getLocalFunction(Function.Entry());
    for (const auto &[BlockID, Address] : Summary.CallSlots) {
      // Only calls the CFG still has no callee for
      bool Unknown = false;
      for (const efa::BasicBlock &Block : Summary.CFG)
        if (Block.ID() == BlockID)
          for (const auto &Edge : Block.Successors())
            if (auto *Call = dyn_cast<efa::CallEdge>(Edge.get()))
              Unknown = not Call->Destination().isValid()
                        and Call->DynamicFunction().empty();
      if (not Unknown)
        continue;

      MetaAddress Initial = InitialFunction(Address);
      if (Initial.isInvalid())
        continue;
      std::set<MetaAddress> Callees{ Initial };
      if (auto It = Stored.find(Address); It != Stored.end()) {
        if (not It->second)
          continue;
        bool AllFunctions = true;
        for (uint64_t Value : *It->second) {
          MetaAddress Callee = FunctionAt(MetaAddress::fromGeneric(Architecture,
                                                                   Value));
          AllFunctions = AllFunctions and Callee.isValid();
          Callees.insert(Callee);
        }
        if (not AllFunctions)
          continue;
      }

      revng_log(Log,
                "The call in " << BlockID.toString() << " of "
                               << Function.Entry().toString() << " calls one of "
                               << Callees.size() << " functions through "
                               << Address);
      for (const MetaAddress &Callee : Callees)
        SlotCallers[Callee].insert(Function.Entry());
      SlotCallees[{ Function.Entry(), BlockID }] = std::move(Callees);
    }
  }

  // The functions stored in such memory are often found only from data, in
  // the second run, after their callers got a prototype; the callers'
  // prototypes and the calls' prototypes are built again from what this run
  // finds
  for (const auto &[Key, Callees] : SlotCallees) {
    model::Function &Caller = Binary->Functions().at(Key.first);
    Caller.Prototype() = model::UpcastableType();
    if (not Key.second.isInlined())
      Caller.CallSitePrototypes().erase(Key.second.notInlinedAddress());
  }
}

void DetectABI::computeApproximateCallGraph() {
  using llvm::BasicBlock;

  // Temporary worklist to collect the function entrypoints
  llvm::SmallVector<BasicBlock *, 8> Worklist;
  std::set<MetaAddress> HasDirectCallers;

  // Create an over-approximated call graph
  for (const auto &Function : Binary->Functions()) {
    auto *Entry = Root.getBlockAt(Function.Entry());
    BasicBlockNode Node{ Function.Entry() };
    BasicBlockNode *GraphNode = ApproximateCallGraph.addNode(Node);
    BasicBlockNodeMap[Entry] = GraphNode;
  }

  for (const auto &Function : Binary->Functions()) {
    llvm::SmallSet<BasicBlock *, 8> Visited;
    auto *Entry = Root.getBlockAt(Function.Entry());
    revng_assert(Entry != nullptr);

    BasicBlockNode *StartNode = BasicBlockNodeMap[Entry];
    revng_assert(StartNode != nullptr);
    Worklist.emplace_back(Entry);

    while (!Worklist.empty()) {
      BasicBlock *Current = Worklist.pop_back_val();
      Visited.insert(Current);

      if (hasMarker(Current, FunctionCallMarker)) {
        // If not an indirect call, add the node to the CG
        if (BasicBlock *Callee = getFunctionCallCallee(Current)) {
          BasicBlockNode *GraphNode = nullptr;
          auto It = BasicBlockNodeMap.find(Callee);
          if (It != BasicBlockNodeMap.end()) {
            auto IsCurrentSuccessor = [&It](auto &Successor) {
              return Successor == It->second;
            };
            if (not any_of(StartNode->successors(), IsCurrentSuccessor))
              StartNode->addSuccessor(It->second);
            HasDirectCallers.insert(It->second->Address);
          }
        }
        BasicBlock *Next = getFallthrough(Current);
        revng_assert(Next != nullptr);

        if (!Visited.contains(Next))
          Worklist.push_back(Next);

      } else {

        for (BasicBlock *Successor : successors(Current)) {
          // A branch to another function's entry calls it as a tail call
          auto It = BasicBlockNodeMap.find(Successor);
          if (It != BasicBlockNodeMap.end()
              and It->second->Address != Function.Entry()) {
            auto IsCurrentSuccessor = [&It](auto &Successor) {
              return Successor == It->second;
            };
            if (not any_of(StartNode->successors(), IsCurrentSuccessor))
              StartNode->addSuccessor(It->second);
          }
          if (not isPartOfRootDispatcher(Successor)
              && !Visited.contains(Successor)) {
            revng_assert(Successor != nullptr);
            Worklist.push_back(Successor);
          }
        }
      }
    }
  }

  for (const auto &Function : Binary->Functions())
    if (not HasDirectCallers.contains(Function.Entry())
        or not Function.ExportedNames().empty())
      UnknownCallers.insert(Function.Entry());

  // Create a root entry node for the call-graph, connect all the nodes to it,
  // and perform a post-order traversal. Keep in mind that adding a root node
  // as a predecessor to all nodes does not affect POT of any node, except the
  // root node itself.
  BasicBlockNode *RootNode = ApproximateCallGraph.addNode(MetaAddress());
  ApproximateCallGraph.setEntryNode(RootNode);

  for (const auto &[_, Node] : BasicBlockNodeMap)
    RootNode->addSuccessor(Node);

  // Dump the call-graph, if requested
  if (CallGraphOutputPath.getNumOccurrences() == 1) {
    std::error_code EC;
    raw_fd_ostream OutputCG(CallGraphOutputPath, EC);
    revng_assert(!EC);
    llvm::WriteGraph(OutputCG, &ApproximateCallGraph);
  }
}

/// Analyze the function at \p Entry. A function's first analysis has no CFG of
/// its own to tell its returns from tail calls, so it clobbers at each return
/// what a tail call would; one that calls nothing is analyzed again at once,
/// knowing its returns, which tells exactly what it preserves.
FunctionSummary
DetectABI::analyzeKnowingReturns(const MetaAddress &Entry,
                                 PreliminaryAnalysisInputs *Inputs) {
  LogFocus Focus(Entry);
  return knowingReturns(Entry, Analyzer.analyze(Entry, Inputs));
}

/// \p Result, or, if it is the first analysis of a function that calls
/// nothing, the analysis of the function knowing the returns \p Result found
FunctionSummary DetectABI::knowingReturns(const MetaAddress &Entry,
                                          FunctionSummary &&Result) {
  auto &CFG = Oracle.getLocalFunction(Entry).CFG;
  if (CFG.empty() and not callsAnything(Result.CFG) and returns(Result.CFG)) {
    CFG = Result.CFG;
    return Analyzer.analyze(Entry);
  }
  return std::move(Result);
}

/// Analyze the function at \p Entry, unless its latest analysis read only
/// answers that are still the same, in which case it would compute the same
/// result again.
///
/// The second run of DetectABI over a module starts from a new oracle that
/// imports the prototypes the first run wrote to the model, and analyzes every
/// function again, mostly with the same answers.
FunctionSummary DetectABI::analyzeOrReuse(const MetaAddress &Entry) {
  if (not ReusePreliminary)
    return analyzeKnowingReturns(Entry);

  if (auto Previous = Analyses.reusable(Entry, Oracle, *Binary)) {
    llvm::Task Task(1, "Reuse the previous analysis");
    if (CheckReuse) {
      FunctionSummary Fresh = analyzeKnowingReturns(Entry);
      bool Equal = Fresh == *Previous;
      revng_log(ReuseLog,
                "Checked the reuse of " << Entry.toString() << ": "
                                        << (Equal ? "equal" : "DIFFERENT"));
      return Fresh;
    }

    revng_log(ReuseLog, "Reusing the analysis of " << Entry.toString());
    return std::move(*Previous);
  }

  revng_log(ReuseLog, "Analyzing " << Entry.toString());
  PreliminaryAnalysisInputs Inputs = Analyses.newInputs();
  FunctionSummary Result = analyzeKnowingReturns(Entry, &Inputs);
  Analyses.record(Entry, std::move(Inputs), Result);
  return Result;
}

/// Commit the preliminary analysis of the function at \p EntryNode: cache its
/// CFG, record its summary and, if it changed, pass the functions to analyze
/// again to \p Enqueue
void DetectABI::commitPreliminary(const BasicBlockNode *EntryNode,
                                  FunctionSummary &&AnalysisResult,
                                  revng::ConvergenceMonitor &Convergence,
                                  llvm::function_ref<void(const BasicBlockNode *)>
                                    Enqueue) {
  MetaAddress EntryPointAddress = EntryNode->Address;

  if (Log.isEnabled()) {
    AnalysisResult.dump(Log);
    Log << DoLog;
  }

  // Serialize CFG in the ControlFlowGraphCache
  {
    TupleTree<efa::FunctionBundle> New;
    efa::ControlFlowGraph &Main = New->MainFunction();
    Main.Entry() = EntryNode->Address;
    Main.Blocks() = AnalysisResult.CFG;
    Main.simplify(*Binary);
    FMC.set(std::move(New));
  }

  // Perform some early sanity checks once the CFG is ready
  revng_assert(AnalysisResult.CFG.size() > 0);

  if (not Binary->Functions()[EntryPointAddress].Prototype().isEmpty()) {
    auto &Summary = Oracle.getLocalFunction(EntryPointAddress);
    Summary.CFG = std::move(AnalysisResult.CFG);
    Summary.CallSlots = std::move(AnalysisResult.CallSlots);
    Summary.SlotStores = std::move(AnalysisResult.SlotStores);
    Convergence.visit(EntryPointAddress.toString(),
                      summaryState(Summary),
                      false);
    return;
  }

  // A function that calls nothing was analyzed knowing its returns: what it
  // clobbers is exact
  using Clobbers = FunctionSummaryOracle::Clobbers;
  Clobbers How = not callsAnything(AnalysisResult.CFG)
                     and returns(AnalysisResult.CFG) ?
                   Clobbers::Exact :
                   Clobbers::Merge;

  bool Changed = Oracle.registerLocalFunction(EntryPointAddress,
                                              std::move(AnalysisResult),
                                              How);
  Convergence.visit(EntryPointAddress.toString(),
                    summaryState(Oracle.getLocalFunction(EntryPointAddress)),
                    Changed);

  revng_assert(Oracle.getLocalFunction(EntryPointAddress).CFG.size() > 0);

  // If we got improved results for a function, we need to recompute its
  // callers, and if a caller turns out to be an inline function, the
  // callers of the inline function too.
  if (Changed) {
    revng_log(Log,
              "Entry " << EntryPointAddress.toString() << " has changed");
    LoggerIndent Indent(Log);
    OnceQueue<const BasicBlockNode *> InlineFunctionWorklist;
    InlineFunctionWorklist.insert(EntryNode);

    while (!InlineFunctionWorklist.empty()) {
      const BasicBlockNode *Node = InlineFunctionWorklist.pop();
      MetaAddress NodeAddress = Node->Address;
      revng_log(Log,
                "Re-enqueuing callers of " << NodeAddress.toString() << ":");
      LoggerIndent Indent(Log);
      for (auto *Caller : Node->predecessors()) {
        // Root node?
        if (Caller->Address.isInvalid())
          continue;

        // If it's inline, re-enqueue its callers too
        MetaAddress CallerPC = Caller->Address;
        const auto &CallerSummary = Oracle.getLocalFunction(CallerPC);
        using namespace model::FunctionAttribute;
        if (CallerSummary.Attributes.contains(HasOneBrokenReturn))
          InlineFunctionWorklist.insert(Caller);

        if (Binary->Functions().at(CallerPC).Prototype().isEmpty()) {
          revng_log(Log, CallerPC.toString());
          Enqueue(Caller);
        }
      }
    }
  }
}

namespace {

/// A function shipped to a worker, with what shipping it read
struct ShippedPreliminary {
  PreliminaryAnalysisInputs Inputs;
  ShippedAnalysis Analysis;
  unsigned Attempt = 0;
};

} // namespace

/// The preliminary analysis with the optimization pipeline on \p Workers
/// threads. Functions are shipped ahead of the one committed next, and
/// committed in the order of the sequential loop. A shipped function is
/// committed only if everything its shipping read from the oracle and the
/// model still gets the same answer, the test the reuse of preliminary
/// analyses relies on; otherwise it is shipped again. The commits are those of
/// the sequential loop with -detect-abi-round-trip.
void DetectABI::preliminaryFunctionAnalysisInParallel(BasicBlockQueue &Queue,
                                                      revng::ConvergenceMonitor
                                                        &Convergence,
                                                      unsigned Workers) {
  using Branches = std::vector<IndirectBranchFacts>;
  using Worklist = SpeculativeWorklist<const BasicBlockNode *,
                                       ShippedPreliminary,
                                       Branches>;

  // Assign the tag IDs before any worker can read them
  FunctionTags::Tag::init();

  Worklist ToAnalyze;
  while (not Queue.empty())
    ToAnalyze.insert(Queue.pop());

  WorklistTask Task(ToAnalyze.size(), "Analyze functions");
  std::map<MetaAddress, unsigned> Attempts;

  Worklist::Callbacks C;
  C.Prepare = [&](const BasicBlockNode *Node)
    -> std::optional<ShippedPreliminary> {
    const MetaAddress &Entry = Node->Address;

    // Its previous analysis is likely to be reused at its commit
    if (ReusePreliminary and Analyses.reusable(Entry, Oracle, *Binary))
      return std::nullopt;

    PreliminaryAnalysisInputs Inputs = Analyses.newInputs();
    ShippedAnalysis Analysis = Analyzer.ship(Entry, &Inputs);
    return ShippedPreliminary{ std::move(Inputs),
                               std::move(Analysis),
                               Attempts[Entry]++ };
  };

  C.Cost = [](const ShippedPreliminary &Shipped) {
    return Shipped.Analysis.Instructions;
  };

  C.Work = [](const ShippedPreliminary &Shipped) {
    if (WorkerDelay != 0) {
      size_t Hash = llvm::hash_combine(Shipped.Analysis.Address.toString(),
                                       Shipped.Attempt);
      std::this_thread::sleep_for(std::chrono::microseconds(Hash
                                                            % WorkerDelay));
    }
    return CFGAnalyzer::runShipped(Shipped.Analysis);
  };

  C.Commit = [&](const BasicBlockNode *Node,
                 std::optional<ShippedPreliminary> &Shipped,
                 std::optional<Branches> &Facts) {
    const MetaAddress &Entry = Node->Address;

    // Decide as analyzeOrReuse does at this point of the sequential loop
    std::optional<FunctionSummary> Result;
    if (ReusePreliminary)
      Result = Analyses.reusable(Entry, Oracle, *Binary);

    if (not Result.has_value()) {
      if (not Shipped.has_value()
          or not Shipped->Inputs.stillHold(Entry, Oracle, *Binary))
        return false;

      Result = knowingReturns(Entry,
                              Analyzer.finish(std::move(Shipped->Analysis),
                                              *Facts,
                                              &Shipped->Inputs));
      if (ReusePreliminary)
        Analyses.record(Entry, std::move(Shipped->Inputs), *Result);
    }

    Task.advance(ToAnalyze.size(), Entry.toString());
    commitPreliminary(Node,
                      std::move(*Result),
                      Convergence,
                      [&](const BasicBlockNode *Caller) {
                        ToAnalyze.insert(Caller);
                      });
    return true;
  };

  // Shipping a function reads the summaries of its callees
  C.Reads = [](const BasicBlockNode *Node) {
    std::vector<const BasicBlockNode *> Callees;
    for (const BasicBlockNode *Callee : Node->successors())
      Callees.push_back(Callee);
    return Callees;
  };

  unsigned Ahead = AnalysesAhead != 0 ? AnalysesAhead : 16 * Workers;
  ToAnalyze.run(C, Workers, Ahead, WorkerInstructions);

  const auto &Statistics = ToAnalyze.statistics();
  llvm::Task Summary(1,
                     "Analyzed on " + llvm::Twine(Workers) + " workers: "
                       + llvm::Twine(Statistics.Committed) + " commits, "
                       + llvm::Twine(Statistics.Prepared) + " preparations, "
                       + llvm::Twine(Statistics.Repeated) + " repeated, "
                       + llvm::Twine(static_cast<uint64_t>(
                         Statistics.Waiting.count()))
                       + " s waiting for workers");
}

void DetectABI::preliminaryFunctionAnalysis() {
  revng_log(Log, "Running the preliminary function analysis");
  LoggerIndent LodIndent(Log);

  BasicBlockQueue EntrypointsQueue;

  //
  // Populate queue of entry points
  //

  // Create an over-approximated call graph of the program. A queue of all the
  // function entrypoints is maintained.
  for (auto *Node : llvm::post_order(&ApproximateCallGraph)) {
    // Ignore entry node
    if (Node == ApproximateCallGraph.getEntryNode())
      continue;

    // The intraprocedural analysis will be scheduled only for those functions
    // which have `Invalid` as type.
    auto &Function = Binary->Functions().at(Node->Address);
    EntrypointsQueue.insert(Node);
  }

  revng_assert(Binary->Functions().size() == EntrypointsQueue.size());

  //
  // Process the queue
  //

  UnboundedScanLimits Limits;
  revng::ConvergenceMonitor Convergence("preliminary function analysis");

  unsigned Workers = Jobs;
  if (Workers > 1
      and (anyLoggerEnabled() or CheckReuse
           or not CFGAnalyzer::canRunInParallel())) {
    Workers = 1;
  }

  if (Workers > 1) {
    preliminaryFunctionAnalysisInParallel(EntrypointsQueue, Convergence, Workers);
  } else {
    WorklistTask Task(EntrypointsQueue.size(), "Analyze functions");
    while (!EntrypointsQueue.empty()) {
      const BasicBlockNode *EntryNode = EntrypointsQueue.pop();
      MetaAddress EntryPointAddress = EntryNode->Address;
      Task.advance(EntrypointsQueue.size(), EntryPointAddress.toString());
      revng_log(Log, "Analyzing " << EntryPointAddress.toString());
      LoggerIndent Indent(Log);

      commitPreliminary(EntryNode,
                        analyzeOrReuse(EntryPointAddress),
                        Convergence,
                        [&](const BasicBlockNode *Caller) {
                          EntrypointsQueue.insert(Caller);
                        });
    }
  }

  // Register all indirect call sites in all functions, we'll need to fill in
  // their prototypes
  for (auto &Function : Binary->Functions()) {
    auto &CFG = Oracle.getLocalFunction(Function.Entry()).CFG;
    revng_log(Log,
              "Registering indirect call sites of "
                << Function.Entry().toString());
    for (efa::BasicBlock &Block : CFG) {
      for (auto &Edge : Block.Successors()) {
        if (auto *Call = dyn_cast<CallEdge>(Edge.get())) {
          // A call to a dynamic function has the dynamic function's prototype
          if (Call->isIndirect() and Call->DynamicFunction().empty()) {
            revng_log(Log,
                      "Registering " << Function.Entry().toString() << " "
                                     << Block.ID().toString());
            // Keep any call-site summary already imported from the model. For a
            // newly discovered indirect call site, seed it with the default
            // ABI's clobbered registers and final stack offset (with empty
            // ABIResults) rather than an empty summary: otherwise the outliner
            // emits no clobbers at the call site during the ABI fixed point,
            // making indirect calls look like they preserve every volatile
            // register and leaving indirect tail-call thunks with no tracked
            // register CSVs.
            if (Oracle.getExactCallSite(Function.Entry(), Block.ID()).first
                == nullptr) {
              auto IndirectDefault = Oracle.getDefault().clone();
              IndirectDefault.ABIResults = {};
              Oracle.registerCallSite(Function.Entry(),
                                      Block.ID(),
                                      std::move(IndirectDefault),
                                      Call->IsTailCall());
            }
          }
        }
      }
    }
  }
}

namespace {

/// Run a function pipeline on the outlined stubs, and on nothing else.
///
/// The module still holds `root` and the helpers. The analysis never looks at
/// them and the rest of the pipeline needs them intact, so they are left alone.
/// `InlineHelpersPass` picks the functions it inlines into the same way, and by
/// this point the stubs are the only thing wearing the tag.
class IsolatedOnlyPass : public llvm::PassInfoMixin<IsolatedOnlyPass> {
private:
  llvm::FunctionPassManager FPM;

public:
  explicit IsolatedOnlyPass(llvm::FunctionPassManager &&FPM) :
    FPM(std::move(FPM)) {}

public:
  llvm::PreservedAnalyses run(llvm::Module &M,
                              llvm::ModuleAnalysisManager &MAM) {
    using namespace llvm;
    auto &FAM = MAM.getResult<FunctionAnalysisManagerModuleProxy>(M)
                  .getManager();

    for (Function &F : M)
      if (FunctionTags::Isolated.isTagOf(&F))
        FPM.run(F, FAM);

    return PreservedAnalyses::none();
  }
};

} // namespace

/// Inline the helpers, then say what the CSVs are for and let the standard
/// machinery simplify the ones the analysis ignores.
///
/// While a CSV is a global, no pass may drop a store to it: the caller or a
/// callee could be watching. As a local it is ordinary memory, and `mem2reg`
/// both deletes the stores nobody reads and turns the ones somebody does read
/// into plain SSA edges.
static void prepareFunctions(llvm::Module &M,
                             model::Architecture::Values Architecture) {
  using namespace llvm;

  LoopAnalysisManager LAM;
  FunctionAnalysisManager FAM;
  CGSCCAnalysisManager CGAM;
  ModuleAnalysisManager MAM;

  PassBuilder PB;
  PB.registerModuleAnalyses(MAM);
  PB.registerCGSCCAnalyses(CGAM);
  PB.registerFunctionAnalyses(FAM);
  PB.registerLoopAnalyses(LAM);
  PB.crossRegisterProxies(LAM, FAM, CGAM, MAM);

  FunctionPassManager FPM;

  // A sub-register write reads the register back in order to preserve what it
  // does not touch, which makes it look read-before-written. Mark that merge
  // before anything else moves the value it reads, or the register is reported
  // as an argument.
  FPM.addPass(IgnorePreservedBitsPass());

  // Give the copy of a value the CSV the original went to, while both stores
  // are still there to be seen.
  SmallVector<WeakVH> Loads;
  FPM.addPass(ChainCSVWritesPass(Loads));

  // `mem2reg` rather than SROA: the CSVs are scalars, so promotion is all that
  // is needed, and unlike SROA it cannot touch the CFG. The call sites the
  // analysis reports are keyed by basic block, and the CFG they are matched
  // against was recorded before this point.
  auto IsNotARegister = [Architecture](const llvm::GlobalVariable &CSV) {
    auto Register = model::Register::fromCSVName(CSV.getName(), Architecture);
    return Register == model::Register::Invalid;
  };
  FPM.addPass(PromoteGlobalToLocalPass(IsNotARegister));
  FPM.addPass(PromotePass());

  ModulePassManager MPM;

  // Inline `revng_inline`-tagged helper calls so the ABI dataflow analysis can
  // observe the helpers' register reads and writes directly. Helpers whose
  // per-call critical arguments are not LLVM constants here survive un-inlined
  // and are consumed as opaque calls by the analysis.
  MPM.addPass(InlineHelpersPass());

  MPM.addPass(IsolatedOnlyPass(std::move(FPM)));

  MPM.run(M, MAM);

  // A write nobody uses is gone by now, and the load it lent to the copy of its
  // value is left without a reader. Drop it, or the write it reads would look
  // read even where nothing ever looked at the copy.
  //
  // A plain `DCEPass` cannot do this: `precall_hook` and its siblings are
  // `memory(none)` calls returning nothing, so it would take the markers the
  // analysis matches its call sites against with it.
  for (WeakVH &Chained : Loads)
    if (auto *Load = cast_or_null<LoadInst>(Chained);
        Load != nullptr and Load->use_empty())
      Load->eraseFromParent();

  // The outlined stubs live in the module, so a single dump captures them all,
  // as the analysis is about to read them.
  if (not DumpPostInline.empty())
    dumpModule(&M, DumpPostInline.c_str());
}

void DetectABI::analyzeABI() {
  revng_log(Log, "Running ABI analyses");
  LoggerIndent Indent(Log);

  llvm::Task Task(3, "analyzeABI");
  std::map<MetaAddress, std::unique_ptr<OutlinedFunction>> Functions;

  // Create all temporary functions
  Task.advance("Create temporary functions");
  llvm::Task OutlineTask(Binary->Functions().size(), "Outline functions");
  for (model::Function &Function : Binary->Functions()) {
    const MetaAddress &Entry = Function.Entry();
    OutlineTask.advance(Entry.toString());
    auto NewFunction = std::make_unique<OutlinedFunction>(Analyzer
                                                            .outline(Entry));
    Functions[Function.Entry()] = std::move(NewFunction);
  }
  OutlineTask.complete();

  // `InlineHelpersPass` only inlines into `Isolated` functions, so we tag the
  // outlined stubs as such. These stubs are temporary and are discarded with
  // the cloned module once the analysis ends, so the tag never escapes. The
  // tag is also what keeps the rest of the pipeline below off `root` and the
  // helpers.
  for (auto &[Entry, OutlinedFn] : Functions)
    FunctionTags::Isolated.addTo(OutlinedFn->Function.get());

  // When `--debug-names` is set, rename each outlined stub from the
  // metaaddress-based identifier to its source-symbol name, using the same
  // `llvmName` scheme as the rest of the pipeline. Done before anything runs,
  // so that whatever a pass logs or dumps says the same names.
  if (DebugNames) {
    for (auto &[Entry, OutlinedFn] : Functions) {
      llvm::Function *F = OutlinedFn->Function.get();
      F->setName(llvmName(Binary->Functions().at(Entry)));
    }
  }

  Task.advance("Prepare the functions");
  prepareFunctions(M, Binary->Architecture());

  // Push this into analyzeFunction
  OpaqueRegisterUser RegisterUser(&M);

  // TODO: this really needs to become a monotone framework
  Task.advance("Run fixed-point analyses");
  llvm::Task FixedPointTask({}, "Fixed-point analysis");
  UniquedQueue<model::Function *> ToAnalyze;
  for (model::Function &Function : Binary->Functions())
    ToAnalyze.insert(&Function);

  // Change the oracle default prototype to have no arguments nor return values
  {
    auto NewDefault = Oracle.getDefault().clone();
    NewDefault.ABIResults.ArgumentsRegisters = {};
    NewDefault.ABIResults.ReturnValuesRegisters = {};
    Oracle.setDefault(std::move(NewDefault));
  }

  unsigned Runs = 0;
  revng::ConvergenceMonitor Convergence("ABI fixed point");
  while (not ToAnalyze.empty()) {
    model::Function &Function = *ToAnalyze.pop();
    revng_log(Log, "Analyzing " << Function.Entry().toString());
    FixedPointTask.advance(llvmName(Function));
    OutlinedFunction &OutlinedFunction = *Functions.at(Function.Entry());
    Changes Changes = analyzeFunctionABI(Function,
                                         OutlinedFunction,
                                         RegisterUser);
    const auto &Summary = Oracle.getLocalFunction(Function.Entry());
    Convergence.visit(Function.Entry().toString(),
                      abiState(Summary.ABIResults),
                      Changes.Function);

    if (Changes.Function) {
      revng_log(Log, "The function has changed, re-enqueing all callers:");
      LoggerIndent Indent(Log);
      // The prototype of the function we analyzed has changed, reanalyze
      // callers
      auto *EntryBlock = Root.getBlockAt(Function.Entry());
      auto &FunctionNode = BasicBlockNodeMap[EntryBlock];
      for (auto &CallerNode : FunctionNode->predecessors()) {
        if (CallerNode->Address.isValid()) {
          revng_log(Log, CallerNode->Address.toString());
          ToAnalyze.insert(&Binary->Functions().at(CallerNode->Address));
        }
      }
      if (auto It = SlotCallers.find(Function.Entry());
          It != SlotCallers.end()) {
        for (const MetaAddress &Caller : It->second) {
          revng_log(Log, Caller.toString() << " through memory");
          ToAnalyze.insert(&Binary->Functions().at(Caller));
        }
      }
    }

    // Register for re-analysis all the callees for which we have new
    // information
    for (const MetaAddress &ToReanalyze : Changes.Callees) {
      revng_assert(ToReanalyze.isValid());
      revng_log(Log, "Re-enqueing callee " << ToReanalyze.toString());
      ToAnalyze.insert(&Binary->Functions().at(ToReanalyze));
    }
  }
}

Changes DetectABI::analyzeFunctionABI(const model::Function &Function,
                                      OutlinedFunction &OutlinedFunction,
                                      OpaqueRegisterUser &RegisterReader) {
  revng_log(Log, "Analyzing the ABI of " << Function.Entry().toString());

  //
  // Enrich all the call sites
  //

  // Collect all calls to precall_hook and postcall_hook
  SmallVector<std::pair<CallInst *, bool>> Hooks;
  for (Instruction &I : instructions(OutlinedFunction.Function.get())) {
    if (CallInst *CallToPreHook = getCallTo(&I, Analyzer.preCallHook())) {
      Hooks.emplace_back(CallToPreHook, true);
    } else if (CallInst *CallToPostHook = getCallTo(&I,
                                                    Analyzer.postCallHook())) {
      Hooks.emplace_back(CallToPostHook, false);
    }
  }

  // The dynamic function each call calls. A call through a register loaded
  // from a dynamic function's slot earlier names no symbol in the IR, but its
  // call edge does.
  std::map<BasicBlockID, StringRef> DynamicCallees;
  for (const efa::BasicBlock &Block :
       Oracle.getLocalFunction(Function.Entry()).CFG)
    for (const auto &Edge : Block.Successors())
      if (auto *Call = dyn_cast<efa::CallEdge>(Edge.get()))
        if (not Call->DynamicFunction().empty())
          DynamicCallees[Block.ID()] = Call->DynamicFunction();

  // Under an ABI that assigns arguments by position, an argument is in either
  // the general purpose or the vector register of its position, never both:
  // a callee taking the general purpose register of a position does not read
  // the vector register of the same position as an argument, whatever value is
  // left in it
  std::map<const GlobalVariable *, GlobalVariable *> SamePosition;
  if (Binary->DefaultABI() != model::ABI::Invalid) {
    const auto &ABI = abi::Definition::get(Binary->DefaultABI());
    if (ABI.ArgumentsArePositionBased()) {
      const auto &GPRs = ABI.GeneralPurposeArgumentRegisters();
      const auto &Vectors = ABI.FloatArgumentRegisters();
      for (size_t I = 0; I < std::min(GPRs.size(), Vectors.size()); ++I) {
        auto GPRCSVs = csvsOf({ GPRs[I] });
        if (GPRCSVs.size() != 1)
          continue;
        for (auto *CSV : csvsOf({ Vectors[I] }))
          SamePosition[CSV] = *GPRCSVs.begin();
      }
    }
  }
  auto IsArgument = [&SamePosition](const CSVSet &Arguments,
                                    const GlobalVariable *CSV) {
    auto It = SamePosition.find(CSV);
    return It == SamePosition.end() or not Arguments.contains(It->second);
  };

  revng::IRBuilder Builder(M.getContext());
  for (auto &[Call, IsPreHook] : Hooks) {
    auto CallerBlock = BasicBlockID::fromValue(Call->getArgOperand(0));
    auto CalleeAddress = MetaAddress::fromValue(Call->getArgOperand(1));
    auto ExtractString = extractFromConstantStringPtr;
    StringRef CalleeSymbol = ExtractString(Call->getArgOperand(2));
    if (CalleeSymbol.empty())
      if (auto It = DynamicCallees.find(CallerBlock);
          It != DynamicCallees.end())
        CalleeSymbol = It->second;
    auto &&[Summary, _] = Oracle.getCallSite(Function.Entry(),
                                             CallerBlock,
                                             CalleeAddress,
                                             CalleeSymbol);
    auto &ABIResults = Summary->ABIResults;

    auto *BB = Call->getParent();
    if (IsPreHook) {
      Builder.SetInsertPoint(Call);
      for (auto *CSV : ABIResults.ArgumentsRegisters) {
        if (not IsArgument(ABIResults.ArgumentsRegisters, CSV))
          continue;
        // Inject a virtual read of the arguments of the callee
        // TODO: drop const_cast. Unfortunately it requires a significant
        //       refactoring.
        RegisterReader.read(Builder, const_cast<GlobalVariable *>(CSV));
      }

      // A call through memory holding known functions reads what one of them
      // consumes, as a call to it does: the caller may pass on registers it
      // does not touch itself
      if (auto It = SlotCallees.find({ Function.Entry(), CallerBlock });
          It != SlotCallees.end())
        for (const MetaAddress &Target : It->second) {
          const CSVSet &Consumed = Oracle.getLocalFunction(Target)
                                     .ABIResults.ConsumedRegisters;
          for (auto *CSV : Consumed)
            if (IsArgument(Consumed, CSV))
              RegisterReader.read(Builder, const_cast<GlobalVariable *>(CSV));
        }

      // Ensure the precall_hook is the first instruction of the block
      BB->splitBasicBlockBefore(Call);
    } else {
      // Ensure the postcall_hook is the last instruction of the block
      BB->splitBasicBlockBefore(Call->getNextNode());

      Builder.SetInsertPoint(BB, BB->getFirstInsertionPt());
      for (auto *CSV : ABIResults.ReturnValuesRegisters) {
        // Inject a virtual write to the return values of the callee
        // TODO: drop const_cast. Unfortunately it requires a significant
        //       refactoring.
        RegisterReader.write(Builder, const_cast<GlobalVariable *>(CSV));
      }
    }
  }

  // Perform the analysis
  Changes Changes = runAnalyses(Function.Entry(), OutlinedFunction);

  RegisterReader.purgeCreated();

  return Changes;
}

abi::Definition::RegisterSet
DetectABI::registersOf(const CSVSet &CSVs) const {
  abi::Definition::RegisterSet Result;
  model::Architecture::Values Architecture = Binary->Architecture();
  for (const auto &Register : model::Architecture::registers(Architecture)) {
    for (const model::Register::CSV &RegisterCSV :
         model::Register::getCSVs(Register)) {
      // A register is an argument or a return value if its lowest CSV is
      if (RegisterCSV.StartOffset != 0)
        continue;

      llvm::GlobalVariable *CSV = M.getGlobalVariable(RegisterCSV.Name, true);
      if (CSV != nullptr and CSVs.contains(CSV))
        Result.emplace(Register);
    }
  }

  return Result;
}

CSVSet DetectABI::csvsOf(const abi::Definition::RegisterSet &Registers) const {
  CSVSet Result;
  for (const auto &Register : Registers) {
    for (const model::Register::CSV &RegisterCSV :
         model::Register::getCSVs(Register)) {
      llvm::GlobalVariable *CSV = M.getGlobalVariable(RegisterCSV.Name, true);
      if (CSV != nullptr)
        Result.insert(CSV);
    }
  }

  return Result;
}

/// The CSVs of \p Registers that are in \p Used, and the first CSV of each
/// register none of whose CSVs is: the ABI deductions work on whole registers,
/// and a register is as wide in a prototype as the CSVs of it in use, so a
/// double in `xmm0` stays a `generic64_t` rather than all of `zmm0`. A register
/// the deductions add is not read, and its first CSV is enough to hold its
/// place.
CSVSet DetectABI::csvsOf(const abi::Definition::RegisterSet &Registers,
                         const CSVSet &Used) const {
  CSVSet Result;
  for (const auto &Register : Registers) {
    llvm::GlobalVariable *First = nullptr;
    bool Any = false;
    for (const model::Register::CSV &RegisterCSV :
         model::Register::getCSVs(Register)) {
      llvm::GlobalVariable *CSV = M.getGlobalVariable(RegisterCSV.Name, true);
      if (CSV == nullptr)
        continue;
      if (First == nullptr)
        First = CSV;
      if (Used.contains(CSV)) {
        Result.insert(CSV);
        Any = true;
      }
    }
    if (not Any and First != nullptr)
      Result.insert(First);
  }

  return Result;
}

CSVSet DetectABI::deducedArguments(const CSVSet &Registers) const {
  if (ABIEnforcement == NoABIEnforcement)
    return Registers;

  auto ABI = abi::Definition::get(Binary->DefaultABI());
  auto Set = registersOf(Registers);
  if (ABIEnforcement == FullABIEnforcement)
    return csvsOf(ABI.enforceArgumentRegisterState(std::move(Set)), Registers);

  if (auto R = ABI.tryDeducingArgumentRegisterState(std::move(Set)))
    return csvsOf(*R, Registers);

  return Registers;
}

CSVSet DetectABI::deducedReturnValues(const CSVSet &Registers) const {
  if (ABIEnforcement == NoABIEnforcement)
    return Registers;

  auto ABI = abi::Definition::get(Binary->DefaultABI());
  auto Set = registersOf(Registers);
  if (ABIEnforcement == FullABIEnforcement)
    return csvsOf(ABI.enforceReturnValueRegisterState(std::move(Set)),
                  Registers);

  if (auto R = ABI.tryDeducingReturnValueRegisterState(std::move(Set)))
    return csvsOf(*R, Registers);

  return Registers;
}

std::map<MetaAddress, CSVSet>
DetectABI::surplusReturnRegisters(const std::map<MetaAddress, CSVSet> &Returned)
  const {
  std::map<MetaAddress, CSVSet> Result;
  if (Binary->DefaultABI() != model::ABI::Microsoft_x86_64)
    return Result;

  CSVSet General = csvsOf({ model::Register::rax_x86_64 });
  CSVSet Vector = csvsOf({ model::Register::zmm0_x86_64 });
  auto Intersects = [](const CSVSet &LHS, const CSVSet &RHS) {
    return llvm::any_of(LHS, [&](auto *CSV) { return RHS.contains(CSV); });
  };

  std::set<MetaAddress> Undecided;
  for (const auto &[Entry, CSVs] : Returned)
    if (Intersects(CSVs, General) and Intersects(CSVs, Vector))
      Undecided.insert(Entry);

  // A call after which only one of the two is read votes for it. After one in a
  // function that itself seems to return both, both are live only because it
  // returns them: it votes once it is known which one that function returns in.
  // So each round decides the callees of those the previous one decided.
  struct Call {
    MetaAddress Caller;
    bool ReadsGeneral;
    bool ReadsVector;
  };
  std::map<MetaAddress, std::vector<Call>> Calls;
  for (const model::Function &Caller : Binary->Functions()) {
    const auto &Results = Oracle.getLocalFunction(Caller.Entry()).ABIResults;
    for (const auto &[_, Site] : Results.CallSites)
      if (Undecided.contains(Site.CalleeAddress))
        Calls[Site.CalleeAddress]
          .push_back({ Caller.Entry(),
                       Intersects(Site.ReturnValuesRegisters, General),
                       Intersects(Site.ReturnValuesRegisters, Vector) });
  }

  bool Changed = true;
  while (Changed) {
    Changed = false;
    std::map<MetaAddress, CSVSet> Round;
    for (const MetaAddress &Entry : Undecided) {
      int64_t Balance = 0;
      for (const Call &Site : Calls[Entry]) {
        bool ReadsGeneral = Site.ReadsGeneral;
        bool ReadsVector = Site.ReadsVector;
        if (ReadsGeneral and ReadsVector) {
          auto It = Result.find(Site.Caller);
          if (It == Result.end())
            continue;
          ReadsGeneral = not Intersects(It->second, General);
          ReadsVector = not ReadsGeneral;
        }
        Balance += int64_t(ReadsGeneral) - int64_t(ReadsVector);
      }

      if (Balance != 0)
        Round[Entry] = Balance > 0 ? Vector : General;
    }

    for (auto &[Entry, Surplus] : Round) {
      revng_log(Log,
                Entry.toString() << " returns in "
                                 << (Intersects(Surplus, Vector) ? "rax" :
                                                                   "xmm0")
                                 << " only");
      Undecided.erase(Entry);
      Result[Entry] = std::move(Surplus);
      Changed = true;
    }
  }

  return Result;
}

// TODO: drop this.
// Since function type conversion is capable of handling the holes
// internally, there's not much reason to push such invasive changes
// this early in the pipeline.
void DetectABI::applyABIDeductions() {
  if (ABIEnforcement == NoABIEnforcement)
    return;

  auto ABI = abi::Definition::get(Binary->DefaultABI());

  // A vector register a function writes and does not read again before
  // returning is a return value only if a caller may read it: a copy through a
  // vector register leaves it so in most functions. A caller the binary shows
  // reads it after its call; callers it does not show may read what any call
  // through a pointer reads after the call.
  abi::Definition::RegisterSet VectorReturnValues;
  for (auto Register : ABI.FloatReturnValueRegisters())
    VectorReturnValues.insert(Register);
  CSVSet VectorCSVs = csvsOf(VectorReturnValues);
  abi::Definition::RegisterSet GeneralReturnValues;
  for (auto Register : ABI.GeneralPurposeReturnValueRegisters())
    GeneralReturnValues.insert(Register);
  CSVSet ReadAfterUnknownCalls;
  for (const model::Function &Function : Binary->Functions()) {
    auto &Summary = Oracle.getLocalFunction(Function.Entry());
    std::set<BasicBlockID> Known;
    for (const efa::BasicBlock &Block : Summary.CFG)
      for (const auto &Edge : Block.Successors())
        if (auto *Call = dyn_cast<efa::CallEdge>(Edge.get()))
          if (Call->Destination().isValid()
              or not Call->DynamicFunction().empty())
            Known.insert(Block.ID());
    for (const auto &[BlockID, CallSite] : Summary.ABIResults.CallSites)
      if (not CallSite.CalleeAddress.isValid() and not Known.contains(BlockID))
        for (auto *CSV : CallSite.ReturnValuesRegisters)
          ReadAfterUnknownCalls.insert(CSV);
  }

  CSVSet GeneralCSVs = csvsOf(GeneralReturnValues);
  std::map<MetaAddress, CSVSet> AllReturned;
  for (const model::Function &Function : Binary->Functions()) {
    auto &Summary = Oracle.getLocalFunction(Function.Entry());
    bool HasUnknownCallers = UnknownCallers.contains(Function.Entry());
    const CSVSet &Read = Summary.ABIResults.ReadReturnValuesRegisters;
    CSVSet &Returned = AllReturned[Function.Entry()];
    for (auto *CSV : Summary.ABIResults.ReturnValuesRegisters)
      if (not VectorCSVs.contains(CSV) or Read.contains(CSV)
          or (HasUnknownCallers and ReadAfterUnknownCalls.contains(CSV)))
        Returned.insert(CSV);

    // A function with callers the binary does not show returns the general
    // purpose register it leaves written, but where the callers it shows read
    // its result from a vector register and none reads a general purpose one,
    // what it left there, such as the address of its tail call, is no result
    auto IsRead = [&Read](auto *CSV) { return Read.contains(CSV); };
    if (HasUnknownCallers and llvm::any_of(VectorCSVs, IsRead)
        and llvm::none_of(GeneralCSVs, IsRead))
      for (auto *CSV : GeneralCSVs)
        Returned.erase(CSV);
  }

  for (const auto &[Entry, Surplus] : surplusReturnRegisters(AllReturned))
    for (auto *CSV : Surplus)
      AllReturned.at(Entry).erase(CSV);

  for (const model::Function &Function : Binary->Functions()) {
    LogFocus Focus(Function.Entry());
    auto &Summary = Oracle.getLocalFunction(Function.Entry());
    const CSVSet &Returned = AllReturned.at(Function.Entry());

    auto Arguments = registersOf(Summary.ABIResults.ArgumentsRegisters);
    auto RValues = registersOf(Returned);

    if (ABIEnforcement == FullABIEnforcement) {
      Arguments = ABI.enforceArgumentRegisterState(std::move(Arguments));
      RValues = ABI.enforceReturnValueRegisterState(std::move(RValues));
    } else {
      if (auto R = ABI.tryDeducingArgumentRegisterState(std::move(Arguments)))
        Arguments = *R;
      else
        continue; // Register deduction failed.

      if (auto R = ABI.tryDeducingReturnValueRegisterState(std::move(RValues)))
        RValues = *R;
      else
        continue; // Register deduction failed.
    }

    efa::CSVSet ResultingArguments = csvsOf(Arguments,
                                            Summary.ABIResults
                                              .ArgumentsRegisters);
    efa::CSVSet ResultingReturnValues = csvsOf(RValues, Returned);

    for (auto &Block : Summary.CFG) {
      for (auto &Edge : Block.Successors()) {
        if (efa::FunctionEdgeType::isCall(Edge->Type())
            && Edge->Type() != efa::FunctionEdgeType::FunctionCall) {
          revng_assert(Block.ID().isValid());
          auto &CSSummary = Summary.ABIResults.CallSites.at(Block.ID());
          CSSummary.ArgumentsRegisters = ResultingArguments;
          CSSummary.ReturnValuesRegisters = ResultingReturnValues;
        }
      }
    }
    Summary.ABIResults.ArgumentsRegisters = std::move(ResultingArguments);
    Summary.ABIResults.ReturnValuesRegisters = std::move(ResultingReturnValues);

    if (Log.isEnabled()) {
      Log << "Summary for " << Function.Name() << ":\n";
      Summary.dump(Log);
      Log << DoLog;
    }
  }
}

/// \return the dynamic function \p CFG calls if it is a single basic block
/// calling one, and an empty name otherwise
///
/// That is what a PLT stub looks like: it exists only to reach the dynamic
/// function, so inlining it lets its callers call that function directly.
static llvm::StringRef
stubbedDynamicFunction(const SortedVector<efa::BasicBlock> &CFG) {
  if (CFG.size() != 1)
    return {};

  for (const auto &Edge : CFG.begin()->Successors()) {
    const auto *Call = llvm::dyn_cast<efa::CallEdge>(Edge.get());
    if (Call != nullptr and not Call->DynamicFunction().empty())
      return Call->DynamicFunction();
  }

  return {};
}

void DetectABI::recordRegisters(const efa::CSVSet &CSVs, auto Inserter) {
  // For each register, find its highest used CSV and limit the potential size
  // of the register based on it.
  //
  // For example, if only one CSV of a `zmm0` register is used, we can actually
  // type it as `generic64_t` instead of `generic512_t`, which is a lot nicer
  // to work with!
  std::map<model::Register::Values, uint64_t> ConfirmedByteCounts;
  std::set<model::Register::Values> HasLowestCSV;
  for (auto *CSV : CSVs) {
    model::Register::Portion Portion(CSV->getName(), Binary->Architecture());
    if (Portion.Register == model::Register::Invalid)
      continue;

    uint64_t &Bytes = ConfirmedByteCounts[Portion.Register];
    Bytes = std::max(Bytes, Portion.StartOffset + Portion.Size);

    if (Portion.StartOffset == 0)
      HasLowestCSV.insert(Portion.Register);
  }

  for (auto [Register, ByteCount] : ConfirmedByteCounts) {
    revng_assert(model::Register::getSize(Register) >= ByteCount);

    if (not HasLowestCSV.contains(Register))
      continue;

    namespace PK = model::PrimitiveKind;
    auto Type = model::PrimitiveType::makeNextPowerOfTwo(PK::Generic,
                                                         ByteCount);
    revng_assert(model::Register::getSize(Register) >= *Type->size());

    Inserter.emplace(Register).Type() = std::move(Type);
  }
}

void DetectABI::finalizeModel() {
  using namespace model;

  // Fill up the model and build its prototype for each function
  std::set<model::Function *> Functions;
  for (model::Function &Function : Binary->Functions()) {
    // Ignore if we already have a prototype
    if (not Function.Prototype().isEmpty())
      continue;

    MetaAddress EntryPC = Function.Entry();
    revng_assert(EntryPC.isValid());
    auto &Summary = Oracle.getLocalFunction(EntryPC);

    // Replace function attributes
    Function.Attributes() = Summary.Attributes;

    llvm::StringRef Stubbed = stubbedDynamicFunction(Summary.CFG);
    if (not Stubbed.empty()) {
      Function.Attributes().insert(FunctionAttribute::AlwaysInline);

      // A stub takes and returns what the dynamic function it reaches does,
      // which the dynamic function's prototype, when there is one, tells
      // better than what this binary's callers happen to read
      const auto &Dynamic = Binary->ImportedDynamicFunctions()
                              .at(Stubbed.str());
      if (not Dynamic.Prototype().isEmpty()) {
        Function.Prototype() = Dynamic.Prototype().copy();
        Functions.insert(&Function);
        continue;
      }
    }

    auto &&[Prototype, NewType] = Binary->makeRawFunctionDefinition();
    Prototype.Architecture() = getCodeArchitecture(EntryPC);

    // Record arguments and return values
    recordRegisters(Summary.ABIResults.ArgumentsRegisters,
                    Prototype.Arguments().batch_insert());
    recordRegisters(Summary.ABIResults.ReturnValuesRegisters,
                    Prototype.ReturnValues().batch_insert());

    // Preserved registers. A function's callers rely only on what the ABI
    // says a callee preserves, except a function with no arguments and no
    // return values that preserves more, such as the stack probe: it keeps its
    // raw prototype. Every other prototype lists the ABI's, as a call site's
    // does, so the two stay the same type.
    auto PreservedRegisters = computePreservedRegisters(Summary
                                                          .ClobberedRegisters);
    if (not Prototype.Arguments().empty()
        or not Prototype.ReturnValues().empty()) {
      const auto &Default = Oracle.getDefault().ClobberedRegisters;
      auto ABIPreserved = computePreservedRegisters(Default);
      TrackingSortedVector<model::Register::Values> Kept;
      auto Inserter = Kept.batch_insert();
      for (model::Register::Values Register : PreservedRegisters)
        if (ABIPreserved.contains(Register))
          Inserter.insert(Register);
      Inserter.commit();
      PreservedRegisters = std::move(Kept);
    }
    Prototype.PreservedRegisters() = std::move(PreservedRegisters);

    // Final stack offset
    Prototype.FinalStackOffset() = Summary.ElectedFSO.value_or(0);

    Function.Prototype() = std::move(NewType);
    Functions.insert(&Function);
  }

  // Build prototype for indirect function calls
  for (auto &Function : Functions) {
    auto &Summary = Oracle.getLocalFunction(Function->Entry());
    for (auto &Block : Summary.CFG) {

      // TODO: we do not detect prototypes for inlined call sites
      if (Block.ID().isInlined())
        continue;
      MetaAddress BlockAddress = Block.ID().notInlinedAddress();

      for (auto &Edge : Block.Successors()) {
        if (auto *CE = llvm::dyn_cast<efa::CallEdge>(Edge.get())) {
          auto &CallSitePrototypes = Function->CallSitePrototypes();
          bool IsDirect = CE->Destination().isValid();
          bool IsDynamic = not CE->DynamicFunction().empty();
          bool HasInfoOnEdge = CallSitePrototypes.contains(BlockAddress);
          // A call to a variadic function passes the variable arguments its
          // caller sets
          if (IsDirect and not HasInfoOnEdge) {
            const auto &Callee = Binary->Functions().at(CE->Destination()
                                                          .start());
            const auto &CalleeResults = Oracle
                                          .getLocalFunction(Callee.Entry())
                                          .ABIResults;
            if (not CalleeResults.VariadicRegisters.empty()) {
              auto Prototype = buildPrototypeForVariadicCall(Summary,
                                                             Block,
                                                             Callee);
              if (not Prototype.isEmpty())
                Function->CallSitePrototypes().emplace(BlockAddress,
                                                       std::move(Prototype),
                                                       CE->IsTailCall());
            }
          }
          if (not IsDynamic and not IsDirect and not HasInfoOnEdge) {
            // It's an indirect call for which we have now call site information
            auto It = SlotCallees.find({ Function->Entry(), Block.ID() });
            auto *Targets = It == SlotCallees.end() ? nullptr : &It->second;

            // A call through a slot that can only hold one function calls it
            // with its prototype: one built for the call site would differ
            // from it at least in the registers the callee preserves, and the
            // call, once direct, would cast the callee to it
            model::UpcastableType Prototype;
            if (Targets != nullptr and Targets->size() == 1) {
              const auto *Callee = Binary->Functions().tryGet(*Targets->begin());
              if (Callee != nullptr and not Callee->Prototype().isEmpty())
                Prototype = Callee->Prototype().copy();
            }
            if (Prototype.isEmpty())
              Prototype = buildPrototypeForIndirectCall(Summary,
                                                        Block,
                                                        Targets);

            // This analysis does not have the power to detect whether an
            // indirect call site is a tail call, noreturn or inline
            bool IsTailCall = false;

            // Register new prototype
            Function->CallSitePrototypes().emplace(BlockAddress,
                                                   std::move(Prototype),
                                                   IsTailCall);
          }
        }
      }
    }
  }

  for (auto &Function : Functions) {
    auto &Summary = Oracle.getLocalFunction(Function->Entry());
    efa::ControlFlowGraph FM(Function->Entry(), "", Summary.CFG);
    // A callee found not to return after the CFG was collected, such as one
    // called through a slot, leaves the code after the call unreachable, an
    // exception landing pad for instance
    FM.removeUnreachableBlocks(*Binary);
    Summary.CFG = FM.Blocks();
    FM.verify(*Binary, true);
  }

  revng_check(Binary->verify(true));
}

void DetectABI::propagatePrototypes() {
  Task T(Binary->Functions().size(), "Propagate prototypes");
  bool AnyRenamed = false;
  for (model::Function &Function : Binary->Functions()) {
    T.advance(Function.Entry().toString());
    AnyRenamed |= propagatePrototypesInFunction(Function);
  }

  if (AnyRenamed)
    model::deduplicateCollidingNames(Binary);
}

/// Check if any of the CSVs holding \p Portions is in \p WrittenRegisters
static bool isAnyWritten(llvm::Module &M,
                         const CSVSet &WrittenRegisters,
                         llvm::ArrayRef<model::Register::Portion> Portions) {
  for (const model::Register::Portion &Portion : Portions) {
    uint64_t PortionEnd = Portion.StartOffset + Portion.Size;
    for (const model::Register::CSV &CSV :
         model::Register::getCSVs(Portion.Register)) {
      // Ignore the CSVs outside of the portion
      if (CSV.StartOffset >= PortionEnd
          or CSV.StartOffset + CSV.Size <= Portion.StartOffset)
        continue;

      auto *Variable = M.getGlobalVariable(CSV.Name, true);
      if (Variable != nullptr and WrittenRegisters.contains(Variable))
        return true;
    }
  }

  return false;
}

// TODO: is this still necessary after the new EFA?
bool DetectABI::propagatePrototypesInFunction(model::Function &Function) {
  const MetaAddress &Entry = Function.Entry();

  revng_log(Log, "Trying to propagate prototypes for " << Entry.toString());
  LoggerIndent Indent(Log);

  FunctionSummary &Summary = Oracle.getLocalFunction(Entry);
  RUAResults &ABI = Summary.ABIResults;
  SortedVector<efa::BasicBlock> &CFG = Summary.CFG;
  CSVSet &WrittenRegisters = Summary.WrittenRegisters;

  bool IsSingleNode = CFG.size() == 1;

  revng_log(Log, "IsSingleNode: " << IsSingleNode);

  if (not IsSingleNode)
    return false;

  efa::BasicBlock &Block = *CFG.begin();
  bool HasSingleSuccessor = Block.Successors().size() == 1;
  revng_log(Log, "HasSingleSuccessor: " << HasSingleSuccessor);

  if (not HasSingleSuccessor)
    return false;

  auto &Successor = *Block.Successors().begin();
  const auto *Call = dyn_cast<efa::CallEdge>(Successor.get());
  bool SuccessorIsCall = Call != nullptr;
  revng_log(Log, "SuccessorIsCall: " << SuccessorIsCall);

  bool Renamed = false;

  // Select new prototype for wrapper function
  if (SuccessorIsCall) {
    auto Prototype = getPrototype(*Binary, Entry, Block, *Call);

    using abi::FunctionType::Layout;
    // Get layout of wrapped function
    Layout CalleeLayout = Layout::make(*Prototype);

    // Verify that wrapper function:
    //  - don't write stack pointer
    //  - don't write to callee arguments
    //  - every store instruction writes to registers (not memory)
    llvm::BasicBlock *BB = Root.getBlockAt(Block.ID().start());

    GlobalVariable *StackPointer = Globals.spReg();

    // Check if wrapper writes to Stack Pointer
    const bool WritesSP = WrittenRegisters.contains(StackPointer);

    using std::ranges::count_if;
    const auto &Arguments = CalleeLayout.argumentRegisters();
    bool WritesCalleeArgs = isAnyWritten(M, WrittenRegisters, Arguments);
    const auto &ReturnValues = CalleeLayout.returnValueRegisters();
    bool WritesCalleeReturnValues = isAnyWritten(M,
                                                 WrittenRegisters,
                                                 ReturnValues);

    bool WritesToMemory = count_if(*BB, isWritingToMemory) > 0;
    bool WritesOnlyRegisters = WritesToMemory == 0;

    revng_log(Log, "WritesSP: " << WritesSP);
    revng_log(Log, "WritesCalleeArgs: " << WritesCalleeArgs);
    revng_log(Log, "WritesOnlyRegisters: " << WritesOnlyRegisters);

    // When above conditions are met, overwrite wrappers prototype with
    // wrapped function prototype (`CABIFunctionDefinition` or
    // `RawFunctionDefinition`)
    if (not WritesSP and not WritesCalleeArgs and not WritesCalleeReturnValues
        and WritesOnlyRegisters) {

      if (Log.isEnabled()) {
        Log << "Overwriting " << Entry.toString() << " prototype ";
        if (!Function.Prototype().isEmpty())
          Log << "(" << toString(Function.Prototype()) << ") ";
        Log << "with wrapped function's prototype: "
            << toString(model::copyTypeDefinition(*Prototype)) << DoLog;
      }

      Function.Prototype() = Binary->makeType(Prototype->key());

      if (Function.Name().empty()) {
        if (not Call->DynamicFunction().empty()) {
          Function.Name() = Call->DynamicFunction();
          Renamed = true;

        } else if (Call->Destination().isValid()) {
          const model::Function &Callee = Binary->Functions()
                                            .at(Call->Destination()
                                                  .notInlinedAddress());
          if (not Callee.Name().empty()) {
            Function.Name() = Callee.Name();
            Renamed = true;
          }
        }
      }
    }
  }

  return Renamed;
}

CSVSet DetectABI::findVariadicRegisters(llvm::Function &F) {
  using namespace llvm;
  auto Architecture = Binary->Architecture();
  const auto &ABI = abi::Definition::get(Binary->DefaultABI());

  if (Binary->DefaultABI() == model::ABI::Microsoft_x86_64) {
    // Under Microsoft x64, a variadic function with k fixed arguments
    // (1 <= k <= 3) spills the trailing general-purpose argument registers
    // (indices k..3) into their home-space slots [sp0 + 8*(i+1)] without
    // reading them directly, and computes an escaping va_list pointer at
    // sp0 + 8*(k+1).
    auto GPRegs = ABI.GeneralPurposeArgumentRegisters();
    if (GPRegs.size() < 4)
      return {};

    GlobalVariable *SP = Globals.spReg();
    if (SP == nullptr)
      return {};

    std::array<GlobalVariable *, 4> ArgCSVs{};
    std::map<GlobalVariable *, unsigned> CSVToIndex;
    for (unsigned I = 0; I < 4; ++I) {
      CSVSet Set = csvsOf({ GPRegs[I] });
      if (Set.size() != 1)
        return {};
      ArgCSVs[I] = const_cast<GlobalVariable *>(*Set.begin());
      CSVToIndex[ArgCSVs[I]] = I;
    }

    struct BlockState {
      int64_t SP = 0;
      uint8_t OverwrittenMask = 0;
    };
    DenseMap<llvm::BasicBlock *, BlockState> BlockStates;
    SmallVector<llvm::BasicBlock *, 16> Worklist;
    llvm::BasicBlock *Entry = &F.getEntryBlock();
    BlockStates[Entry] = { 0, 0 };
    Worklist.push_back(Entry);

    std::array<bool, 4> SpilledToHome{ false, false, false, false };
    std::array<bool, 4> UsedDirectly{ false, false, false, false };
    std::set<int64_t> EscapedHomeOffsets;

    while (not Worklist.empty()) {
      llvm::BasicBlock *BB = Worklist.pop_back_val();
      BlockState State = BlockStates[BB];
      std::optional<int64_t> CurrentSP = State.SP;
      uint8_t OverwrittenMask = State.OverwrittenMask;
      DenseMap<const Value *, int64_t> SPOffsets;
      SmallVector<std::pair<LoadInst *, unsigned>, 8> InitialArgLoads;
      bool HitCall = false;

      for (Instruction &I : *BB) {
        if (getCallTo(&I, Analyzer.preCallHook()) != nullptr) {
          HitCall = true;
          break;
        }
        if (auto *Load = dyn_cast<LoadInst>(&I)) {
          Value *Ptr = Load->getPointerOperand();
          if (Ptr == SP) {
            if (CurrentSP)
              SPOffsets[Load] = *CurrentSP;
          } else if (auto *GV = dyn_cast<GlobalVariable>(Ptr)) {
            if (auto It = CSVToIndex.find(GV);
                It != CSVToIndex.end()
                and (OverwrittenMask & (1u << It->second)) == 0) {
              InitialArgLoads.emplace_back(Load, It->second);
            }
          }
        } else if (auto *BinOp = dyn_cast<BinaryOperator>(&I)) {
          auto Opcode = BinOp->getOpcode();
          if (Opcode == Instruction::Add or Opcode == Instruction::Sub) {
            Value *LHS = BinOp->getOperand(0);
            Value *RHS = BinOp->getOperand(1);
            if (auto *C = dyn_cast<ConstantInt>(RHS);
                C != nullptr and SPOffsets.count(LHS)) {
              int64_t Delta = C->getSExtValue();
              SPOffsets[BinOp] = SPOffsets[LHS]
                                 + (Opcode == Instruction::Add ? Delta : -Delta);
            } else if (Opcode == Instruction::Add) {
              if (auto *C = dyn_cast<ConstantInt>(LHS);
                  C != nullptr and SPOffsets.count(RHS)) {
                SPOffsets[BinOp] = SPOffsets[RHS] + C->getSExtValue();
              }
            }
          }
        } else if (auto *Store = dyn_cast<StoreInst>(&I)) {
          Value *Val = Store->getValueOperand();
          Value *Ptr = Store->getPointerOperand();
          if (auto ItOff = SPOffsets.find(Val); ItOff != SPOffsets.end()) {
            int64_t Off = ItOff->second;
            if (Ptr == SP) {
              CurrentSP = Off;
            } else if (Off == 16 or Off == 24 or Off == 32) {
              EscapedHomeOffsets.insert(Off);
            }
          } else if (Ptr == SP) {
            CurrentSP = std::nullopt;
          }
          if (auto *GV = dyn_cast<GlobalVariable>(Ptr))
            if (auto It = CSVToIndex.find(GV); It != CSVToIndex.end())
              OverwrittenMask |= static_cast<uint8_t>(1u << It->second);
        }
      }

      for (auto [Load, Idx] : InitialArgLoads) {
        int64_t HomeOff = 8 * static_cast<int64_t>(Idx + 1);
        for (User *U : Load->users()) {
          auto *Store = dyn_cast<StoreInst>(U);
          if (Store != nullptr and Store->getValueOperand() == Load) {
            Value *StorePtr = skipCasts(Store->getPointerOperand());
            if (auto *I2P = dyn_cast<IntToPtrInst>(StorePtr))
              StorePtr = I2P->getOperand(0);
            if (auto ItOff = SPOffsets.find(StorePtr);
                ItOff != SPOffsets.end() and ItOff->second == HomeOff) {
              SpilledToHome[Idx] = true;
              continue;
            }
          }
          UsedDirectly[Idx] = true;
        }
      }

      if (not HitCall and CurrentSP) {
        for (llvm::BasicBlock *Succ : llvm::successors(BB)) {
          auto [It, Inserted] = BlockStates.try_emplace(Succ,
                                                        BlockState{
                                                          *CurrentSP,
                                                          OverwrittenMask });
          if (Inserted) {
            Worklist.push_back(Succ);
          } else if (It->second.SP == *CurrentSP) {
            uint8_t Merged = It->second.OverwrittenMask & OverwrittenMask;
            if (Merged != It->second.OverwrittenMask) {
              It->second.OverwrittenMask = Merged;
              Worklist.push_back(Succ);
            }
          }
        }
      }
    }

    for (unsigned K = 1; K < 4; ++K) {
      int64_t VaStartOff = 8 * static_cast<int64_t>(K + 1);
      if (not EscapedHomeOffsets.contains(VaStartOff))
        continue;
      bool AllVariadicSpilledOnly = true;
      for (unsigned I = K; I < 4; ++I) {
        if (not SpilledToHome[I] or UsedDirectly[I]) {
          AllVariadicSpilledOnly = false;
          break;
        }
      }
      if (AllVariadicSpilledOnly) {
        CSVSet Result;
        for (unsigned I = K; I < 4; ++I)
          Result.insert(ArgCSVs[I]);
        return Result;
      }
    }
    return {};
  }

  std::set<model::Register::Values> Arguments;
  for (auto Register : ABI.GeneralPurposeArgumentRegisters())
    Arguments.insert(Register);
  std::set<model::Register::Values> Vector;
  for (auto Register : ABI.FloatArgumentRegisters())
    Vector.insert(Register);
  Arguments.insert(Vector.begin(), Vector.end());

  // Whether a load of an argument register's CSV that may read the value the
  // function received, one no store to the CSV precedes on some path from the
  // entry, is stored to memory. Its value can have other uses too: the
  // optimizer forwards it to the loads `va_arg` makes from the save area.
  auto IsStored = [](LoadInst *Load) {
    return llvm::any_of(Load->users(), [&](User *U) {
      auto *Store = dyn_cast<StoreInst>(U);
      return Store != nullptr and Store->getValueOperand() == Load
             and not isa<GlobalVariable>(Store->getPointerOperand());
    });
  };
  // Only a function loading every vector argument register can have a save
  // area, which leaves out almost every function cheaply
  CSVSet ArgumentCSVs = csvsOf(Arguments);
  std::set<model::Register::Values> LoadedVector;
  for (Instruction &I : instructions(F))
    if (auto *Load = dyn_cast<LoadInst>(&I))
      if (auto *CSV = dyn_cast<GlobalVariable>(Load->getPointerOperand());
          CSV != nullptr and ArgumentCSVs.contains(CSV)) {
        model::Register::Portion Portion(CSV->getName(), Architecture);
        if (Vector.contains(Portion.Register))
          LoadedVector.insert(Portion.Register);
      }
  if (LoadedVector != Vector)
    return {};

  std::map<GlobalVariable *, bool> SavedCSVs;
  for (auto *ConstCSV : ArgumentCSVs) {
    auto &CSV = *const_cast<GlobalVariable *>(ConstCSV);
    bool Saved = false;
    SmallPtrSet<llvm::BasicBlock *, 16> Visited;
    SmallVector<llvm::BasicBlock *, 16> Worklist{ &F.getEntryBlock() };
    while (not Worklist.empty() and not Saved) {
      llvm::BasicBlock *BB = Worklist.pop_back_val();
      if (not Visited.insert(BB).second)
        continue;
      bool Overwritten = false;
      for (Instruction &I : *BB) {
        if (auto *Store = dyn_cast<StoreInst>(&I);
            Store != nullptr and Store->getPointerOperand() == &CSV) {
          Overwritten = true;
          break;
        }
        if (auto *Load = dyn_cast<LoadInst>(&I);
            Load != nullptr and Load->getPointerOperand() == &CSV)
          Saved = Saved or IsStored(Load);
      }
      if (not Overwritten)
        for (llvm::BasicBlock *Successor : llvm::successors(BB))
          Worklist.push_back(Successor);
    }
    if (Saved)
      SavedCSVs[&CSV] = true;
  }

  // A function saving all the vector argument registers so has a register save
  // area; the general purpose ones it saves with them are in it too
  std::set<model::Register::Values> SavedVector;
  for (auto &[CSV, Saved] : SavedCSVs) {
    model::Register::Portion Portion(CSV->getName(), Architecture);
    if (Saved and Vector.contains(Portion.Register))
      SavedVector.insert(Portion.Register);
  }
  if (SavedVector != Vector)
    return {};

  CSVSet Result;
  for (auto &[CSV, Saved] : SavedCSVs)
    if (Saved)
      Result.insert(CSV);
  return Result;
}

model::UpcastableType
DetectABI::buildPrototypeForVariadicCall(const FunctionSummary &CallerSummary,
                                         const efa::BasicBlock &CallerBlock,
                                         const model::Function &Callee) {
  using namespace model;
  const auto *CalleePrototype = Callee.prototype();
  const auto *Raw = llvm::dyn_cast_or_null<RawFunctionDefinition>(CalleePrototype);
  if (Raw == nullptr)
    return {};

  const RUAResults &CalleeResults = Oracle.getLocalFunction(Callee.Entry())
                                      .ABIResults;
  auto It = CallerSummary.ABIResults.CallSites.find(CallerBlock.ID());
  if (It == CallerSummary.ABIResults.CallSites.end())
    return {};

  // The variable arguments are those the caller writes before the call and
  // does not read again, of the registers the callee saves
  CSVSet Variable;
  for (auto *CSV : It->second.ArgumentsRegisters)
    if (CalleeResults.VariadicRegisters.contains(CSV))
      Variable.insert(CSV);
  if (Variable.empty())
    return {};

  auto &&[Prototype, NewType] = Binary->makeRawFunctionDefinition();
  Prototype.Architecture() = Raw->Architecture();
  for (const auto &Argument : Raw->Arguments())
    Prototype.Arguments().insert(Argument);
  CSVSet Arguments = deducedArguments(Variable);
  for (auto *CSV : Variable)
    Arguments.insert(CSV);
  for (const auto &Argument : registersOf(Arguments))
    if (not Prototype.Arguments().contains(Argument))
      recordRegisters(csvsOf({ Argument }, Arguments),
                      Prototype.Arguments().batch_insert());
  for (const auto &ReturnValue : Raw->ReturnValues())
    Prototype.ReturnValues().insert(ReturnValue);
  Prototype.PreservedRegisters() = Raw->PreservedRegisters();
  Prototype.FinalStackOffset() = Raw->FinalStackOffset();
  return std::move(NewType);
}

model::UpcastableType
DetectABI::buildPrototypeForIndirectCall(const FunctionSummary &CallerSummary,
                                         const efa::BasicBlock &CallerBlock,
                                         const std::set<MetaAddress> *Targets) {
  using namespace model;

  // For a call through memory holding known functions, a register is as wide
  // as in their prototypes, which take and return what they use of it, so
  // that the call and the functions agree on its C type
  auto AsWideAsTargets = [&](CSVSet &CSVs, CSVSet RUAResults::*Member) {
    if (Targets == nullptr)
      return;
    auto Architecture = Binary->Architecture();
    std::set<Register::Values> Registers;
    for (auto *CSV : CSVs)
      Registers.insert(Register::Portion(CSV->getName(), Architecture)
                         .Register);
    for (const MetaAddress &Target : *Targets)
      for (auto *CSV : Oracle.getLocalFunction(Target).ABIResults.*Member)
        if (Registers.contains(Register::Portion(CSV->getName(), Architecture)
                                 .Register))
          CSVs.insert(CSV);
  };

  auto &&[Prototype, NewType] = Binary->makeRawFunctionDefinition();
  Prototype.Architecture() = getCodeArchitecture(CallerBlock.ID().start());

  bool Found = false;
  for (const auto &[PC, CallSites] : CallerSummary.ABIResults.CallSites) {
    if (PC != CallerBlock.ID())
      continue;

    revng_assert(!Found);
    Found = true;

    // Add the arguments the ABI implies, as for function prototypes: passing
    // a register argument implies passing those before it. Keep every
    // register the analysis observed.
    CSVSet Arguments = deducedArguments(CallSites.ArgumentsRegisters);
    for (auto *CSV : CallSites.ArgumentsRegisters)
      Arguments.insert(CSV);
    AsWideAsTargets(Arguments, &RUAResults::ArgumentsRegisters);
    recordRegisters(Arguments, Prototype.Arguments().batch_insert());

    // A tail call returns what the caller returns
    CSVSet ReturnValues = CallSites.ReturnValuesRegisters;
    for (const auto &Edge : CallerBlock.Successors())
      if (auto *Call = dyn_cast<efa::CallEdge>(Edge.get()))
        if (Call->IsTailCall())
          for (auto *CSV : CallerSummary.ABIResults.ReturnValuesRegisters)
            ReturnValues.insert(CSV);
    AsWideAsTargets(ReturnValues, &RUAResults::ReturnValuesRegisters);
    recordRegisters(ReturnValues, Prototype.ReturnValues().batch_insert());
  }
  // A call edge of the CFG that the register usage analysis met no call at
  // comes from bytes that overlap other instructions, decoded differently by
  // the two: code that should not have been translated
  if (not Found) {
    std::string Message = "No call site at " + CallerBlock.ID().toString();
    revng_abort(Message.c_str());
  }

  // Import FinalStackOffset and CalleeSavedRegisters from the default
  // prototype
  const FunctionSummary &DefaultSummary = Oracle.getDefault();
  const auto &Clobbered = DefaultSummary.ClobberedRegisters;
  Prototype.PreservedRegisters() = computePreservedRegisters(Clobbered);

  Prototype.FinalStackOffset() = DefaultSummary.ElectedFSO.value_or(0);

  return std::move(NewType);
}

static void combineCrossCallSites(auto &CallSite, auto &Callee) {
  // TODO: why not return values?
  for (auto *CSV : CallSite.ArgumentsRegisters) {
    Callee.ArgumentsRegisters.insert(CSV);
  }
}

CSVSet DetectABI::findWrittenRegisters(llvm::Function *F) {
  using namespace llvm;

  CSVSet WrittenRegisters;
  for (auto &BB : *F) {
    for (auto &I : BB) {
      if (auto *SI = dyn_cast<StoreInst>(&I)) {
        Value *Ptr = skipCasts(SI->getPointerOperand());
        if (auto *GV = dyn_cast<GlobalVariable>(Ptr))
          WrittenRegisters.insert(GV);
      }
    }
  }

  return WrittenRegisters;
}

CSVSet DetectABI::computePreservedCSVs(const CSVSet &ClobberedRegisters) const {
  using llvm::GlobalVariable;
  using std::set;
  CSVSet PreservedRegisters(Analyzer.abiCSVs().begin(),
                            Analyzer.abiCSVs().end());

  for (GlobalVariable *ClobberedRegister : ClobberedRegisters)
    PreservedRegisters.erase(ClobberedRegister);

  return PreservedRegisters;
}

TrackingSortedVector<model::Register::Values>
DetectABI::computePreservedRegisters(const CSVSet &ClobberedRegisters) const {
  using namespace model;

  TrackingSortedVector<model::Register::Values> Result;
  CSVSet PreservedRegisters = computePreservedCSVs(ClobberedRegisters);

  // A register is preserved only if all the CSVs composing it are preserved,
  // so count how many of each register's CSVs survive.
  std::map<model::Register::Values, uint64_t> PreservedLaneCount;
  for (auto *CSV : PreservedRegisters) {
    auto RegisterID = model::Register::fromCSVName(CSV->getName(),
                                                   Binary->Architecture());
    if (RegisterID == Register::Invalid)
      continue;

    PreservedLaneCount[RegisterID] += 1;
  }

  auto PreservedRegistersInserter = Result.batch_insert();
  for (auto [RegisterID, Count] : PreservedLaneCount)
    if (Count == model::Register::getCSVCount(RegisterID))
      PreservedRegistersInserter.insert(RegisterID);

  return Result;
}

static Logger FunctionFromCalleesLog("functions-from-callees-collection");

static void collectFunctionsFromCallees(Module &M, model::Binary &Binary) {
  Function &Root = *M.getFunction("root");

  llvm::Task Task(2, "Collect functions from callees");
  Task.advance("Scan " + std::to_string(Root.size()) + " blocks of root");

  // Static symbols have already been registered during lifting phase. Now
  // register all the other candidate entry points.
  std::set<MetaAddress> Entries;
  for (llvm::BasicBlock &BB : Root) {
    if (getType(&BB) != BlockType::JumpTargetBlock)
      continue;

    MetaAddress Entry = getBasicBlockAddress(getJumpTargetBlock(&BB));
    if (Binary.Functions().contains(Entry))
      continue;

    uint32_t Reasons = JumpTargetReason::getReasons(&BB);
    bool IsCallee = hasReason(Reasons, JumpTargetReason::Callee);

    // A call into the middle of another function is junk that never runs,
    // such as one decoded from bytes that overlap real instructions
    if (hasReason(Reasons, JumpTargetReason::InsideFunction)) {
      revng_log(FunctionFromCalleesLog,
                "Not a function, inside another: " << BB.getName().str());
      continue;
    }

    if (IsCallee and Entries.insert(Entry).second) {
      revng_log(FunctionFromCalleesLog,
                "Found function from callee: " << BB.getName().str());
    }
  }

  // Create the functions in one batch. Inserting each one into the sorted
  // vector on its own would shift the functions after it every time, which is
  // quadratic in the number of functions.
  Task.advance("Create " + std::to_string(Entries.size()) + " functions");
  auto Inserter = Binary.Functions().batch_insert();
  for (const MetaAddress &Entry : Entries)
    Inserter.emplace(Entry);
}

static void suppressCalleeSaved(RUAResults &ABIResults,
                                const CSVSet &CalleeSavedRegs) {

  // Suppress from arguments
  for (const auto &Register : CalleeSavedRegs)
    ABIResults.ArgumentsRegisters.erase(Register);

  // Suppress from return values
  for (const auto &Register : CalleeSavedRegs)
    ABIResults.ReturnValuesRegisters.erase(Register);

  // Suppress from call-sites
  for (const auto &[K, _] : ABIResults.CallSites) {
    for (const auto &Register : CalleeSavedRegs) {
      ABIResults.CallSites[K].ArgumentsRegisters.erase(Register);
      ABIResults.CallSites[K].ReturnValuesRegisters.erase(Register);
    }
  }
}

template<typename T, typename F>
static auto zeroOrOne(const T &Range, const F &Predicate)
  -> decltype(&*Range.begin()) {
  decltype(&*Range.begin()) Result = nullptr;
  for (auto &E : Range) {
    if (Predicate(E)) {
      revng_assert(not Result);
      Result = &E;
    }
  }

  return Result;
}

/// A call whose target is no function, such as one into the middle of another
/// function, calls something unknown
static void forgetNonFunctionCallees(efa::RUAResults &Results,
                                     const model::Binary &Binary) {
  for (auto &[BlockID, CallSite] : Results.CallSites)
    if (CallSite.CalleeAddress.isValid()
        and not Binary.Functions().contains(CallSite.CalleeAddress))
      CallSite.CalleeAddress = MetaAddress::invalid();
}

Changes DetectABI::runAnalyses(MetaAddress EntryAddress,
                               OutlinedFunction &OutlinedFunction) {
  LogFocus Focus(EntryAddress);
  using namespace llvm;
  using llvm::BasicBlock;

  revng::IRBuilder Builder(M.getContext());
  RUAResults ABIResults;

  // Find registers that may be target of at least one store. This helps
  // refine the final results.
  auto WrittenRegisters = findWrittenRegisters(OutlinedFunction.Function.get());

  // Run ABI-independent data-flow analyses. The callers of this function read
  // the return values it keeps after ABI deduction and that some caller reads
  // after calling it.
  FunctionSummary &Summary = Oracle.getLocalFunction(EntryAddress);
  const RUAResults &Known = Summary.ABIResults;
  CSVSet ReadReturnValues;
  for (auto *CSV : deducedReturnValues(Known.ReturnValuesRegisters))
    if (Known.ReadReturnValuesRegisters.contains(CSV))
      ReadReturnValues.insert(CSV);

  bool HasUnknownCallers = UnknownCallers.contains(EntryAddress);
  CSVSet LeftUnreadWritten;
  ABIResults = analyzeRegisterUsage(OutlinedFunction.Function.get(),
                                    Binary->Architecture(),
                                    Analyzer.preCallHook(),
                                    Analyzer.postCallHook(),
                                    Analyzer.retHook(),
                                    ReadReturnValues,
                                    /*CalleeWritesReach=*/false,
                                    &LeftUnreadWritten);

  forgetNonFunctionCallees(ABIResults, *Binary);

  // We say that a register is callee-saved when, besides being preserved by
  // the callee, there is at least a write onto this register.
  auto CalleeSavedRegs = computePreservedCSVs(Summary.ClobberedRegisters);
  auto ActualCalleeSavedRegs = llvm::set_intersection(CalleeSavedRegs,
                                                      WrittenRegisters);

  // Refine ABI analyses results by suppressing callee-saved and stack
  // pointer registers.
  suppressCalleeSaved(ABIResults, ActualCalleeSavedRegs);

  // The stores of a variadic function's register save area read no argument:
  // the variable arguments are each call's
  ABIResults.VariadicRegisters = findVariadicRegisters(*OutlinedFunction
                                                          .Function);
  for (auto *CSV : ABIResults.VariadicRegisters)
    ABIResults.ArgumentsRegisters.erase(CSV);

  // A call to an imported function has no callee address either, but the
  // imported function's prototype tells what it reads and returns: only calls
  // through pointers have unknown callees
  std::set<BasicBlockID> CallsImported;
  for (const efa::BasicBlock &Block : Summary.CFG)
    for (const auto &Edge : Block.Successors())
      if (auto *Call = dyn_cast<efa::CallEdge>(Edge.get()))
        if (not Call->DynamicFunction().empty())
          CallsImported.insert(Block.ID());
  // A call through writable memory that holds only known functions calls one
  // of them
  auto SlotTargets = [&](const BasicBlockID &BlockID)
    -> const std::set<MetaAddress> * {
    auto It = SlotCallees.find({ EntryAddress, BlockID });
    return It == SlotCallees.end() ? nullptr : &It->second;
  };
  auto IsUnknownCallee = [&](const BasicBlockID &BlockID,
                             const auto &CallSite) {
    return not CallSite.CalleeAddress.isValid()
           and not CallsImported.contains(BlockID)
           and SlotTargets(BlockID) == nullptr;
  };
  auto UnionOver = [&](const std::set<MetaAddress> &Targets, auto Member) {
    CSVSet Result;
    for (const MetaAddress &Target : Targets)
      for (auto *CSV : Oracle.getLocalFunction(Target).ABIResults.*Member)
        Result.insert(CSV);
    return Result;
  };

  // The general purpose argument registers this function passes on unchanged
  // to unknown callees, which may read them. Vector registers are left out: a
  // function that does not touch them passes all of them on unchanged to every
  // call, and they hold arguments only of floating point or vector type.
  abi::Definition::RegisterSet GeneralPurposeArguments;
  for (auto Register :
       abi::Definition::get(Binary->DefaultABI())
         .GeneralPurposeArgumentRegisters())
    GeneralPurposeArguments.insert(Register);
  CSVSet ArgumentCSVs = csvsOf(GeneralPurposeArguments);

  // A call to an unknown callee takes the registers written before it and not
  // read again, which is all that tells what it reads. For vector registers
  // that is no evidence: a copy through one leaves it so before most calls.
  abi::Definition::RegisterSet VectorArguments;
  for (auto Register : abi::Definition::get(Binary->DefaultABI())
                         .FloatArgumentRegisters())
    VectorArguments.insert(Register);
  CSVSet VectorCSVs = csvsOf(VectorArguments);
  for (auto &[BlockID, CallSite] : ABIResults.CallSites)
    if (IsUnknownCallee(BlockID, CallSite))
      for (auto *CSV : VectorCSVs)
        CallSite.ArgumentsRegisters.erase(CSV);

  // Nothing but the ABI tells what an unknown callee returns: a register read
  // after the call that the ABI does not return values in holds what it held
  // before the call, or nothing the callee gave it
  abi::Definition::RegisterSet ABIReturnRegisters;
  for (auto Register : abi::Definition::get(Binary->DefaultABI())
                         .GeneralPurposeReturnValueRegisters())
    ABIReturnRegisters.insert(Register);
  for (auto Register : abi::Definition::get(Binary->DefaultABI())
                         .FloatReturnValueRegisters())
    ABIReturnRegisters.insert(Register);
  CSVSet ABIReturnCSVs = csvsOf(ABIReturnRegisters);
  for (auto &[BlockID, CallSite] : ABIResults.CallSites)
    if (IsUnknownCallee(BlockID, CallSite))
      std::erase_if(CallSite.ReturnValuesRegisters, [&](auto *CSV) {
        return not ABIReturnCSVs.contains(CSV);
      });

  CSVSet PassedToUnknownCallees;
  for (auto &[BlockID, CallSite] : ABIResults.CallSites)
    if (IsUnknownCallee(BlockID, CallSite))
      for (auto *CSV : CallSite.IncomingRegisters)
        if (ArgumentCSVs.contains(CSV))
          PassedToUnknownCallees.insert(CSV);

  // A call through memory holding known functions passes them what one of
  // them consumes, vector registers included, and what this function passes
  // on unchanged counts as consumed here; it returns what one of them may
  // return
  for (auto &[BlockID, CallSite] : ABIResults.CallSites) {
    const std::set<MetaAddress> *Targets = SlotTargets(BlockID);
    if (Targets == nullptr)
      continue;
    CSVSet Consumed = UnionOver(*Targets, &RUAResults::ConsumedRegisters);
    CSVSet Produced = UnionOver(*Targets, &RUAResults::ProducedRegisters);
    std::erase_if(CallSite.ArgumentsRegisters, [&](auto *CSV) {
      return VectorCSVs.contains(CSV) and not Consumed.contains(CSV);
    });
    for (auto *CSV : CallSite.IncomingRegisters) {
      if (Consumed.contains(CSV)) {
        CallSite.ArgumentsRegisters.insert(CSV);
        PassedToUnknownCallees.insert(CSV);
      }
    }
    std::erase_if(CallSite.ReturnValuesRegisters, [&](auto *CSV) {
      return not Produced.contains(CSV);
    });
  }

  // What this function reads at its entry, and what it passes on unchanged to
  // unknown callees (including untouched general purpose argument registers
  // when an unknown call runs before any other call, such as an indirect
  // tail-call thunk).
  ABIResults.ConsumedRegisters = ABIResults.ArgumentsRegisters;
  for (auto *CSV : PassedToUnknownCallees)
    ABIResults.ConsumedRegisters.insert(CSV);
  for (auto &[BlockID, CallSite] : ABIResults.CallSites)
    if (IsUnknownCallee(BlockID, CallSite) and CallSite.NoPriorCall)
      for (auto *CSV : ArgumentCSVs)
        if (not ABIResults.TouchedRegisters.contains(CSV))
          ABIResults.ConsumedRegisters.insert(CSV);

  // What this function may return: what it writes and does not read again
  // before returning, what its local callees may return, what its imported
  // callees return, and, for an unknown callee, any general purpose return
  // value register
  std::map<BasicBlockID, StringRef> DynamicCallees;
  for (const efa::BasicBlock &Block : Summary.CFG)
    for (const auto &Edge : Block.Successors())
      if (auto *Call = dyn_cast<efa::CallEdge>(Edge.get()))
        if (not Call->DynamicFunction().empty())
          DynamicCallees[Block.ID()] = Call->DynamicFunction();
  abi::Definition::RegisterSet GeneralPurposeReturns;
  for (auto Register : abi::Definition::get(Binary->DefaultABI())
                         .GeneralPurposeReturnValueRegisters())
    GeneralPurposeReturns.insert(Register);
  ABIResults.ProducedRegisters = ABIResults.ReturnValuesRegisters;
  for (auto *CSV : ABIResults.LeftWrittenRegisters)
    if (not ActualCalleeSavedRegs.contains(CSV))
      ABIResults.ProducedRegisters.insert(CSV);
  for (auto &[BlockID, CallSite] : ABIResults.CallSites) {
    const CSVSet *CalleeReturns = nullptr;
    CSVSet Unknown;
    if (CallSite.CalleeAddress.isValid()) {
      // What a callee that never returns produces never reaches this function
      const auto &Callee = Oracle.getLocalFunction(CallSite.CalleeAddress);
      if (Callee.Attributes.contains(model::FunctionAttribute::NoReturn))
        continue;
      CalleeReturns = &Callee.ABIResults.ProducedRegisters;
    } else if (auto It = DynamicCallees.find(BlockID);
               It != DynamicCallees.end()) {
      CalleeReturns = &Oracle.getDynamicFunction(It->second)
                         .ABIResults.ReturnValuesRegisters;
    } else if (const std::set<MetaAddress> *Targets = SlotTargets(BlockID)) {
      Unknown = UnionOver(*Targets, &RUAResults::ProducedRegisters);
      CalleeReturns = &Unknown;
    } else {
      Unknown = csvsOf(GeneralPurposeReturns);
      CalleeReturns = &Unknown;
    }
    for (auto *CSV : *CalleeReturns)
      ABIResults.ProducedRegisters.insert(CSV);
  }

  // A function callers the binary does not show may read a result from
  // returns a value in the ABI's first return register when it writes that
  // register itself on the way to its return, even if a call since clobbers
  // it under the ABI: MSVC's stack cookie check runs between a virtual
  // method's write of eax and its return, and keeps eax. A second return
  // register, such as rdx, which Rust methods write as scratch, still needs
  // the evidence below.
  if (HasUnknownCallers) {
    const auto &ABI = abi::Definition::get(Binary->DefaultABI());
    auto GPRegisters = ABI.GeneralPurposeReturnValueRegisters();
    auto FloatRegisters = ABI.FloatReturnValueRegisters();

    // On Microsoft x64, every /GS stack-cookie function writes and reads rax
    // in its prologue. When a virtual method computes a float result in xmm0
    // (never read again) and then calls __security_check_cookie, prefer the
    // unread float return over a scratch rax write.
    bool TookFloatReturn = false;
    if (Binary->DefaultABI() == model::ABI::Microsoft_x86_64
        and not FloatRegisters.empty()) {
      bool HasUnreadGPReturn = false;
      if (not GPRegisters.empty()) {
        abi::Definition::RegisterSet FirstGP;
        FirstGP.insert(GPRegisters.front());
        for (auto *CSV : csvsOf(FirstGP))
          if ((ABIResults.ReturnValuesRegisters.contains(CSV)
               or LeftUnreadWritten.contains(CSV))
              and not ActualCalleeSavedRegs.contains(CSV))
            HasUnreadGPReturn = true;
      }
      if (not HasUnreadGPReturn) {
        abi::Definition::RegisterSet FirstFloat;
        FirstFloat.insert(FloatRegisters.front());
        for (auto *CSV : csvsOf(FirstFloat))
          if (LeftUnreadWritten.contains(CSV)
              and not ActualCalleeSavedRegs.contains(CSV)) {
            ABIResults.ReturnValuesRegisters.insert(CSV);
            TookFloatReturn = true;
          }
      }
    }

    if (not TookFloatReturn and not GPRegisters.empty()) {
      abi::Definition::RegisterSet First;
      First.insert(GPRegisters.front());
      for (auto *CSV : csvsOf(First))
        if (ABIResults.LeftWrittenRegisters.contains(CSV)
            and not ActualCalleeSavedRegs.contains(CSV))
          ABIResults.ReturnValuesRegisters.insert(CSV);
    }
  }

  // Callers the binary does not show, such as those calling through a vtable,
  // may read the general purpose registers the ABI returns values in, for
  // instance the result of a call this function returns without reading it. A
  // caller the binary shows adds them through its own call site. They are
  // looked for in a second run, where what callees return counts as written by
  // this function. A call to an unknown callee takes from it the return values
  // alive after the call; of what a known callee returns, this function returns
  // the values that reach its exit, so that no prototype grows down the call
  // graph. The second run provides return values only.
  if (HasUnknownCallers and not ABIResults.CallSites.empty()) {
    auto ABI = abi::Definition::get(Binary->DefaultABI());
    abi::Definition::RegisterSet Returned;
    for (auto Register : ABI.GeneralPurposeReturnValueRegisters())
      Returned.insert(Register);
    CSVSet ABIReturnValues = csvsOf(Returned);
    CSVSet Seed = ReadReturnValues;
    for (auto *CSV : ABIReturnValues)
      Seed.insert(CSV);
    RUAResults Seeded = analyzeRegisterUsage(OutlinedFunction.Function.get(),
                                             Binary->Architecture(),
                                             Analyzer.preCallHook(),
                                             Analyzer.postCallHook(),
                                             Analyzer.retHook(),
                                             Seed,
                                             /*CalleeWritesReach=*/true);
    forgetNonFunctionCallees(Seeded, *Binary);
    for (auto &[BlockID, CallSite] : Seeded.CallSites) {
      if (CallSite.CalleeAddress.isValid()) {
        const CSVSet &CalleeReturns = Oracle
                                        .getLocalFunction(CallSite
                                                            .CalleeAddress)
                                        .ABIResults.ReturnValuesRegisters;
        for (auto *CSV : Seeded.ReturnValuesRegisters)
          if (ABIReturnValues.contains(CSV) and CalleeReturns.contains(CSV)
              and not ActualCalleeSavedRegs.contains(CSV))
            ABIResults.ReturnValuesRegisters.insert(CSV);
        continue;
      }
      if (not IsUnknownCallee(BlockID, CallSite))
        continue;
      for (auto *CSV : CallSite.ReturnValuesRegisters) {
        if (not ABIReturnValues.contains(CSV)
            or ActualCalleeSavedRegs.contains(CSV))
          continue;
        ABIResults.CallSites[BlockID].ReturnValuesRegisters.insert(CSV);
        ABIResults.ReturnValuesRegisters.insert(CSV);
      }
    }
  }

  // A call whose callee is unknown passes on the arguments of this function
  // that still hold the value it received, which only holds before the first
  // call: nothing tells which of them the callee reads. Calls to known callees get their arguments from the callee.
  // Only registers the function reads count, among those the ABI allows as
  // arguments.
  CSVSet Arguments = Summary.ABIResults.ArgumentsRegisters;
  for (auto *CSV : ABIResults.ArgumentsRegisters)
    Arguments.insert(CSV);

  // Without its callers to tell which registers they pass, a register a call
  // to an unknown callee receives unchanged from this function's caller, as a
  // method called through a vtable receives the caller's arguments, is an
  // argument of this function too
  if (HasUnknownCallers) {
    for (auto *CSV : PassedToUnknownCallees)
      Arguments.insert(CSV);
    for (auto *CSV : deducedArguments(Arguments))
      ABIResults.ArgumentsRegisters.insert(CSV);
  }
  CSVSet ABIArguments = deducedArguments(Arguments);
  for (auto &[BlockID, CallSite] : ABIResults.CallSites)
    if (not CallSite.CalleeAddress.isValid()) {
      for (auto *CSV : CallSite.IncomingRegisters)
        if (Arguments.contains(CSV) and ABIArguments.contains(CSV))
          CallSite.ArgumentsRegisters.insert(CSV);
      if (CallSite.NoPriorCall)
        for (auto *CSV : Arguments)
          if (ABIArguments.contains(CSV)
              and not ABIResults.TouchedRegisters.contains(CSV))
            CallSite.ArgumentsRegisters.insert(CSV);
    }

  // Commit ABI analysis results to the oracle
  auto Old = Summary.ABIResults;
  Summary.ABIResults.combine(ABIResults);
  Summary.WrittenRegisters = WrittenRegisters;

  Changes Changes;
  Changes.Function = Old != Summary.ABIResults;

  for (auto &[BlockID, CallSite] : ABIResults.CallSites) {
    // TODO: why are we ignoring inlined call sites?
    if (BlockID.isInlined())
      continue;

    MetaAddress Callee = CallSite.CalleeAddress;

    // TODO: eventually we'll want to add arguments/return values to dynamic
    //       functions too
    FunctionSummary *Summary = nullptr;
    if (Callee.isValid()) {
      Summary = &Oracle.getLocalFunction(Callee);
      revng_assert(Summary != nullptr);
    } else {
      Summary = Oracle.getExactCallSite(EntryAddress, BlockID).first;
    }

    // TODO: are longjmps calls? Do we want to collect prototype for them?
    //       Right now, they are in the IR, but we do not register them as call
    //       sites in the Oracle.
    if (Summary != nullptr) {
      bool Changed = false;
      RUAResults &ToAdjust = Summary->ABIResults;

      // A register written before the call and not read afterwards is an
      // argument of a known callee only if the callee consumes it: a value
      // left in a register, as vector registers are left by copies, is not
      // an argument of every function called next
      // Note the order of the operands: `or` short circuits, so writing
      // `Changed or insert(...)` would stop inserting as soon as one register
      // turned out to be new, and which ones made it in would depend on the
      // order the set is iterated in.
      for (auto *CSV : CallSite.ArgumentsRegisters)
        if (not Callee.isValid() or ToAdjust.ConsumedRegisters.contains(CSV))
          Changed = ToAdjust.ArgumentsRegisters.insert(CSV).second or Changed;

      // A register read after the call is a return value of a known callee
      // only if the callee may return a value in it: a register the caller
      // returns, left written by an earlier instruction, is not a return
      // value of every function the caller calls last. That the caller reads
      // it is recorded either way: once the callee returns it, the call writes
      // it and the caller no longer shows it read after the call.
      for (auto *CSV : CallSite.ReturnValuesRegisters) {
        if (ToAdjust.ReadReturnValuesRegisters.insert(CSV).second)
          Changed = true;
        if (Callee.isValid() and not ToAdjust.ProducedRegisters.contains(CSV))
          continue;
        if (ToAdjust.ReturnValuesRegisters.insert(CSV).second)
          Changed = true;
      }

      if (Changed and Callee.isValid())
        Changes.Callees.insert(Callee);
    }

    // A call through memory holding known functions adjusts each of them as
    // a call to it would
    if (const std::set<MetaAddress> *Targets = SlotTargets(BlockID)) {
      for (const MetaAddress &Target : *Targets) {
        RUAResults &ToAdjust = Oracle.getLocalFunction(Target).ABIResults;
        bool Changed = false;
        for (auto *CSV : CallSite.ArgumentsRegisters)
          if (ToAdjust.ConsumedRegisters.contains(CSV))
            Changed |= ToAdjust.ArgumentsRegisters.insert(CSV).second;
        for (auto *CSV : CallSite.ReturnValuesRegisters) {
          Changed |= ToAdjust.ReadReturnValuesRegisters.insert(CSV).second;
          if (ToAdjust.ProducedRegisters.contains(CSV))
            Changed |= ToAdjust.ReturnValuesRegisters.insert(CSV).second;
        }
        if (Changed)
          Changes.Callees.insert(Target);
      }
    }
  }

  return Changes;
}

static void runDetectABI(Module &M,
                         RootFunction &Root,
                         const CSVGlobals &Globals,
                         ControlFlowGraphCache &FMC,
                         TupleTree<model::Binary> &Binary,
                         PreliminaryAnalysisCache &Analyses,
                         const std::set<MetaAddress> &DeclaredNoReturn) {
  using FSOracle = FunctionSummaryOracle;
  llvm::Task Task(2, "Prepare the ABI detection");
  Task.advance("Import prototypes");
  FSOracle Oracle = FSOracle::importFullPrototypes(M, Globals, *Binary);
  Task.advance("Create the CFG analyzer");
  CFGAnalyzer Analyzer(M, Root, Globals, Binary, Oracle);
  Analyzer.setDeclaredNoReturn(&DeclaredNoReturn);
  Task.complete();
  DetectABI ABIDetector(M,
                        Root,
                        Globals,
                        FMC,
                        Binary,
                        Oracle,
                        Analyzer,
                        Analyses);
  ABIDetector.run();
}

} // namespace efa

namespace revng::pypeline::analyses {

llvm::Error DetectABI::run(Model &Model,
                           const Request &Incoming,
                           llvm::StringRef Configuration,
                           LLVMRootContainer &ModuleContainer) {
  llvm::Module &Module = ModuleContainer.getModule();
  TupleTree<model::Binary> &TupleModel = Model.get();
  model::Binary &Binary = *TupleModel;

  RootFunction Root(Module);
  CSVGlobals Globals(Binary, Module);
  ControlFlowGraphCache FMC;

  // Link helper bodies once at the start of the analysis, to avoid relinking
  // for every `inline-helpers` call
  {
    llvm::legacy::PassManager PM;
    PM.add(new LinkHelpersToInlinePass());
    PM.run(Module);
  }

  // The second run repeats the preliminary analysis of every function the
  // first one analyzed, and can reuse the results whose inputs did not change
  efa::PreliminaryAnalysisCache Analyses;

  // The functions the model declares NoReturn before the first run writes its
  // results to it
  std::set<MetaAddress> DeclaredNoReturn;
  for (const model::Function &Function : Binary.Functions())
    if (Function.Attributes().contains(model::FunctionAttribute::NoReturn))
      DeclaredNoReturn.insert(Function.Entry());

  efa::collectFunctionsFromCallees(Module, Binary);
  efa::runDetectABI(Module,
                    Root,
                    Globals,
                    FMC,
                    TupleModel,
                    Analyses,
                    DeclaredNoReturn);
  {
    llvm::Task Task(1, "Collect functions from unused addresses");
    collectFunctionsFromUnusedAddresses(Module, Root, Binary, FMC);
  }
  efa::runDetectABI(Module,
                    Root,
                    Globals,
                    FMC,
                    TupleModel,
                    Analyses,
                    DeclaredNoReturn);

  return llvm::Error::success();
}

} // namespace revng::pypeline::analyses

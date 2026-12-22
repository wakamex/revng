//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/SetOperations.h"
#include "llvm/IR/BasicBlock.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/Instruction.h"
#include "llvm/IR/Instructions.h"
#include "llvm/Support/Casting.h"
#include "llvm/Support/raw_ostream.h"

#include "revng/ADT/ZipMapIterator.h"
#include "revng/EarlyFunctionAnalysis/AnalyzeRegisterUsage.h"
#include "revng/EarlyFunctionAnalysis/BasicBlock.h"
#include "revng/Model/Binary.h"
#include "revng/Model/FunctionTags.h"
#include "revng/Model/Register.h"
#include "revng/RegisterUsageAnalyses/IncomingValues.h"
#include "revng/RegisterUsageAnalyses/Liveness.h"
#include "revng/RegisterUsageAnalyses/ReachingDefinitions.h"
#include "revng/Support/Assert.h"
#include "revng/Support/BasicBlockID.h"
#include "revng/Support/Debug.h"
#include "revng/Support/IRHelpers.h"
#include "revng/Support/MetaAddress.h"

using namespace llvm;

static Logger Log("rua-analyses");

namespace efa {

template void RUAResults::dump<Logger>(Logger &, const char *) const;

struct CallSite {
  using Node = rua::Function::Node;

  Node *Block = nullptr;

  /// The node after the call, which starts by writing the return values of
  /// the callee
  Node *AfterCall = nullptr;

  MetaAddress Callee;

  /// Two calls to different functions sharing a call site's address come
  /// from bytes that overlap other instructions, code that should not have
  /// been translated
  void setCallee(MetaAddress Callee) {
    if (this->Callee.isValid() and this->Callee != Callee) {
      std::string Message = "Calls to " + this->Callee.toString() + " and "
                            + Callee.toString() + " share a call site";
      revng_abort(Message.c_str());
    }
    this->Callee = Callee;
  }
};

struct FunctionToAnalyze {
  using Node = rua::Function::Node;

  rua::Function Function;

  std::map<BasicBlockID, CallSite> CallSites;

  /// An artificial return node sinking all the return instructions
  Node *ReturnNode = nullptr;

  /// An artificial node guaranteed to be reachable from all nodes
  Node *SinkNode = nullptr;
};

static rua::Function::Node *findUnrechableNode(rua::Function::Node *Start) {
  df_iterator_default_set<rua::Function::Node *> Visited;
  for (auto &_ : llvm::inverse_depth_first_ext(Start, Visited))
    ;

  for (auto *Node : Start->getParent()->nodes()) {
    if (not Visited.contains(Node))
      return Node;
  }

  return nullptr;
}

/// \return whether \p V is used only by integer comparisons, possibly after
///         casts
static bool isOnlyCompared(Value *V, unsigned Depth = 2) {
  if (V->use_empty())
    return false;
  for (User *U : V->users()) {
    if (isa<ICmpInst>(U))
      continue;
    if (isa<CastInst>(U) and Depth > 0 and isOnlyCompared(U, Depth - 1))
      continue;
    return false;
  }
  return true;
}

/// \return whether \p Load is a read the ABI analysis adds before a call for
///         the arguments of the callee, whose only user is an opaque reader
static bool isVirtualRead(LoadInst *Load) {
  if (not Load->hasOneUse())
    return false;
  auto *Call = dyn_cast<CallInst>(*Load->user_begin());
  if (Call == nullptr)
    return false;
  Function *Callee = getCalledFunction(Call);
  return Callee != nullptr and FunctionTags::ReaderFunction.isTagOf(Callee);
}

static rua::OperationType::Values storeType(Value *V, bool CalleeWritesReach) {
  Function *Callee = nullptr;
  if (auto *Call = dyn_cast<CallInst>(V))
    Callee = getCalledFunction(Call);

  // For summaries of function calls, treat writes as clobber as well. If we
  // don't do this, ignored return values end up being arguments of downstream
  // call sites, which can create a domino effect.
  if (Callee != nullptr
      and (FunctionTags::ClobbererFunction.isTagOf(Callee)
           or (FunctionTags::WriterFunction.isTagOf(Callee)
               and not CalleeWritesReach))) {
    return rua::OperationType::Clobber;
  } else {
    return rua::OperationType::Write;
  }
}

static FunctionToAnalyze
fromLLVMFunction(llvm::Function &F,
                 model::Architecture::Values Architecture,
                 Function *PreCallSiteHook,
                 Function *PostCallSiteHook,
                 Function *RetHook,
                 bool CalleeWritesReach) {
  using namespace model;

  auto StackPointer = Architecture::getStackPointer(Architecture);

  SmallPtrSet<rua::Function::Node *, 16> Preserve;

  FunctionToAnalyze Result;
  rua::Function &Function = Result.Function;
  DenseMap<llvm::BasicBlock *, rua::BlockNode *> BlocksMap;

  Result.ReturnNode = Function.addNode();
  Result.ReturnNode->Label = "ReturnNode";
  Preserve.insert(Result.ReturnNode);

  Result.SinkNode = Function.addNode();
  Result.SinkNode->Label = "SinkNode";
  Result.ReturnNode->addSuccessor(Result.SinkNode);
  Preserve.insert(Result.SinkNode);

  std::map<BasicBlockID, llvm::BasicBlock *> AfterCallBlocks;

  // Collect register CSVs that have at least one non-clobber read or write in
  // the function. A clobber of a CSV the function never reads or writes cannot
  // kill any read or write here, and omitting clobber-only CSVs keeps
  // unknown-callee clobbers from adding untouched ABI registers to
  // `Function.csvs`.
  SmallPtrSet<const GlobalVariable *, 32> UsedCSVs;
  for (llvm::BasicBlock *BB : llvm::depth_first(&F)) {
    for (llvm::Instruction &I : *BB) {
      if (isIgnoredInRegisterUsage(I))
        continue;
      Value *Pointer = nullptr;
      if (auto *Load = dyn_cast<LoadInst>(&I)) {
        Pointer = Load->getPointerOperand();
      } else if (auto *Store = dyn_cast<StoreInst>(&I)) {
        if (storeType(Store->getValueOperand(), CalleeWritesReach)
            != rua::OperationType::Clobber)
          Pointer = Store->getPointerOperand();
      }
      if (auto *CSV = dyn_cast_or_null<GlobalVariable>(Pointer)) {
        auto Register = model::Register::fromCSVName(CSV->getName(),
                                                     Architecture);
        if (Register != model::Register::Invalid and Register != StackPointer)
          UsedCSVs.insert(CSV);
      }
    }
  }

  uint8_t RegistersCount = 0;

  // Translate the function
  // Note: we use depth_first to avoid unreachable code
  for (llvm::BasicBlock *BB : llvm::depth_first(&F)) {
    // Create the node for the basic block
    auto *NewNode = Function.addNode();
    NewNode->Label = BB->getName();
    BlocksMap[BB] = NewNode;

    auto &Operations = NewNode->Operations;
    auto CreateOperation = [&Function,
                            &Operations,
                            &Architecture,
                            StackPointer](rua::OperationType::Values Type,
                                          Value *Pointer) {
      auto *CSV = dyn_cast<GlobalVariable>(Pointer);
      if (CSV == nullptr)
        return;

      // Only track CSVs that compose a register, excluding the stack pointer.
      // We key the analysis on the CSV itself rather than on the register, so
      // that each CSV composing a register is tracked independently.
      auto Register = model::Register::fromCSVName(CSV->getName(),
                                                   Architecture);
      if (Register != model::Register::Invalid and Register != StackPointer)
        Operations.emplace_back(Type, Function.csvIndex(CSV));
    };

    // Check whether this block is an indirect (unknown-callee) call summary
    // block. Direct and dynamic call blocks keep all of their callee clobbers;
    // indirect call blocks only emit clobbers for CSVs the function actually
    // reads or writes so that unknown-callee ABI clobbers do not add untouched
    // registers to `Function.csvs`.
    bool IsIndirectCallBlock = false;
    if (auto *FirstCall = dyn_cast<CallInst>(&*BB->begin());
        FirstCall != nullptr and isCallTo(FirstCall, PreCallSiteHook)) {
      bool NoCallee = MetaAddress::fromValue(FirstCall->getArgOperand(1))
                        .isInvalid();
      bool NoSymbol = extractFromConstantStringPtr(FirstCall->getArgOperand(2))
                        .empty();
      IsIndirectCallBlock = NoCallee and NoSymbol;
    }

    // Translate the basic block
    for (llvm::Instruction &I : *BB) {
      // A sub-register write reads the register back only in order to keep the
      // bits it does not touch. `IgnorePreservedBitsPass` marks that read: it
      // is not something the program does with the register.
      if (isIgnoredInRegisterUsage(I))
        continue;

      auto Call = dyn_cast<CallInst>(&I);

      if (auto *Load = dyn_cast<LoadInst>(&I)) {
        // If reading a register, record it
        auto Type = rua::OperationType::Read;
        if (isVirtualRead(Load))
          Type = rua::OperationType::VirtualRead;
        else if (isOnlyCompared(Load))
          Type = rua::OperationType::Examine;
        CreateOperation(Type, Load->getPointerOperand());
      } else if (auto *Store = dyn_cast<StoreInst>(&I)) {
        // If writing a register, record it (for indirect call summary blocks,
        // skip clobbers of CSVs the function never reads or writes)
        auto Type = storeType(Store->getValueOperand(), CalleeWritesReach);
        if (IsIndirectCallBlock and Type == rua::OperationType::Clobber) {
          auto *CSV = dyn_cast<GlobalVariable>(Store->getPointerOperand());
          if (CSV == nullptr or not UsedCSVs.contains(CSV))
            continue;
        }
        CreateOperation(Type, Store->getPointerOperand());
      } else if (Call != nullptr
                 and (isCallTo(Call, PreCallSiteHook)
                      or isCallTo(Call, PostCallSiteHook)
                      or isCallTo(Call, RetHook))) {
        // Handle markers

        // Get the pc
        BasicBlockID PC = BasicBlockID::fromValue(Call->getArgOperand(0));
        revng_assert(PC.isValid());

        if (isCallTo(Call, PreCallSiteHook)) {
          // We found a call to pre_hook. This a llvm::BasicBlock starting with
          // pre_hook, ending with post_hook and containing register clobbering
          auto &CallSite = Result.CallSites[PC];

          // Ensure it's the first instruction in the basic block
          revng_assert(&*BB->begin() == &I);
          revng_assert(isCallTo(&*BB->getTerminator()->getPrevNode(),
                                PostCallSiteHook));

          // Record the current node as before a call
          CallSite.Block = NewNode;
          Preserve.insert(NewNode);

          // Record the callee
          CallSite.setCallee(MetaAddress::fromValue(Call->getArgOperand(1)));

        } else if (isCallTo(Call, PostCallSiteHook)) {
          // Perform some safety checks
          revng_assert(&*BB->getTerminator()->getPrevNode() == &I);
          revng_assert(Result.CallSites.contains(PC));
          revng_assert(Result.CallSites.at(PC).Block == NewNode);
          if (llvm::BasicBlock *Next = BB->getSingleSuccessor())
            AfterCallBlocks[PC] = Next;
        } else if (isCallTo(Call, RetHook)) {
          // This is a proper return, link to the exit node
          NewNode->addSuccessor(Result.ReturnNode);
        }
      }
    }
  }

  // Set the entry node
  rua::Function::Node *Entry = BlocksMap[&F.getEntryBlock()];
  Function.setEntryNode(Entry);
  // Note: we do not add to Preserve the entry block

  // Create edges
  for (auto &[LLVMBlock, Node] : BlocksMap) {
    for (llvm::BasicBlock *Successor : successors(LLVMBlock)) {
      revng_assert(BlocksMap.count(Successor) != 0);
      Node->addSuccessor(BlocksMap[Successor]);
    }
  }

  for (auto &[PC, Next] : AfterCallBlocks) {
    if (auto It = BlocksMap.find(Next); It != BlocksMap.end()) {
      Result.CallSites.at(PC).AfterCall = It->second;
      Preserve.insert(It->second);
    }
  }

  // Ensure every node reaches the sink
  using Node = rua::Function::Node;
  Node *MaybeUnrechableNode = findUnrechableNode(Result.SinkNode);
  while (MaybeUnrechableNode != nullptr) {
    Result.SinkNode->addPredecessor(MaybeUnrechableNode);
    MaybeUnrechableNode = findUnrechableNode(Result.SinkNode);
  }

  // Perform some semplifications on the IR
  Result.Function.simplify(Preserve);

  return Result;
}

/// \return the registers of \p Function alive after each node, given the
///         registers in \p AliveAtReturn alive at the return node
static auto computeLiveness(const FunctionToAnalyze &Function,
                            const CSVSet &AliveAtReturn,
                            bool CountVirtualReads = true) {
  rua::Liveness Liveness(Function.Function, CountVirtualReads);

  auto DefaultValue = Liveness.defaultValue();
  auto ReturnValue = DefaultValue;
  unsigned CSVCount = std::min<unsigned>(ReturnValue.size(),
                                         Function.Function.csvCount());
  for (unsigned Index = 0; Index < CSVCount; ++Index)
    if (AliveAtReturn.contains(Function.Function.csvByIndex(Index)))
      ReturnValue.set(Index);

  std::vector<const rua::BlockNode *> ExtremalLabels{ Function.ReturnNode };
  // Backward analysis: `getEntryNode(Inverse<...>)` is unreliable (returns
  // the forward entry), and seeding only from the return node would skip
  // no-return blocks (e.g., calls to non-returning functions). Use `All` to
  // seed RPOT from every node.
  mfp::MFPConfiguration<rua::Liveness> Configuration{
    .Instance = &Liveness,
    .Flow = &Function.Function,
    .Bottom = &DefaultValue,
    .ExtremalValue = &ReturnValue,
    .ExtremalLabels = &ExtremalLabels,
    .EntryLabels = mfp::All{}
  };

  using namespace mfp;
  using InverseGT = llvm::GraphTraits<llvm::Inverse<const rua::Function *>>;
  return getMaximalFixedPoint<rua::Liveness, InverseGT>(Configuration);
}

// Run the ABI analyses on the outlined function F. This function must have all
// the original function calls replaced with a basic block starting with a call
// to `precall_hook` followed by a summary of the side effects of the function
// followed by a call to `postcall_hook` and a basic block terminating
// instruction.
RUAResults analyzeRegisterUsage(Function *F,
                                model::Architecture::Values Architecture,
                                Function *PreCallSiteHook,
                                Function *PostCallSiteHook,
                                Function *RetHook,
                                const CSVSet &ReturnValues,
                                bool CalleeWritesReach,
                                CSVSet *LeftUnreadWritten) {
  RUAResults FinalResults;

  // TODO: can we avoid recreating this each time?
  revng_log(Log, "Building graph for " << F->getName());
  auto Function = fromLLVMFunction(*F,
                                   Architecture,
                                   PreCallSiteHook,
                                   PostCallSiteHook,
                                   RetHook,
                                   CalleeWritesReach);

  if (Log.isEnabled()) {
    Function.Function.dump(Log);
    Log << DoLog;
  }

  for (unsigned Index = 0; Index < Function.Function.csvCount(); ++Index)
    FinalResults.TouchedRegisters.insert(Function.Function.csvByIndex(Index));

  std::map<BasicBlockID, BitVector> AliveAfterCall;

  {
    // Run the liveness analysis
    revng_log(Log, "Running Liveness");

    // Nothing is alive at the return node here: a return value the function
    // passes on from a callee must not become one of its arguments.
    auto AnalysisResult = computeLiveness(Function, {});

    // Collect registers alive at the entry
    revng_log(Log, "Registers alive at the entry of the function:");
    rua::BlockNode *EntryNode = Function.Function.getEntryNode();
    const BitVector &EntryResult = AnalysisResult[EntryNode].OutValue;
    for (auto *CSV : Function.Function.csvsInSet(EntryResult)) {
      // This CSV is alive at the entry of the function

      revng_log(Log, "  " << CSV->getName());
      FinalResults.ArgumentsRegisters.insert(CSV);
    }

    // The caller of this function reads its return values, so they are alive
    // at the return node. That makes a call whose result the function returns
    // unchanged return it too.
    if (not ReturnValues.empty() and not Function.CallSites.empty())
      AnalysisResult = computeLiveness(Function, ReturnValues);

    // What the code itself reads after each call once the callee's return
    // values are written, its returning them included. A register the callee
    // returns is otherwise never alive after the call, so a caller reading the
    // result never shows as a reader. Reads added for the arguments of the
    // next call do not count: a value left in a register they read is not a
    // value the code reads.
    auto CodeReads = computeLiveness(Function, ReturnValues, false);

    for (const auto &[PC, CallSite] : Function.CallSites) {
      auto &ResultsCallSite = FinalResults.CallSites[PC];
      ResultsCallSite.CalleeAddress = CallSite.Callee;

      auto *PostNode = CallSite.Block;
      revng_log(Log,
                "Registers alive after the call to "
                  << CallSite.Callee.toString() << " at " << PC.toString()
                  << " (block " << PostNode->label() << ")");
      BitVector CallSiteResult = AnalysisResult.at(PostNode).InValue;
      AliveAfterCall.emplace(PC, CallSiteResult);
      if (CallSite.AfterCall != nullptr)
        CallSiteResult |= CodeReads.at(CallSite.AfterCall).InValue;
      for (auto *CSV : Function.Function.csvsInSet(CallSiteResult)) {
        // This CSV is alive after the call site

        revng_log(Log, "  " << CSV->getName());
        ResultsCallSite.ReturnValuesRegisters.insert(CSV);
      }
    }
  }

  {
    // Run the reaching definitions analysis
    revng_log(Log, "Running ReachingDefinitions");
    rua::ReachingDefinitions ReachingDefinitions(Function.Function);
    auto DefaultValue = ReachingDefinitions.defaultValue();
    auto *EntryNode = Function.Function.getEntryNode();
    std::vector ExtremalLabels{ EntryNode };

    // Seed RPOT from every node: callers read `AnalysisResult.at(...)` for
    // nodes (e.g. `ReturnNode`) that may not be forward-reachable from the
    // entry (functions with no return paths). With `Entry{}` those nodes
    // would be absent from the result map.
    mfp::MFPConfiguration<rua::ReachingDefinitions> Configuration{
      .Instance = &ReachingDefinitions,
      .Flow = &Function.Function,
      .Bottom = &DefaultValue,
      .ExtremalValue = &DefaultValue,
      .ExtremalLabels = &ExtremalLabels,
      .EntryLabels = mfp::All{}
    };

    using namespace mfp;
    auto GetMaximalFixedPoint = getMaximalFixedPoint<rua::ReachingDefinitions>;
    auto AnalysisResult = GetMaximalFixedPoint(Configuration);

    const auto &SinkResults = AnalysisResult.at(Function.SinkNode).OutValue;

    revng_log(Log,
              "Registers with at least one write that reaches the exit node of "
              "the function without ever being read:");
    rua::BlockNode *ExitNode = Function.ReturnNode;
    const auto &AtExit = AnalysisResult.at(ExitNode).OutValue;
    const BitVector &ExitResult = rua::ReachingDefinitions::compute(AtExit,
                                                                    SinkResults);
    // csvsInSet holds on to the set it walks
    BitVector LeftWritten = rua::ReachingDefinitions::computeWritten(AtExit);
    for (auto *CSV : Function.Function.csvsInSet(LeftWritten))
      FinalResults.LeftWrittenRegisters.insert(CSV);
    if (LeftUnreadWritten != nullptr) {
      BitVector UnreadWritten =
        rua::ReachingDefinitions::computeUnreadWritten(AtExit, SinkResults);
      for (auto *CSV : Function.Function.csvsInSet(UnreadWritten))
        LeftUnreadWritten->insert(CSV);
    }
    for (auto *CSV : Function.Function.csvsInSet(ExitResult)) {
      // This CSV has at least one write that reaches the exit node of the
      // function without ever being read
      revng_log(Log, "  " << CSV->getName());

      FinalResults.ReturnValuesRegisters.insert(CSV);
    }

    for (const auto &[PC, CallSite] : Function.CallSites) {
      auto &ResultsCallSite = FinalResults.CallSites[PC];
      ResultsCallSite.CalleeAddress = CallSite.Callee;
      revng_log(Log,
                "Registers with at least one write that reaches the call to "
                  << CallSite.Callee.toString() << " at " << PC.toString()
                  << " without ever being read:");

      // A value the function only compares, as in `if (n != 0) f(p, n)`, is
      // still in the register for the call, and a virtual read at a sibling
      // branch's call does not hide a shared argument write. A register not
      // clobbered by this call and live after it passes through to a later use.
      auto *PreNode = CallSite.Block;
      BitVector CallSiteResult = rua::ReachingDefinitions::computeCallArguments(
        AnalysisResult.at(PreNode).InValue, SinkResults);
      BitVector Clobbered(CallSiteResult.size());
      for (const auto &Operation : *PreNode)
        if (Operation.Type == rua::OperationType::Clobber
            and Operation.Target < Clobbered.size())
          Clobbered.set(Operation.Target);
      const BitVector &Alive = AliveAfterCall.at(PC);
      unsigned CommonSize = std::min<unsigned>(CallSiteResult.size(),
                                               Alive.size());
      for (unsigned Index = 0; Index < CommonSize; ++Index)
        if (Alive[Index] and not Clobbered[Index])
          CallSiteResult.reset(Index);

      for (auto *CSV : Function.Function.csvsInSet(CallSiteResult)) {
        // This CSV has at least one write that reaches the call site
        // without ever being read

        revng_log(Log, "  " << CSV->getName());

        ResultsCallSite.ArgumentsRegisters.insert(CSV);
      }
    }
  }

  {
    // Find the registers that hold, at each call, the value they had at the
    // entry of the function on every path, with no call in between
    revng_log(Log, "Running IncomingValues");
    llvm::SmallPtrSet<const rua::BlockNode *, 16> Calls;
    for (const auto &[PC, CallSite] : Function.CallSites)
      Calls.insert(CallSite.Block);
    rua::IncomingValues IncomingValues(Function.Function, Calls);
    auto DefaultValue = IncomingValues.defaultValue();
    auto EntryValue = DefaultValue;

    auto *EntryNode = Function.Function.getEntryNode();
    std::vector ExtremalLabels{ EntryNode };
    mfp::MFPConfiguration<rua::IncomingValues> Configuration{
      .Instance = &IncomingValues,
      .Flow = &Function.Function,
      .Bottom = &DefaultValue,
      .ExtremalValue = &EntryValue,
      .ExtremalLabels = &ExtremalLabels,
      .EntryLabels = mfp::All{}
    };

    using namespace mfp;
    auto GetMaximalFixedPoint = getMaximalFixedPoint<rua::IncomingValues>;
    auto AnalysisResult = GetMaximalFixedPoint(Configuration);

    unsigned NoPriorCallBit = IncomingValues.noPriorCallIndex();
    for (const auto &[PC, CallSite] : Function.CallSites) {
      const BitVector &AtCall = AnalysisResult.at(CallSite.Block).InValue;
      auto &SiteResult = FinalResults.CallSites[PC];
      SiteResult.NoPriorCall = AtCall.test(NoPriorCallBit);
      BitVector CSVBits = AtCall;
      CSVBits.resize(Function.Function.csvCount());
      for (auto *CSV : Function.Function.csvsInSet(CSVBits))
        SiteResult.IncomingRegisters.insert(CSV);
    }
  }

  return FinalResults;
}

template<typename T>
void RUAResults::dump(T &Output, const char *Prefix) const {
  Output << Prefix << "Arguments:\n";
  for (auto *CSV : ArgumentsRegisters) {
    Output << Prefix << "  " << CSV->getName().str() << '\n';
  }

  Output << Prefix << "Call site:\n";
  for (auto &[PC, StateMap] : CallSites) {
    Output << Prefix << "  Call in basic block " << PC.toString() << '\n';
    Output << Prefix << "  "
           << "  "
           << "Arguments:\n";
    for (auto *CSV : StateMap.ArgumentsRegisters) {
      Output << Prefix << "      " << CSV->getName().str() << '\n';
    }
    Output << Prefix << "  "
           << "  "
           << "Return values:\n";
    for (auto *CSV : StateMap.ReturnValuesRegisters) {
      Output << Prefix << "      " << CSV->getName().str() << '\n';
    }
  }

  Output << Prefix << "Return values:\n";
  for (auto *CSV : ReturnValuesRegisters) {
    Output << Prefix << "  " << CSV->getName().str() << '\n';
  }
}

} // namespace efa

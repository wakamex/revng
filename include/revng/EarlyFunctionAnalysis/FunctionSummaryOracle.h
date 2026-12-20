#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <map>
#include <set>

#include "revng/ADT/MutableSet.h"
#include "revng/EarlyFunctionAnalysis/AnalyzeRegisterUsage.h"
#include "revng/EarlyFunctionAnalysis/BasicBlock.h"
#include "revng/Model/FunctionAttribute.h"

class CSVGlobals;

namespace efa {

class PreliminaryAnalysisInputs;

using AttributesSet = MutableSet<model::FunctionAttribute::Values>;

/// A summary of the analysis of a function.
///
/// For each function detected, the following information are included: function
/// attributes (inline, noreturn), which ABI registers are clobbered, its
/// control-flow graph, and an elected stack offset (to tell if the stack
/// pointer is restored at its original position).
struct FunctionSummary {
public:
  AttributesSet Attributes;
  efa::CSVSet ClobberedRegisters;
  // TODO: this field is populated in a different manner from all the others,
  //       consider changing how this works
  RUAResults ABIResults;
  SortedVector<efa::BasicBlock> CFG;
  std::optional<int64_t> ElectedFSO;
  CSVSet WrittenRegisters;

  /// The calls whose callee is loaded from a constant address, by block, with
  /// that address
  std::map<BasicBlockID, uint64_t> CallSlots;

  /// The constant addresses the function stores pointer-sized values to, with
  /// the values stored if they are all known constants
  std::map<uint64_t, std::optional<std::set<uint64_t>>> SlotStores;

public:
  FunctionSummary(MutableSet<model::FunctionAttribute::Values> Attributes,
                  CSVSet ClobberedRegisters,
                  RUAResults ABIResults,
                  SortedVector<efa::BasicBlock> CFG,
                  std::optional<int64_t> ElectedFSO) :
    Attributes(Attributes),
    ClobberedRegisters(std::move(ClobberedRegisters)),
    ABIResults(std::move(ABIResults)),
    CFG(std::move(CFG)),
    ElectedFSO(ElectedFSO) {}

  FunctionSummary() = default;

  FunctionSummary(FunctionSummary &&Other) = default;
  FunctionSummary &operator=(FunctionSummary &&Other) = default;
  bool operator==(const FunctionSummary &Other) const = default;

private:
  FunctionSummary(const FunctionSummary &) = default;
  FunctionSummary &operator=(const FunctionSummary &) = default;

public:
  FunctionSummary clone() const { return *this; }

public:
  void combine(const FunctionSummary &Other) {
    ClobberedRegisters.insert(Other.ClobberedRegisters.begin(),
                              Other.ClobberedRegisters.end());

    if (Other.Attributes.contains(model::FunctionAttribute::NoReturn))
      Attributes.insert(model::FunctionAttribute::NoReturn);
  }

  bool containedOrEqual(const FunctionSummary &Other) const {
    const auto NoReturn = model::FunctionAttribute::NoReturn;

    if (Attributes.contains(NoReturn) && !Other.Attributes.contains(NoReturn))
      return false;

    // Both sets are sorted by their own comparator, so compare with it
    return std::includes(Other.ClobberedRegisters.begin(),
                         Other.ClobberedRegisters.end(),
                         ClobberedRegisters.begin(),
                         ClobberedRegisters.end(),
                         ClobberedRegisters.value_comp());
  }

  void dump() const debug_function { dump(dbg); }

  template<typename T>
  void dump(T &Output) const {
    Output << "Dumping summary \n"
           << "  Attributes: [";

    for (model::FunctionAttribute::Values Attribute : Attributes)
      Output << " " << model::FunctionAttribute::getName(Attribute).str();
    Output << " ]\n";

    Output << "  ElectedFSO: " << (ElectedFSO.has_value() ? *ElectedFSO : -1)
           << "\n"
           << "  Clobbered registers: [";

    for (auto *Register : ClobberedRegisters)
      Output << " " << Register->getName().str();
    Output << " ]\n";

    Output << "  ABI info: \n";
    ABIResults.dump(Output);
  }
};

enum class PrototypeImportLevel {
  // Do not import any prototype-related information except for
  // the callee saved register list (which is ABI-defined for CFTs).
  None,

  // Only import final stack offset on top of the callee saved register list.
  Partial,

  // Import everything present in the prototype.
  Full
};

struct PrototypeImporter {
  using Register = model::Register::Values;

public:
  PrototypeImportLevel Level;
  llvm::Module &M;
  CSVSet ABICSVs;

public:
  FunctionSummary prototype(const AttributesSet &Attributes,
                            const model::TypeDefinition *Prototype);
};

/// An oracle providing information about functions.
///
/// This oracle can be populated with analysis results. But even if it has not
/// been populated with any result, it will still provide conservative results
/// about the function.
/// Whether \p CFG leaves the function other than by returning, such as by a
/// call or a tail call
bool callsAnything(const SortedVector<efa::BasicBlock> &CFG);

/// Whether \p CFG has a block that returns
bool returns(const SortedVector<efa::BasicBlock> &CFG);

class FunctionSummaryOracle {
private:
  const model::Binary &Binary;
  PrototypeImporter Importer;

  /// Call site-specific overrides
  ///
  /// Key is composed by <FunctionEntryPoint, CallSiteBasicBlockAddress>
  /// Value is composed by <FunctionSummary, IsTailCall>
  using CallSiteDescriptor = std::pair<FunctionSummary, bool>;
  std::map<std::pair<MetaAddress, BasicBlockID>, CallSiteDescriptor> CallSites;

  /// Local functions
  std::map<MetaAddress, FunctionSummary> LocalFunctions;

  /// Local functions found to return after being NoReturn, which stay
  /// returning: a recursive function whose returns depend on its own summary
  /// would otherwise alternate between the two forever
  std::set<MetaAddress> FoundReturning;

  /// How many times the final stack offset of a local function changed
  std::map<MetaAddress, unsigned> StackOffsetChanges;

  /// Dynamic functions
  std::map<std::string, FunctionSummary> DynamicFunctions;

  /// Default
  std::optional<FunctionSummary> Default;

  /// Where the answers `getCallSite` gives are recorded, if anywhere
  PreliminaryAnalysisInputs *Recorder = nullptr;

public:
  FunctionSummaryOracle() = delete;
  FunctionSummaryOracle(const model::Binary &Binary,
                        PrototypeImporter Importer) :
    Binary(Binary), Importer(std::move(Importer)) {}

public:
  /// Create an oracle based on the binary, but importing all the function
  /// related information available in it.
  static FunctionSummaryOracle
  importFullPrototypes(llvm::Module &M,
                       const CSVGlobals &Globals,
                       const model::Binary &Binary);

  /// Create an oracle based on the binary, but when importing functions, only
  /// pull preserved registers and FSO from the prototype.
  static FunctionSummaryOracle
  importBasicPrototypeData(llvm::Module &M,
                           const CSVGlobals &Globals,
                           const model::Binary &Binary);

  /// Create an oracle based on the binary, but when importing functions, only
  /// pull preserved registers from the prototype.
  static FunctionSummaryOracle
  importWithoutPrototypes(llvm::Module &M,
                          const CSVGlobals &Globals,
                          const model::Binary &Binary);

public:
  const FunctionSummary &getDefault();

  FunctionSummary &getLocalFunction(MetaAddress PC);

  /// \return whether a function of the binary starts at \p PC
  bool isLocalFunction(MetaAddress PC);

  /// \return a description of the call and boolean indicating whether the call
  ///         site is a tail call or not.
  std::pair<const FunctionSummary *, bool>
  getCallSite(MetaAddress Function,
              BasicBlockID CallerBlockAddress,
              MetaAddress CalledLocalFunction,
              llvm::StringRef CalledSymbol);

  const FunctionSummary &getDynamicFunction(llvm::StringRef Name);

public:
  bool registerCallSite(MetaAddress Function,
                        BasicBlockID CallSite,
                        FunctionSummary &&New,
                        bool IsTailCall);

  /// How an analysis's clobbered registers join the recorded ones
  enum class Clobbers {
    /// Added to the recorded ones, as for any function
    Merge,
    /// Replace them: the function calls nothing and was analyzed knowing its
    /// returns, so the analysis is exact
    Exact,
  };

  bool registerLocalFunction(MetaAddress PC,
                             FunctionSummary &&New,
                             Clobbers How = Clobbers::Merge);
  bool registerDynamicFunction(llvm::StringRef Name, FunctionSummary &&New);

  void setDefault(FunctionSummary &&Summary) { Default = std::move(Summary); }

  /// Record what `getCallSite` answers in \p Inputs, until called again with
  /// nullptr
  void recordCallSitesIn(PreliminaryAnalysisInputs *Inputs) {
    Recorder = Inputs;
  }

  const FunctionSummary &getDynamicFunction(llvm::StringRef Name) const {
    return DynamicFunctions.at(Name.str());
  }

  std::pair<FunctionSummary *, bool> getExactCallSite(MetaAddress Function,
                                                      BasicBlockID CallSite);
};

} // namespace efa

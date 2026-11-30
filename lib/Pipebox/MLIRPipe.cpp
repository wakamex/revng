//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <map>
#include <memory>
#include <optional>
#include <utility>
#include <vector>

#include "llvm/Support/Progress.h"

#include "mlir/IR/BuiltinOps.h"
#include "mlir/Pass/PassManager.h"
#include "mlir/Transforms/Passes.h"

#include "revng/ADT/SpeculativeWorklist.h"
#include "revng/Clift/Clift.h"
#include "revng/Clift/Helpers.h"
#include "revng/CliftTransforms/Passes.h"
#include "revng/Pipebox/MLIRPipe.h"
#include "revng/Support/CommandLine.h"
#include "revng/Support/Debug.h"

static bool Initialized = ([]() {
  mlir::registerTransformsPasses();
  clift::registerCliftPasses();
  return true;
})();

namespace rpp = revng::pypeline::pipes;
using Configuration = rpp::PureMLIRPassesPipe::Configuration;

struct PassConfigurationStruct {
  std::string Name;
  std::string Options;
};

// There needs to be two types so that there is one for `PolymorphicTraits` and
// another one for `MappingTraits`.
struct PassConfiguration : PassConfigurationStruct {};

struct rpp::PureMLIRPassesPipe::Configuration {
  std::vector<PassConfiguration> Passes;
  static Configuration parse(llvm::StringRef Input);
};

template<>
struct llvm::yaml::PolymorphicTraits<PassConfiguration> {
  static NodeKind getKind(const PassConfiguration &Element) {
    return NodeKind::Map;
  }

  static std::string &getAsScalar(PassConfiguration &Element) {
    return Element.Name;
  }

  static PassConfigurationStruct &getAsMap(PassConfiguration &Element) {
    return Element;
  }

  static PassConfiguration &getAsSequence(PassConfiguration &Element) {
    revng_abort();
  }
};

template<>
struct llvm::yaml::MappingTraits<PassConfigurationStruct> {
  static void mapping(IO &IO, PassConfigurationStruct &Fields) {
    IO.mapRequired("name", Fields.Name);
    IO.mapRequired("options", Fields.Options);
  }
};

LLVM_YAML_IS_SEQUENCE_VECTOR(PassConfiguration);

template<>
struct llvm::yaml::MappingTraits<Configuration> {
  static void mapping(IO &IO, Configuration &Fields) {
    IO.mapRequired("passes", Fields.Passes);
  }
};

Configuration Configuration::parse(llvm::StringRef Input) {
  return llvm::cantFail(fromString<Configuration>(Input));
}

[[noreturn]] static void configurationError(const llvm::Twine &Message) {
  revng_abort(("mlir-pipe: " + Message).str().c_str());
}

static constexpr llvm::StringRef
  ModuleName = mlir::ModuleOp::getOperationName();
static constexpr llvm::StringRef
  FunctionName = clift::FunctionOp::getOperationName();

/// The operation the registered pass \p Info runs on. Passes that can run on
/// any operation run on each function.
static std::string getPassOpName(const mlir::PassInfo &Info) {
  mlir::OpPassManager PM(mlir::OpPassManager::Nesting::Explicit);
  auto ErrorHandler = [](const llvm::Twine &) { return mlir::failure(); };
  revng_check(Info.addToPipeline(PM, "", ErrorHandler).succeeded());
  for (mlir::Pass &Pass : PM.getPasses())
    if (auto OpName = Pass.getOpName())
      return OpName->str();
  return FunctionName.str();
}

static Logger FailureLog("mlir-pipe-failure");
// Prints each function after every pass that changes it
static Logger IRLog("mlir-pipe-ir");

namespace revng::pypeline::pipes {

PureMLIRPassesPipe::PureMLIRPassesPipe(llvm::StringRef StaticConfiguration) :
  StaticConfiguration(StaticConfiguration) {
  Configuration Configuration = Configuration::parse(StaticConfiguration);
  for (auto &PassData : Configuration.Passes) {
    llvm::StringRef PassName = PassData.Name;
    const mlir::PassInfo *PassInfo = mlir::Pass::lookupPassInfo(PassName);
    if (PassInfo == nullptr)
      configurationError("requested pass " + PassName + " was not found");

    std::string OpName = getPassOpName(*PassInfo);
    if (OpName != ModuleName and OpName != FunctionName)
      configurationError("pass " + PassName + " runs on " + OpName
                         + ", but only " + ModuleName + " and " + FunctionName
                         + " are supported");

    PassInfos.push_back({ PassInfo, std::move(PassData.Options) });
  }

  auto NameView = Configuration.Passes
                  | std::views::transform([](PassConfiguration &PC)
                                            -> llvm::StringRef {
                      return PC.Name;
                    });
  TaskName = "PureMLIRPasses(" + llvm::join(NameView, ",") + ")";
}

void PureMLIRPassesPipe::explainFailure(llvm::StringRef Function,
                                        mlir::ModuleOp Input) const {
  // Replay the passes one at a time on a copy of the input, each in a pass
  // manager of its own, which verifies the IR after its pass
  using namespace clift;
  mlir::MLIRContext *Context = Input.getContext();
  auto ErrorHandler = [](const llvm::Twine &) { return mlir::failure(); };
  mlir::OwningOpRef<mlir::ModuleOp> Current = Input.clone();
  for (const PassInfo &PassInfo : PassInfos) {
    mlir::PassManager PM(Context, ModuleName);
    mlir::OpPassManager *Target = &PM;
    if (getPassOpName(*PassInfo.PassInfo) != ModuleName)
      Target = &PM.nest<FunctionOp>();
    revng_check(PassInfo.PassInfo->addToPipeline(*Target,
                                                 PassInfo.Options,
                                                 ErrorHandler)
                  .succeeded());
    mlir::OwningOpRef<mlir::ModuleOp> Before = Current->clone();
    if (PM.run(*Current).failed()) {
      revng_log(FailureLog,
                Function << ": the IR fails after pass "
                         << PassInfo.PassInfo->getPassArgument()
                         << "; the IR before it:");
      std::string Text;
      llvm::raw_string_ostream Stream(Text);
      Before->print(Stream);
      revng_log(FailureLog, Text);
      return;
    }
  }
  revng_log(FailureLog,
            Function << ": each pass alone succeeds; the failure needs them "
                        "together");
}

std::unique_ptr<mlir::PassManager>
PureMLIRPassesPipe::makePassManager(mlir::MLIRContext *Context) const {
  using namespace clift;
  auto PM = std::make_unique<mlir::PassManager>(Context, ModuleName);
  auto ErrorHandler = [&](const llvm::Twine &Msg) {
    emitError(mlir::UnknownLoc::get(Context)) << Msg;
    return mlir::failure();
  };

  // Module passes go in the top-level pass manager. Each run of consecutive
  // function passes goes in its own nested pass manager. The constructor has
  // already rejected passes restricted to anything else, so every pass that is
  // not a module pass is a function pass.
  mlir::OpPassManager *FunctionPM = nullptr;
  for (const PassInfo &PassInfo : PassInfos) {
    mlir::OpPassManager *Target = PM.get();
    if (getPassOpName(*PassInfo.PassInfo) == ModuleName) {
      FunctionPM = nullptr;
    } else {
      if (FunctionPM == nullptr)
        FunctionPM = &PM->nest<FunctionOp>();
      Target = FunctionPM;
    }

    mlir::LogicalResult R = PassInfo.PassInfo->addToPipeline(*Target,
                                                             PassInfo.Options,
                                                             ErrorHandler);
    revng_check(R.succeeded());
  }

  if (IRLog.isEnabled()) {
    // IR printing needs the passes on one thread
    Context->disableMultithreading();
    PM->enableIRPrinting([](mlir::Pass *, mlir::Operation *) { return false; },
                         [](mlir::Pass *, mlir::Operation *) { return true; },
                         /*printModuleScope=*/false,
                         /*printAfterOnlyOnChange=*/true,
                         /*printAfterOnlyOnFailure=*/false,
                         llvm::errs());
  }

  return PM;
}

namespace {

/// A worker's passes: a pass manager runs on one thread at a time
thread_local std::unique_ptr<mlir::PassManager> WorkerPasses;

} // namespace

bool PureMLIRPassesPipe::runInParallel(const std::vector<const ObjectID *>
                                         &Objects,
                                       CliftFunctionContainer &Container,
                                       llvm::Task &Progress) const {
  using namespace clift;
  unsigned Workers = FunctionPipeJobs;
  if (Workers <= 1 or Objects.size() <= 1 or anyLoggerEnabled())
    return false;

  // Every function is in its own module, and the passes change nothing
  // outside that module. What the functions share is the
  // context's uniqued types and attributes, which a context with threading
  // enabled locks.
  mlir::MLIRContext *Context = Container.getContext();
  bool WasMultithreaded = Context->isMultithreadingEnabled();
  Context->enableMultithreading(true);

  using Ticket = mlir::Operation *;
  std::map<const ObjectID *, std::pair<Ticket, size_t>> Inputs;
  for (const ObjectID *Object : Objects) {
    revng_assert(Object->kind() == Kinds::Function);
    mlir::ModuleOp Module = Container.getModule(*Object);
    size_t Operations = 0;
    Module->walk([&](mlir::Operation *) { ++Operations; });
    Inputs[Object] = { Module.getOperation(), Operations };
  }

  // Commits do not depend on each other: start the largest functions first,
  // so that none of them is left running alone at the end
  std::vector<const ObjectID *> Order = Objects;
  llvm::stable_sort(Order, [&](const ObjectID *LHS, const ObjectID *RHS) {
    return Inputs.at(LHS).second > Inputs.at(RHS).second;
  });
  SpeculativeWorklist<const ObjectID *, Ticket, bool> Functions;
  for (const ObjectID *Object : Order)
    Functions.insert(Object);

  using Worklist = decltype(Functions);
  Worklist::Callbacks C;
  C.Prepare = [&](const ObjectID *Object) -> std::optional<Ticket> {
    return Inputs.at(Object).first;
  };
  C.Cost = [](const Ticket &) -> size_t { return 1; };
  C.Work = [this, Context](const Ticket &Function) {
    if (WorkerPasses == nullptr)
      WorkerPasses = makePassManager(Context);
    return WorkerPasses->run(Function).succeeded();
  };
  C.Commit = [&](const ObjectID *Object,
                 std::optional<Ticket> &,
                 std::optional<bool> &Succeeded) {
    Progress.advance(std::get<MetaAddress>(Object->key()).toString(), true);
    revng_check(*Succeeded);
    return true;
  };
  C.Reads = [](const ObjectID *) { return std::vector<const ObjectID *>(); };

  // Admit every function, so a slow one at the head of the queue does not
  // leave the workers idle
  Functions.run(C, Workers, Objects.size(), Objects.size());
  Context->enableMultithreading(WasMultithreaded);
  return true;
}

PipeOutput PureMLIRPassesPipe::run(const Model &TheModel,
                                   const revng::pypeline::Request &Incoming,
                                   const revng::pypeline::Request &Outgoing,
                                   llvm::StringRef Configuration,
                                   CliftFunctionContainer &Container) {
  llvm::Task T(Outgoing[0].size(), TaskName);
  if (runInParallel(Outgoing[0], Container, T))
    return { {}, {} };

  std::unique_ptr<mlir::PassManager> PM = makePassManager(Container
                                                            .getContext());
  for (const ObjectID *Object : Outgoing[0]) {
    revng_assert(Object->kind() == Kinds::Function);
    const MetaAddress &Key = std::get<MetaAddress>(Object->key());
    T.advance(Key.toString(), true);
    mlir::ModuleOp Module = Container.getModule(*Object);
    mlir::OwningOpRef<mlir::ModuleOp> Input;
    if (FailureLog.isEnabled())
      Input = Module.clone();
    mlir::LogicalResult R = PM->run(Module);
    if (R.failed() and FailureLog.isEnabled())
      explainFailure(Key.toString(), *Input);
    revng_check(R.succeeded());
  }

  return { {}, {} };
}

} // namespace revng::pypeline::pipes

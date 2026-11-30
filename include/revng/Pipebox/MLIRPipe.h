#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <memory>

#include "llvm/Support/Progress.h"

#include "mlir/Pass/PassManager.h"
#include "mlir/Pass/PassRegistry.h"

#include "revng/PipeboxCommon/CliftContainers.h"
#include "revng/PipeboxCommon/Common.h"
#include "revng/PipeboxCommon/Model.h"

namespace revng::pypeline::pipes {

/// Pipe that allows running non-model-aware MLIR passes on a
/// CliftFunctionContainer. Just like the PureLLVMPassesPipe, the passes to be
/// run are set by the static configuration, e.g.:
/// ```yaml
/// passes:
///   - pass1
///   - pass2
/// ```
/// However MLIR passes can also be initialized with configuration, so in that
/// case you have to specify the parts separately:
/// ```yaml
/// passes:
///   - name: pass1
///     options: option1=value1 option2=value2
///   - pass2
/// ```
///
/// Passes restricted to `builtin.module` run on the module of each function.
/// All other passes run on every `clift.func` directly inside it, declarations
/// included: this covers passes restricted to `clift.func`, passes that can run
/// on any operation (e.g. `canonicalize`) and interface passes. Passes
/// restricted to any other operation are not supported. Consecutive
/// `clift.func` passes share one nested pass manager, so each function goes
/// through all of them before the next function is processed.
class PureMLIRPassesPipe {
public:
  static constexpr llvm::StringRef Name = "pure-mlir-passes-pipe";
  using Arguments = TypeList<
    PipeArgument<"Module", "MLIR Modules to apply the MLIR passes to">>;

private:
  std::string TaskName;

  struct PassInfo {
    const mlir::PassInfo *PassInfo;
    std::string Options;
  };
  std::vector<PassInfo> PassInfos;

  /// Log, with -debug-log=mlir-pipe-failure, the first pass after which the
  /// IR of \p Function, whose passes failed, no longer verifies, and the IR
  /// before that pass, by replaying the passes one at a time on \p Input
  void explainFailure(llvm::StringRef Function, mlir::ModuleOp Input) const;

public:
  struct Configuration;
  const std::string StaticConfiguration;
  PureMLIRPassesPipe(llvm::StringRef StaticConfiguration);

public:
  PipeOutput run(const Model &TheModel,
                 const revng::pypeline::Request &Incoming,
                 const revng::pypeline::Request &Outgoing,
                 llvm::StringRef Configuration,
                 CliftFunctionContainer &Container);

private:
  std::unique_ptr<mlir::PassManager>
  makePassManager(mlir::MLIRContext *Context) const;

  /// With -function-pipe-jobs above one, run the passes on that many threads,
  /// each with its own pass manager. Return false, having done nothing, if
  /// the passes are to run on this thread.
  bool runInParallel(const std::vector<const ObjectID *> &Objects,
                     CliftFunctionContainer &Container,
                     llvm::Task &Progress) const;
};

} // namespace revng::pypeline::pipes

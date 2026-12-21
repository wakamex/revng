//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#define BOOST_TEST_MODULE FunctionSummaryOracle
bool init_unit_test();
#include "boost/test/unit_test.hpp"

#include "llvm/IR/LLVMContext.h"
#include "llvm/IR/Module.h"

#include "revng/EarlyFunctionAnalysis/FunctionSummaryOracle.h"
#include "revng/Model/Binary.h"
#include "revng/UnitTestHelpers/UnitTestHelpers.h"

using namespace efa;
using Edge = UpcastablePointer<efa::FunctionEdgeBase>;
using Clobbers = FunctionSummaryOracle::Clobbers;

static MetaAddress address(uint64_t Value) {
  return MetaAddress::fromPC(model::Architecture::x86_64, Value);
}

/// The summary of a function at \p Entry that returns, or that never does
static FunctionSummary summary(MetaAddress Entry, bool Returns) {
  using namespace efa::FunctionEdgeType;
  efa::BasicBlock Block{ BasicBlockID(Entry) };
  Block.End() = address(Entry.address() + 1);
  if (Returns)
    Block.Successors().insert(Edge::make<efa::FunctionEdge>(BasicBlockID(),
                                                            Return));
  FunctionSummary Result;
  Result.CFG.insert(Block);
  if (not Returns)
    Result.Attributes.insert(model::FunctionAttribute::NoReturn);
  return Result;
}

struct Fixture {
  TupleTree<model::Binary> Binary;
  llvm::LLVMContext Context;
  llvm::Module M{ "m", Context };
  FunctionSummaryOracle Oracle;

  Fixture() :
    Oracle(*Binary, PrototypeImporter{ PrototypeImportLevel::None, M, {} }) {
    Binary->Architecture() = model::Architecture::x86_64;
  }

  bool noReturn(MetaAddress Entry) {
    const auto &Summary = Oracle.getLocalFunction(Entry);
    return Summary.Attributes.contains(model::FunctionAttribute::NoReturn);
  }
};

// A recursive function whose returns depend on its own summary is found
// NoReturn, then returning, then NoReturn again, and so on. Once found to
// return after being NoReturn, it stays returning, so the preliminary analysis
// converges instead of alternating (dash on Ubuntu, among 21 binaries of the
// mass-testing corpus, did so until the convergence monitor stopped it).
BOOST_FIXTURE_TEST_CASE(FoundReturningStaysReturning, Fixture) {
  MetaAddress Entry = address(0x1000);
  BOOST_TEST(Oracle.registerLocalFunction(Entry,
                                          summary(Entry, false),
                                          Clobbers::Merge));
  BOOST_TEST(noReturn(Entry));

  BOOST_TEST(Oracle.registerLocalFunction(Entry,
                                          summary(Entry, true),
                                          Clobbers::Merge));
  BOOST_TEST(not noReturn(Entry));

  BOOST_TEST(not Oracle.registerLocalFunction(Entry,
                                              summary(Entry, false),
                                              Clobbers::Merge));
  BOOST_TEST(not noReturn(Entry));
}

/// The summary of a function at \p Entry ending in a tail call (direct when \p
/// Destination is valid, indirect otherwise)
static FunctionSummary tailCallSummary(MetaAddress Entry,
                                       MetaAddress Destination,
                                       bool NoReturn) {
  using namespace efa::FunctionEdgeType;
  efa::BasicBlock Block{ BasicBlockID(Entry) };
  Block.End() = address(Entry.address() + 1);
  auto Call = Edge::make<efa::CallEdge>(Destination.isValid() ?
                                          BasicBlockID(Destination) :
                                          BasicBlockID(),
                                        FunctionCall);
  llvm::cast<efa::CallEdge>(Call.get())->IsTailCall() = true;
  Block.Successors().insert(std::move(Call));
  FunctionSummary Result;
  Result.CFG.insert(Block);
  if (NoReturn)
    Result.Attributes.insert(model::FunctionAttribute::NoReturn);
  return Result;
}

// A function first found to return still becomes NoReturn when, for example, a
// callee turns out to be an exit wrapper
BOOST_FIXTURE_TEST_CASE(ReturningCanBecomeNoReturn, Fixture) {
  MetaAddress Entry = address(0x2000);
  Oracle.registerLocalFunction(Entry, summary(Entry, true), Clobbers::Merge);
  BOOST_TEST(not noReturn(Entry));

  BOOST_TEST(Oracle.registerLocalFunction(Entry,
                                          summary(Entry, false),
                                          Clobbers::Merge));
  BOOST_TEST(noReturn(Entry));
}

// A direct tail-call thunk or a function ending in an indirect tail call has no
// Return edge in its CFG. Once re-analyzed as returning after an earlier
// NoReturn visit (for example, once a callee turns out to return), it must lose
// NoReturn and stay returning.
BOOST_FIXTURE_TEST_CASE(TailCallFoundReturningStaysReturning, Fixture) {
  MetaAddress DirectThunk = address(0x3000);
  MetaAddress Target = address(0x3100);
  BOOST_TEST(Oracle.registerLocalFunction(DirectThunk,
                                          tailCallSummary(DirectThunk,
                                                          Target,
                                                          true),
                                          Clobbers::Merge));
  BOOST_TEST(noReturn(DirectThunk));

  BOOST_TEST(Oracle.registerLocalFunction(DirectThunk,
                                          tailCallSummary(DirectThunk,
                                                          Target,
                                                          false),
                                          Clobbers::Merge));
  BOOST_TEST(not noReturn(DirectThunk));

  BOOST_TEST(not Oracle.registerLocalFunction(DirectThunk,
                                              tailCallSummary(DirectThunk,
                                                              Target,
                                                              true),
                                              Clobbers::Merge));
  BOOST_TEST(not noReturn(DirectThunk));

  MetaAddress IndirectTail = address(0x4000);
  BOOST_TEST(Oracle.registerLocalFunction(IndirectTail,
                                          summary(IndirectTail, false),
                                          Clobbers::Merge));
  BOOST_TEST(noReturn(IndirectTail));

  BOOST_TEST(Oracle.registerLocalFunction(IndirectTail,
                                          tailCallSummary(IndirectTail,
                                                          MetaAddress::invalid(),
                                                          false),
                                          Clobbers::Merge));
  BOOST_TEST(not noReturn(IndirectTail));
}

// A tail call to a NoReturn callee keeps NoReturn
BOOST_FIXTURE_TEST_CASE(NoReturnTailCallStaysNoReturn, Fixture) {
  MetaAddress Entry = address(0x5000);
  MetaAddress Exit = address(0x5100);
  BOOST_TEST(Oracle.registerLocalFunction(Entry,
                                          tailCallSummary(Entry, Exit, true),
                                          Clobbers::Merge));
  BOOST_TEST(noReturn(Entry));

  BOOST_TEST(not Oracle.registerLocalFunction(Entry,
                                              tailCallSummary(Entry, Exit, true),
                                              Clobbers::Merge));
  BOOST_TEST(noReturn(Entry));
}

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

#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include "llvm/ADT/BitVector.h"
#include "llvm/ADT/SmallVector.h"

#include "revng/MFP/MFP.h"
#include "revng/RegisterUsageAnalyses/Function.h"

namespace rua {

struct RegisterWriters {
  /// Set of writes that reach this point alive
  llvm::BitVector Reaching;

  /// Set of writes that have been read on any path leading to this point
  llvm::BitVector Read;

  /// Set of writes that have been read by the function's own code (other than
  /// by a comparison) on any path leading to this point
  llvm::BitVector CodeConsumed;

  /// Set of writes that reach this point on some path along which they have
  /// not been consumed by a real or virtual read since
  llvm::BitVector Unconsumed;

  /// Set of writes that reach this point on some path without another write
  /// of the register since, whatever a call clobbers: the function's own last
  /// value of the register, which a callee that keeps the register does not
  /// change
  llvm::BitVector Written;

  bool operator==(const RegisterWriters &Other) const = default;

  RegisterWriters &operator|=(const RegisterWriters &Other) {
    Reaching |= Other.Reaching;
    Read |= Other.Read;
    CodeConsumed |= Other.CodeConsumed;
    Unconsumed |= Other.Unconsumed;
    Written |= Other.Written;
    return *this;
  }

  RegisterWriters &operator&=(const RegisterWriters &Other) {
    Reaching &= Other.Reaching;
    Read &= Other.Read;
    CodeConsumed &= Other.CodeConsumed;
    Unconsumed &= Other.Unconsumed;
    Written &= Other.Written;
    return *this;
  }
};

/// One entry per register
class WritersSet : public llvm::SmallVector<RegisterWriters, 16> {
public:
  static WritersSet empty() { return {}; }

public:
  void dump() const debug_function {
    for (unsigned I = 0; I < size(); ++I) {
      dbg << I << ":\n";

      dbg << "  Reaching: ";
      if ((*this)[I].Reaching.size() != 0)
        for (const auto &Word : (*this)[I].Reaching.getData())
          dbg << " " << Word;
      dbg << "\n";

      dbg << "  Read: ";
      if ((*this)[I].Read.size() != 0)
        for (const auto &Word : (*this)[I].Read.getData())
          dbg << " " << Word;
      dbg << "\n";
    }
  }
};

class ReachingDefinitions {
public:
  using LatticeElement = WritersSet;
  using GraphType = Function *;
  using Label = BlockNode *;
  using ExtraStateType = mfp::NoExtraState;

private:
  llvm::DenseMap<const Operation *, uint8_t> WriteToIndex;
  WritersSet Default = LatticeElement::empty();

public:
  ReachingDefinitions(const Function &F) {
    // Populate WriteToIndex
    llvm::SmallVector<int> CSVWriteIndex(F.csvCount(), 0);
    for (const Block *Block : F.nodes()) {
      for (const Operation &Operation : Block->Operations) {
        if (Operation.Type == OperationType::Write) {
          WriteToIndex[&Operation] = CSVWriteIndex[Operation.Target];
          CSVWriteIndex[Operation.Target] += 1;
        }
      }
    }

    Default.resize(CSVWriteIndex.size());
    for (unsigned I = 0; I < CSVWriteIndex.size(); ++I) {
      Default[I].Reaching.resize(CSVWriteIndex[I]);
      Default[I].Read.resize(CSVWriteIndex[I]);
      Default[I].CodeConsumed.resize(CSVWriteIndex[I]);
      Default[I].Unconsumed.resize(CSVWriteIndex[I]);
      Default[I].Written.resize(CSVWriteIndex[I]);
    }
  }

public:
  /// \return the registers with a write reaching \p ProgramPoint that is never
  ///         read on any path
  static llvm::BitVector compute(const WritersSet &ProgramPoint,
                                 const WritersSet &Sink) {
    llvm::BitVector Result;
    revng_assert(Sink.size() == ProgramPoint.size());
    Result.resize(ProgramPoint.size());

    unsigned Index = 0;
    for (const auto &[AtPoint, AtSink] : zip(ProgramPoint, Sink)) {
      auto Unread = AtSink.Read;
      Unread.flip();
      Result[Index] = AtPoint.Reaching.anyCommon(Unread);
      ++Index;
    }

    return Result;
  }

  /// \return the registers with a write reaching \p ProgramPoint without being
  ///         consumed on that path (ignoring comparisons) and never consumed by
  ///         the function's own code on any path: a virtual read at a call in a
  ///         sibling branch does not hide a shared argument write
  static llvm::BitVector computeCallArguments(const WritersSet &ProgramPoint,
                                              const WritersSet &Sink) {
    llvm::BitVector Result;
    revng_assert(Sink.size() == ProgramPoint.size());
    Result.resize(ProgramPoint.size());

    unsigned Index = 0;
    for (const auto &[AtPoint, AtSink] : zip(ProgramPoint, Sink)) {
      auto NotCodeConsumed = AtSink.CodeConsumed;
      NotCodeConsumed.flip();
      Result[Index] = AtPoint.Unconsumed.anyCommon(NotCodeConsumed);
      ++Index;
    }

    return Result;
  }

  /// \return the registers with a write of the function's own reaching
  ///         \p ProgramPoint on some path, read since or not, and whatever a
  ///         call since clobbers: a value the function computes and copies
  ///         elsewhere before returning it still reaches the exit, and so does
  ///         one a callee that keeps the register leaves in place
  static llvm::BitVector computeWritten(const WritersSet &ProgramPoint) {
    llvm::BitVector Result(ProgramPoint.size());
    for (unsigned Index = 0; Index < ProgramPoint.size(); ++Index)
      Result[Index] = ProgramPoint[Index].Written.any();
    return Result;
  }

  /// \return the registers with a write of the function's own reaching
  ///         \p ProgramPoint on some path (ignoring clobbers by calls) that is
  ///         never read on any path
  static llvm::BitVector computeUnreadWritten(const WritersSet &ProgramPoint,
                                              const WritersSet &Sink) {
    llvm::BitVector Result;
    revng_assert(Sink.size() == ProgramPoint.size());
    Result.resize(ProgramPoint.size());

    unsigned Index = 0;
    for (const auto &[AtPoint, AtSink] : zip(ProgramPoint, Sink)) {
      auto Unread = AtSink.Read;
      Unread.flip();
      Result[Index] = AtPoint.Written.anyCommon(Unread);
      ++Index;
    }

    return Result;
  }

public:
  WritersSet defaultValue() const { return Default; }

public:
  WritersSet combineValues(const WritersSet &LHS, const WritersSet &RHS) const {
    WritersSet Result = LHS;
    for (const auto &[ResultEntry, RHSEntry] : zip(Result, RHS)) {
      ResultEntry |= RHSEntry;
    }
    return Result;
  }

  bool isLessOrEqual(const WritersSet &LHS, const WritersSet &RHS) const {
    for (const auto &[LHSEntry, RHSEntry] : zip(LHS, RHS)) {
      auto Intersection = LHSEntry;
      Intersection &= RHSEntry;
      if (Intersection != LHSEntry)
        return false;
    }

    return true;
  }

  WritersSet applyTransferFunction(const Block *Block,
                                   const WritersSet &InitialState,
                                   mfp::NoExtraState &) const {
    WritersSet Result = InitialState;

    for (const Operation &Operation : *Block) {
      RegisterWriters &Writes = Result[Operation.Target];

      switch (Operation.Type) {
      case OperationType::Write: {
        Writes.Reaching.reset();
        Writes.Reaching.set(WriteToIndex.find(&Operation)->second);
        Writes.Unconsumed.reset();
        Writes.Unconsumed.set(WriteToIndex.find(&Operation)->second);
        Writes.Written.reset();
        Writes.Written.set(WriteToIndex.find(&Operation)->second);
      } break;
      case OperationType::Clobber: {
        Writes.Reaching.reset();
        Writes.Unconsumed.reset();
      } break;
      case OperationType::Read: {
        Writes.Read |= Writes.Reaching;
        Writes.CodeConsumed |= Writes.Reaching;
        Writes.Unconsumed.reset();
      } break;
      case OperationType::VirtualRead: {
        Writes.Read |= Writes.Reaching;
        Writes.Unconsumed.reset();
      } break;
      case OperationType::Examine: {
        Writes.Read |= Writes.Reaching;
      } break;
      case OperationType::Invalid:
        revng_abort();
        break;
      }
    }

    return Result;
  }
};

static_assert(mfp::MonotoneFrameworkInstance<ReachingDefinitions>);

} // namespace rua

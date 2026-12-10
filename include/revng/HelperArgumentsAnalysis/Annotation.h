#pragma once

//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <optional>
#include <set>
#include <tuple>

namespace llvm {
class MDNode;
class LLVMContext;
class User;
class Instruction;
} // namespace llvm

namespace aua {

using OffsetAndSize = std::pair<uint64_t, uint64_t>;

class Annotation {
private:
  static constexpr const char *MetadataKind = "revng.csua";

public:
  // Ordered, so that everything built by iterating the set (metadata,
  // switch cases, the order CSVs are created in) depends only on its
  // content and not on the order the analysis inserted the offsets in.
  using OffsetAndSizeSet = std::set<OffsetAndSize>;

public:
  bool Escapes = false;
  OffsetAndSizeSet Reads;
  OffsetAndSizeSet Writes;
  /// The writes made on the way to the helper's return. The others are made
  /// only while raising a guest exception, which leaves for the guest's
  /// exception handler: they reach the PC, but not the next instruction
  OffsetAndSizeSet WritesOnReturn;

public:
  ~Annotation() {}
  bool operator==(const Annotation &) const = default;

public:
  llvm::MDNode &serializeToMetadata(llvm::LLVMContext &Context) const;

  void serialize(llvm::User &ToAnnotate);

public:
  static bool isAnnotated(llvm::Instruction &I);
  static std::optional<Annotation> deserialize(llvm::User &ToAnnotate);
  static Annotation deserializeFromMetadata(llvm::LLVMContext &Context,
                                            llvm::MDNode &MD);
};

} // namespace aua

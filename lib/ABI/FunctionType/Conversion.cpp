//
// This file is distributed under the MIT License. See LICENSE.md for details.
//

#include <vector>

#include "llvm/ADT/SmallSet.h"

#include "revng/ABI/FunctionType/Conversion.h"
#include "revng/ABI/FunctionType/Layout.h"
#include "revng/ABI/FunctionType/Support.h"
#include "revng/ADT/STLExtras.h"
#include "revng/Model/ABI/Definition.h"
#include "revng/Model/ArrayType.h"
#include "revng/Model/Binary.h"
#include "revng/Model/Helpers.h"
#include "revng/Model/PointerType.h"
#include "revng/Model/PrimitiveType.h"
#include "revng/Model/TypeBucket.h"
#include "revng/Support/AlignmentHelpers.h"

#include "FloatingPointStrategy.h"
#include "ValueDistributor.h"

static Logger Log("function-type-conversion-to-cabi");

/// One line for each conversion the layout check rejects, with the reason
static Logger RejectLog("cabi-layout-mismatch");

namespace abi::FunctionType {

/// Checks whether \p ABI can represent an argument described by \p Type.
///
/// A stack argument has no register to tell us where it lives, so only its type
/// can indicate the presence of a floating point value.
///
/// Note that we cannot just blindly let these through unchecked because under
/// some ABIs the alignment considerations differ for floating point types -
/// meaning such CFTs would not result in the exact same padding amounts in
/// all the cases.
static bool canRepresentArgument(const abi::Definition &ABI,
                                 const model::Type &Type) {
  const auto Strategy = argumentStrategy(ABI, floatingPointKind(Type));
  return Strategy != FloatingPointStrategy::Ignored;
}

/// Checks whether \p ABI can represent a return value described by \p Type.
static bool canRepresentReturnValue(const abi::Definition &ABI,
                                    const model::Type &T) {
  const auto Strategy = returnValueStrategy(ABI, floatingPointKind(T));
  return Strategy != FloatingPointStrategy::Ignored;
}

/// This helper attempts to refine a type of something known to be passed in
/// a float-presenting register even if it is labeled as `Generic`.
///
/// \param Type the type in the model.
///
/// \returns return a new type if the refinement was successful.
///          Otherwise it returns `std::nullopt` to indicate that the original
///          type should be used.
static std::optional<model::UpcastableType>
refineGenericType(const abi::Definition &ABI,
                  model::Register::Values Register,
                  const model::Type &Type) {
  // Only do this if the register is floating-point presenting.
  const auto RegisterKind = model::Register::getPrimitiveKind(Register);
  if (RegisterKind != model::PrimitiveKind::Float)
    return std::nullopt;

  const auto *Primitive = Type.getPrimitive();

  // Not a primitive - do not touch.
  if (not Primitive)
    return std::nullopt;

  // Not a generic - do not touch.
  if (Primitive->PrimitiveKind() != model::PrimitiveKind::Generic)
    return std::nullopt;

  size_t Size = *Type.size();
  revng_assert(Size <= model::Register::getSize(Register));

  if (model::PrimitiveType::isSizeValid(model::PrimitiveKind::Float, Size))
    return model::PrimitiveType::makeFloat(Size);

  return std::nullopt;
}

/// \p Raw with an argument in every register position before its stack
/// arguments. Under an ABI that assigns arguments by position, a function with
/// stack arguments past the area reserved for the register arguments has an
/// argument in every register position, read or not, so a position \p Raw
/// leaves unused gets its general purpose register.
static model::RawFunctionDefinition
withEveryPosition(const abi::Definition &ABI,
                  const model::RawFunctionDefinition &Raw) {
  model::RawFunctionDefinition Result = Raw;
  if (not ABI.ArgumentsArePositionBased())
    return Result;

  const auto *Stack = Raw.stackArgumentsType();
  if (Stack == nullptr or Stack->Size() <= ABI.UnusedStackArgumentBytes())
    return Result;

  const auto &GPRs = ABI.GeneralPurposeArgumentRegisters();
  const auto &Vectors = ABI.FloatArgumentRegisters();
  for (size_t I = 0; I < GPRs.size(); ++I) {
    bool Used = Raw.Arguments().contains(GPRs[I])
                or (I < Vectors.size() and Raw.Arguments().contains(Vectors[I]));
    if (not Used)
      Result.addArgument(GPRs[I], model::PrimitiveType::makeGeneric(GPRs[I]));
  }
  return Result;
}

class ToCABIConverter {
private:
  using RFT = const model::RawFunctionDefinition &;
  using RFTArguments = decltype(std::declval<RFT>().Arguments());
  using RFTReturnValues = decltype(std::declval<RFT>().ReturnValues());

public:
  struct Converted {
    llvm::SmallVector<model::Argument, 8> RegisterArguments;
    llvm::SmallVector<model::Argument, 8> StackArguments;
    model::UpcastableType ReturnValueType;
  };

private:
  const abi::Definition &ABI;
  model::TypeBucket Bucket;
  const bool UseSoftRegisterStateDeductions = false;

  abi::Definition::AlignmentCache AlignmentCache = {};

public:
  ToCABIConverter(const abi::Definition &ABI,
                  model::Binary &Binary,
                  const bool UseSoftRegisterStateDeductions) :
    ABI(ABI),
    Bucket(Binary),
    UseSoftRegisterStateDeductions(UseSoftRegisterStateDeductions) {}

  [[nodiscard]] std::optional<Converted>
  tryConvert(const model::RawFunctionDefinition &OriginalType) {
    // A function with no arguments and no return values that preserves a
    // register the ABI lets a callee clobber keeps its raw prototype, which
    // tells its callers so and looks the same in C: MSVC's stack probe,
    // __chkstk, takes a frame's size in rax and leaves it there, and its
    // callers subtract rax from the stack pointer after calling it
    if (OriginalType.Arguments().empty() and OriginalType.ReturnValues().empty()
        and OriginalType.StackArgumentsType().isEmpty()) {
      const auto &CalleeSaved = ABI.CalleeSavedRegisters();
      for (model::Register::Values Register : OriginalType.PreservedRegisters()) {
        if (not llvm::is_contained(CalleeSaved, Register)) {
          revng_log(Log,
                    "It preserves "
                      << model::Register::getName(Register).str()
                      << ", which the ABI does not: it stays raw.");
          return std::nullopt;
        }
      }
    }

    model::RawFunctionDefinition FunctionType = withEveryPosition(ABI,
                                                                  OriginalType);

    // Register arguments first.
    auto Arguments = tryConvertingRegisterArguments(FunctionType.Arguments());
    if (!Arguments.has_value()) {
      revng_log(Log, "Unable to convert register arguments.");
      Bucket.drop();
      return std::nullopt;
    }

    // Count used registers.
    ArgumentDistributor Distributor(ABI);
    Distributor.ArgumentIndex = Arguments->size();
    for (const auto &NTRegister : FunctionType.Arguments()) {
      auto Kind = model::Register::getPrimitiveKind(NTRegister.Location());
      if (Kind == model::PrimitiveKind::Values::PointerOrNumber)
        ++Distributor.UsedGeneralPurposeRegisterCount;
      else if (Kind == model::PrimitiveKind::Float)
        ++Distributor.UsedFloatRegisterCount;
      else
        revng_abort(("Register ("
                     + model::Register::getName(NTRegister.Location()).str()
                     + ") is not supported as an argument.")
                      .c_str());
    }

    // Then stack ones.
    auto Stack = tryConvertingStackArguments(FunctionType.StackArgumentsType(),
                                             Distributor);
    if (!Stack.has_value()) {
      revng_log(Log, "Unable to convert stack arguments.");
      Bucket.drop();
      return std::nullopt;
    }

    // And the return value.
    auto ReturnType = tryConvertingReturnValue(FunctionType.ReturnValues());
    if (!ReturnType.has_value()) {
      revng_log(Log, "Unable to convert return value.");
      Bucket.drop();
      return std::nullopt;
    }

    // Conversion successful, return the result.
    Bucket.commit();
    return Converted{ std::move(*Arguments),
                      std::move(*Stack),
                      std::move(*ReturnType) };
  }

private:
  /// Helper used for converting register arguments to the c-style
  /// representation
  ///
  /// \param Registers a set of registers confirmed to be in use by
  ///        the function in question.
  ///
  /// \return a list of arguments if the conversion was successful,
  ///         `std::nullopt` otherwise.
  std::optional<llvm::SmallVector<model::Argument, 8>>
  tryConvertingRegisterArguments(RFTArguments Registers);

  /// Helper used for converting stack argument struct into
  /// the c-style representation
  ///
  /// \param StackArgumentTypes The qualified type of the relevant part of
  ///        the stack.
  /// \param IndexOffset The index of the first argument (should be set to
  ///        the number of register arguments).
  ///
  /// \return An ordered list of arguments.
  std::optional<llvm::SmallVector<model::Argument, 8>>
  tryConvertingStackArguments(const model::UpcastableType &StackStruct,
                              ArgumentDistributor Distributor);

  /// Helper used for converting return values to the c-style representation
  ///
  /// \param Registers a set of registers confirmed to be in use by
  ///        the function in question.
  /// \param ReturnValueLocation an optional register used for pointing to
  ///        return values in memory on some architectures. It is set to
  ///        `nullptr` if it's not applicable.
  ///
  /// \return a qualified type if conversion is possible, `std::nullopt`
  ///         otherwise.
  std::optional<model::UpcastableType>
  tryConvertingReturnValue(RFTReturnValues Registers);

private:
  template<model::AnyType AnyType>
  uint64_t adjustedAlignment(const AnyType &Type) {
    std::optional IsNatural = ABI.hasNaturalAlignment(Type, AlignmentCache);
    revng_assert(IsNatural.has_value());
    if (not *IsNatural)
      return ABI.MinimumStackArgumentSize();

    std::optional<uint64_t> Result = *ABI.alignment(Type, AlignmentCache);
    revng_assert(Result.has_value());
    if (ABI.PackStackArguments())
      return *Result;

    return std::max(*Result, ABI.MinimumStackArgumentSize());
  }
};

/// Whether \p CABI, laid out by \p ABI, passes and returns values where
/// \p Raw does: the registers the ABI deduces from those of \p Raw, each at
/// least as wide, every field of its stack arguments inside a stack argument,
/// and the same final stack offset if it returns. A conversion that fails this would give the
/// function a C prototype that means something else, so it is not made.
static bool layoutMatches(const abi::Definition &ABI,
                          const model::RawFunctionDefinition &Raw,
                          const model::CABIFunctionDefinition &CABI,
                          bool UseSoftRegisterStateDeductions,
                          std::string &Reason) {
  using RegisterSet = abi::Definition::RegisterSet;
  auto Deduce = [&](RegisterSet Set, bool Arguments) -> std::optional<RegisterSet> {
    if (not UseSoftRegisterStateDeductions)
      return Arguments ? ABI.enforceArgumentRegisterState(std::move(Set)) :
                         ABI.enforceReturnValueRegisterState(std::move(Set));
    return Arguments ? ABI.tryDeducingArgumentRegisterState(std::move(Set)) :
                       ABI.tryDeducingReturnValueRegisterState(std::move(Set));
  };

  auto Compare = [&](const auto &RawRegisters,
                     llvm::ArrayRef<model::Register::Portion> Laid,
                     bool Arguments) {
    llvm::StringRef What = Arguments ? "argument" : "return value";
    RegisterSet Locations;
    for (const model::NamedTypedRegister &Register : RawRegisters)
      Locations.insert(Register.Location());
    auto Expected = Deduce(std::move(Locations), Arguments);
    if (not Expected.has_value()) {
      Reason = (What + " registers cannot be deduced").str();
      return false;
    }

    std::map<model::Register::Values, uint64_t> Widths;
    for (const model::Register::Portion &Portion : Laid)
      Widths[Portion.Register] = std::max(Widths[Portion.Register],
                                          Portion.StartOffset + Portion.Size);

    for (model::Register::Values Register : *Expected) {
      if (not Widths.contains(Register)) {
        Reason = (What + " register " + model::Register::getName(Register)
                  + " is not used by the C prototype")
                   .str();
        return false;
      }
    }
    for (const auto &[Register, Width] : Widths) {
      if (not Expected->contains(Register)) {
        Reason = ("C prototype uses " + model::Register::getName(Register)
                  + ", not an " + What + " register")
                   .str();
        return false;
      }
    }
    for (const model::NamedTypedRegister &Register : RawRegisters) {
      // Deduction may leave out a register the raw prototype has
      auto It = Widths.find(Register.Location());
      if (It == Widths.end()) {
        Reason = (What + " register "
                  + model::Register::getName(Register.Location())
                  + " is not used by the C prototype")
                   .str();
        return false;
      }
      if (It->second < *Register.Type()->size()) {
        Reason = (What + " register "
                  + model::Register::getName(Register.Location())
                  + " is narrower in the C prototype")
                   .str();
        return false;
      }
    }
    return true;
  };

  UsedRegisters Used = usedRegisters(CABI);
  if (not Compare(Raw.Arguments(), Used.Arguments, true))
    return false;
  if (not Compare(Raw.ReturnValues(), Used.ReturnValues, false))
    return false;

  Layout Laid = Layout::make(CABI);
  llvm::SmallVector<std::pair<uint64_t, uint64_t>> Spans;
  for (const Layout::Argument &Argument : Laid.Arguments)
    if (Argument.Stack.has_value())
      Spans.emplace_back(Argument.Stack->Offset,
                         Argument.Stack->Offset + Argument.Stack->Size);

  if (const auto *Stack = Raw.stackArgumentsType()) {
    for (const model::StructField &Field : Stack->Fields()) {
      // The bytes some ABIs reserve for the register arguments are not
      // arguments.
      uint64_t End = Field.Offset() + *Field.Type()->size();
      uint64_t Begin = std::max(Field.Offset(), ABI.UnusedStackArgumentBytes());
      if (Begin >= End)
        continue;
      auto Covers = [&](const auto &Span) {
        return Span.first <= Begin and End <= Span.second;
      };
      if (not llvm::any_of(Spans, Covers)) {
        Reason = "stack bytes " + std::to_string(Begin) + " to "
                 + std::to_string(End)
                 + " are in no stack argument of the C prototype";
        return false;
      }
    }
  } else if (not Spans.empty()) {
    Reason = "C prototype has stack arguments and the raw one has none";
    return false;
  }

  // A final stack offset of 0 is that of a function that does not return
  // through a `ret`, after whose calls nothing runs.
  if (Raw.FinalStackOffset() != 0
      and finalStackOffset(CABI) != Raw.FinalStackOffset()) {
    Reason = "final stack offset " + std::to_string(finalStackOffset(CABI))
             + " instead of " + std::to_string(Raw.FinalStackOffset());
    return false;
  }

  return true;
}

std::optional<model::UpcastableType>
tryMakeCABIFunction(const model::RawFunctionDefinition &FunctionType,
                    TupleTree<model::Binary> &Binary,
                    std::optional<model::ABI::Values> MaybeABI,
                    bool UseSoftRegisterStateDeductions) {
  if (!MaybeABI.has_value())
    MaybeABI = Binary->DefaultABI();

  revng_log(Log,
            "Converting a `RawFunctionDefinition` to "
            "`CABIFunctionDefinition`.");
  revng_log(Log, "ABI: " << model::ABI::getName(MaybeABI.value()).str());
  revng_log(Log, "Original Type:\n" << toString(FunctionType));
  if (auto *StackType = FunctionType.stackArgumentsType())
    revng_log(Log, "Stack is:\n" << toString(*StackType));
  LoggerIndent Indentation(Log);

  const abi::Definition &ABI = abi::Definition::get(*MaybeABI);
  if (!ABI.isPreliminarilyCompatibleWith(FunctionType)) {
    revng_log(Log,
              "FAIL: the function is not compatible with `"
                << model::ABI::getName(ABI.ABI()) << "`.");
    return std::nullopt;
  }

  ToCABIConverter Converter(ABI, *Binary, UseSoftRegisterStateDeductions);
  std::optional Converted = Converter.tryConvert(FunctionType);
  if (!Converted.has_value())
    return std::nullopt;

  // The conversion was successful, a new `CABIFunctionDefinition` can now be
  // created,
  auto &&[Definition, Type] = Binary->makeCABIFunctionDefinition();
  revng_assert(Definition.ID() != 0);
  model::copyMetadata(Definition, FunctionType);
  Definition.ABI() = ABI.ABI();

  // And filled in with the argument information.
  auto Arguments = llvm::concat<model::Argument>(Converted->RegisterArguments,
                                                 Converted->StackArguments);
  for (auto &Argument : Arguments)
    Definition.Arguments().insert(std::move(Argument));
  Definition.ReturnType() = Converted->ReturnValueType;

  revng_log(Log, "Conversion successful:\n" << toString(Definition));

  std::string Reason;
  if (not layoutMatches(ABI,
                        withEveryPosition(ABI, FunctionType),
                        Definition,
                        UseSoftRegisterStateDeductions,
                        Reason)) {
    revng_log(Log, "Rejected, the layout does not match: " << Reason);
    revng_log(RejectLog, "ID " << FunctionType.ID() << ": " << Reason);
    Binary->TypeDefinitions().erase(Definition.key());
    return std::nullopt;
  }

  // Since CABI-FT only have one field for return value comments - we have no
  // choice but to resort to concatenation in order to preserve as much
  // information as possible.
  for (model::NamedTypedRegister ReturnValue : FunctionType.ReturnValues()) {
    if (!ReturnValue.Comment().empty()) {
      if (!Definition.ReturnValueComment().empty())
        Definition.ReturnValueComment() += '\n';
      model::Register::Values RVL = ReturnValue.Location();
      Definition.ReturnValueComment() += model::Register::getRegisterName(RVL);
      Definition.ReturnValueComment() += ": ";
      Definition.ReturnValueComment() += ReturnValue.Comment();
    }
  }

  return std::move(Type);
}

std::optional<model::UpcastableType>
tryConvertToCABI(const model::RawFunctionDefinition &FunctionType,
                 TupleTree<model::Binary> &Binary,
                 std::optional<model::ABI::Values> MaybeABI,
                 bool UseSoftRegisterStateDeductions) {
  auto Type = tryMakeCABIFunction(FunctionType,
                                  Binary,
                                  MaybeABI,
                                  UseSoftRegisterStateDeductions);
  if (not Type)
    return std::nullopt;

  // To finish up the conversion, remove all the references to the old type by
  // carefully replacing them with references to the new one.
  model::TypeDefinition::Key Old = FunctionType.key();
  replaceTypeDefinition(Old, **Type, Binary);

  // And don't forget to remove the old type.
  Binary->TypeDefinitions().erase(Old);

  return Type;
}

using TCC = ToCABIConverter;
/// The C type of a value \p Register holds with type \p Type, or
/// `std::nullopt` if there is none.
///
/// A C argument or return value is placed in a vector register only if its
/// type is a floating point one, so a value detect-abi found in one, typed as
/// generic, is a `float` or a `double` of its size. A wider value there, such
/// as a vector, has no C type the ABI places in a single vector register.
static std::optional<model::UpcastableType>
typeIn(model::Register::Values Register, const model::UpcastableType &Type) {
  if (model::Register::getPrimitiveKind(Register) != model::PrimitiveKind::Float)
    return Type.copy();

  if (Type->isFloatPrimitive())
    return Type.copy();

  std::optional<uint64_t> Size = Type->size();
  if (Type->isGenericPrimitive() and Size.has_value()
      and (*Size == 4 or *Size == 8))
    return model::PrimitiveType::makeFloat(*Size);

  revng_log(Log,
            "A value in " << model::Register::getName(Register).str()
                          << " has no C type placed in that register.");
  return std::nullopt;
}

std::optional<llvm::SmallVector<model::Argument, 8>>
TCC::tryConvertingRegisterArguments(RFTArguments Registers) {
  // Rely onto the register state deduction to make sure no "holes" are
  // present in-between the argument registers.
  auto Unwrap = std::views::transform([](const model::NamedTypedRegister &R) {
    return R.Location();
  });
  auto Deduced = Registers | Unwrap | revng::to<abi::Definition::RegisterSet>();

  if (!UseSoftRegisterStateDeductions)
    Deduced = ABI.enforceArgumentRegisterState(std::move(Deduced));
  else if (auto R = ABI.tryDeducingArgumentRegisterState(std::move(Deduced)))
    Deduced = *R;
  else
    return std::nullopt;

  // But just knowing which registers we need is not sufficient, we also have to
  // order them properly.
  auto Ordered = ABI.sortArguments(std::move(Deduced));

  llvm::SmallVector<model::Argument, 8> Result;
  for (model::Register::Values Register : Ordered) {
    auto CurrentRegisterIterator = Registers.find(Register);
    if (CurrentRegisterIterator != Registers.end()) {
      revng_assert(!CurrentRegisterIterator->Type().isEmpty());
      if (not canRepresentArgument(ABI, *CurrentRegisterIterator->Type())) {
        revng_log(Log,
                  "FAIL: the argument in `"
                    << model::Register::getRegisterName(Register)
                    << "` cannot be represented under `"
                    << model::ABI::getName(ABI.ABI())
                    << "`, whose floating point strategy is `Ignored`.");
        return std::nullopt;
      }

      // If the current register is confirmed to be in use, convert it into
      // an argument while preserving its type and metadata.
      model::Argument &Current = Result.emplace_back();
      Current.Name() = CurrentRegisterIterator->Name();

      revng_assert(!CurrentRegisterIterator->Type().isEmpty());
      auto Type = typeIn(Register, CurrentRegisterIterator->Type());
      if (not Type.has_value())
        return std::nullopt;
      Current.Type() = std::move(*Type);
    } else {
      // This register is unused but we still have to create an argument
      // for it. Otherwise the resulting function will be semantically different
      // from the input one.
      //
      // Also, if the indicator for this "hole" is not preserved, there will be
      // no way to recreate it at any point in the future, when it's being
      // converted back to the representation similar to original (e.g. when
      // producing the `Layout` for this function).
      using Primitive = model::PrimitiveType;
      auto Type = typeIn(Register, Primitive::makeGeneric(Register));
      if (not Type.has_value())
        Type = Primitive::makeFloat(8);
      Result.emplace_back().Type() = std::move(*Type);
    }
  }

  // Rewrite all the indices to make sure they are consistent.
  for (auto Pair : llvm::enumerate(Result))
    Pair.value().Index() = Pair.index();

  return Result;
}

struct ArgumentProperties {
  uint64_t Offset = 0;
  uint64_t Size = 0;
  uint64_t Alignment = 0;
};

/// \note: if `Previous` is `std::nullopt`, it means this is the first argument.
static bool verifyAlignment(const abi::Definition &ABI,
                            const ArgumentProperties &Current,
                            const std::optional<ArgumentProperties> &Previous) {
  revng_log(Log,
            "Attempting to verify alignment for an argument with size "
              << Current.Size << " (aligned at " << Current.Alignment
              << " bytes) at offset " << Current.Offset << ".");
  if (Previous.has_value()) {
    revng_log(Log,
              "The previous argument is "
                << Previous->Size << " bytes (aligned at "
                << Previous->Alignment << " bytes) at offset "
                << Previous->Offset << ".");
  } else {
    revng_log(Log, "This is the first non-register argument.");
  }

  if (Current.Offset % Current.Alignment != 0) {
    revng_log(Log, "Error: Argument is not correctly aligned.");
    return false;
  }

  return true;
}

template<model::AnyType ModelType>
bool canBeNext(ArgumentDistributor &Distributor,
               const ModelType &CurrentType,
               const ArgumentProperties &Current,
               const std::optional<ArgumentProperties> &Previous) {
  const abi::Definition &ABI = Distributor.ABI;

  revng_log(Log,
            "Checking whether the argument #"
              << Distributor.ArgumentIndex << " can be slotted right in.\n"
              << "Currently " << Distributor.UsedGeneralPurposeRegisterCount
              << " general purpose and " << Distributor.UsedFloatRegisterCount
              << " float registers are in use.");

  if (!verifyAlignment(ABI, Current, Previous))
    return false;

  // We want to ensure the distributor does not change on a failed argument.
  // The easiest way to do that is to work on a copy.
  ArgumentDistributor LocalDistributor = Distributor;

  for (const auto &Distributed : LocalDistributor.nextArgument(CurrentType)) {
    if (Distributed.RepresentsPadding)
      continue; // Skip padding.

    if (!Distributed.Registers.empty()) {
      // TODO: we might want to consider filling such holes manually, either
      //       here or in a different analysis.
      revng_log(Log,
                "Error: Because there are still available registers, "
                "an argument cannot just be added as is - resulting CFT would "
                "not be compatible with the original function.");
      return false;
    }
    if (Distributed.SizeOnStack == 0) {
      revng_log(Log,
                "Something went very wrong: an argument uses neither registers "
                "nor stack.");
      return false;
    }

    if (Distributed.OffsetOnStack != Current.Offset) {
      revng_log(Log,
                "Because the stack position wouldn't match due to holes in "
                "the stack, an argument cannot just be added as is - resulting "
                "CFT would not be compatible. Expected offset is "
                  << Current.Offset << " but distributor reports "
                  << Distributed.OffsetOnStack << " instead.");
      return false;
    }

    // The distribution succeeded, apply the distributor
    std::swap(LocalDistributor, Distributor);
  }

  return true;
}

std::optional<llvm::SmallVector<model::Argument, 8>>
TCC::tryConvertingStackArguments(const model::UpcastableType &StackStruct,
                                 ArgumentDistributor Distributor) {
  if (StackStruct.isEmpty()) {
    // If there is no type, it means that the importer responsible for this
    // function didn't detect any stack arguments and avoided creating
    // a new empty type.
    return llvm::SmallVector<model::Argument, 8>{};
  }
  auto &Stack = StackStruct->toStruct();

  // Laying the arguments out needs their alignment: without it, leave the
  // function raw
  if (not ABI.hasKnownAlignment(Stack, AlignmentCache)) {
    revng_log(Log, "The alignment of the stack arguments is not known.");
    return std::nullopt;
  }

  // Data layout analysis can merge what the callee reads and its callers write
  // on the stack into a union at the start of the area, with one struct of the
  // whole area for each. When every struct has fields of the same sizes at the
  // same offsets they describe the same arguments: take the first.
  if (Stack.Fields().size() == 1 and Stack.Fields().begin()->Offset() == 0) {
    if (const auto *Union = Stack.Fields().begin()->Type()->getUnion()) {
      auto Layout = [&](const model::UpcastableType &Type) {
        std::optional<llvm::SmallVector<std::pair<uint64_t, uint64_t>, 4>>
          Result;
        const auto *Struct = Type->getStruct();
        if (Struct == nullptr or Struct->Size() != Stack.Size())
          return Result;
        Result.emplace();
        for (const model::StructField &Field : Struct->Fields())
          Result->emplace_back(Field.Offset(), *Field.Type()->size());
        return Result;
      };
      const auto &First = Union->Fields().begin()->Type();
      auto FirstLayout = Layout(First);
      auto SameLayout = [&](const model::UnionField &Member) {
        return Layout(Member.Type()) == FirstLayout;
      };
      if (FirstLayout.has_value()
          and llvm::all_of(Union->Fields(), SameLayout)) {
        revng_log(Log,
                  "The stack arguments are a union of structs with the same "
                  "layout, taking the first");
        return tryConvertingStackArguments(First, std::move(Distributor));
      }
    }
  }

  // The area some ABIs reserve at the top of the stack for the register
  // arguments belongs to the callee, which may spill registers there. A stack
  // area that ends inside it holds no arguments.
  if (ABI.UnusedStackArgumentBytes() != 0
      and Stack.Size() <= ABI.UnusedStackArgumentBytes()) {
    revng_log(Log,
              "The stack area is inside the part reserved for register "
              "arguments: there are no stack arguments.");
    return llvm::SmallVector<model::Argument, 8>{};
  }

  uint64_t StackSize = paddedSizeOnStack(Stack.Size(),
                                         adjustedAlignment(Stack));

  // If the struct is empty, it indicates that there are no stack arguments.
  if (Stack.Size() == 0) {
    revng_assert(Stack.Fields().empty());
    return llvm::SmallVector<model::Argument, 8>{};
  }

  llvm::SmallVector<model::Argument, 8> Result;
  uint64_t InitialIndexOffset = Distributor.ArgumentIndex;

  // Without fields, as when data layout analysis has not typed the area, the
  // arguments still follow from its size under ABIs that reserve an area for
  // the register arguments and pass every argument in a single stack slot:
  // one argument for each slot past the reserved area, as wide as the bytes
  // the area covers in it
  bool OneSlotPerArgument = ABI.MaximumGPRsPerScalarArgument() == 1
                            and ABI.MaximumGPRsPerAggregateArgument() == 1;
  if (Stack.Fields().empty() and ABI.UnusedStackArgumentBytes() != 0
      and OneSlotPerArgument and not StackStruct->isTypedef()
      and not model::hasMetadata(Stack)) {
    revng_log(Log, "Stack struct has no fields, one argument per slot.");
    uint64_t Slot = ABI.getPointerSize();
    std::optional<ArgumentProperties> Previous;
    for (uint64_t Offset = ABI.UnusedStackArgumentBytes();
         Offset < Stack.Size();
         Offset += Slot) {
      uint64_t Size = llvm::PowerOf2Ceil(std::min(Slot, Stack.Size() - Offset));
      model::UpcastableType Type = model::PrimitiveType::makeGeneric(Size);
      ArgumentProperties Current = { .Offset = Offset,
                                     .Size = Size,
                                     .Alignment = adjustedAlignment(*Type) };
      if (not canBeNext(Distributor, *Type, Current, Previous))
        return std::nullopt;

      model::Argument &New = Result.emplace_back();
      New.Index() = Distributor.ArgumentIndex - 1;
      New.Type() = std::move(Type);
      Previous = Current;
    }
    return Result;
  }

  if (!StackStruct->isTypedef() && !model::hasMetadata(Stack)) {
    // NOTE: Only proceed with trying to "split" the stack struct up if it has
    //       no metadata attached: as in, it doesn't have a user-defined
    //       `Name` or a `Comment` or any other fields we'll mark as
    //       metadata in the future.

    if (Stack.Fields().empty())
      revng_log(Log, "Stack struct has no fields.");

    // If none of our unrolling attempts work and we have to fall back onto
    // the full struct distribution, we'd need a "fresh" distributor, so make
    // a copy of one now.
    ArgumentDistributor BackupDistributor = Distributor;

    std::optional<ArgumentProperties> PreviousArgumentProperties = std::nullopt;

    // Keeping this as a remaining argument range allows us to keep its value
    // even when the loop is aborted (which happens when we meet an argument
    // we cannot just convert "as is").
    auto RemainingRange = std::ranges::subrange(Stack.Fields().begin(),
                                                Stack.Fields().end());

    // Some ABIs require the stack arguments to start at an offset (usually 4
    // words, enough space to put all the register arguments). This branch
    // handles that by adjusting the `RemainingRange` to account for it.
    if (auto SkippedBytes = ABI.UnusedStackArgumentBytes()) {
      revng_assert(SkippedBytes % ABI.getPointerSize() == 0);

      auto Iterator = Stack.Fields().find(SkippedBytes);
      if (Iterator == Stack.Fields().end()) {
        revng_log(Log,
                  "Area at the top of the stack dedicated for storing "
                  "registers seems malformed (as in, there is no field for "
                  "the *actual* first stack argument), abort the conversion.");
        return std::nullopt;
      }

      revng_log(Log,
                "Skipping some fields because they fall into an reserved part "
                "of the stack.");

      RemainingRange = std::ranges::subrange(Iterator, Stack.Fields().end());

      if (Iterator != Stack.Fields().begin()) {
        auto Previous = std::prev(Iterator);
        PreviousArgumentProperties = ArgumentProperties{
          .Offset = Previous->Offset(),
          .Size = *Previous->Type()->size(),
          .Alignment = adjustedAlignment(*Previous->Type())
        };
      }
    }

    while (not RemainingRange.empty()) {
      const auto &CurrentArgument = *RemainingRange.begin();
      if (not canRepresentArgument(ABI, *CurrentArgument.Type())) {
        revng_log(Log,
                  "FAIL: the stack argument of type `"
                    << CurrentArgument.Type()->toString()
                    << "` cannot be represented under `"
                    << model::ABI::getName(ABI.ABI())
                    << "`, whose floating point strategy is `Ignored`.");
        return std::nullopt;
      }

      ArgumentProperties CurrentArgumentProperties = {
        .Offset = CurrentArgument.Offset(),
        .Size = *CurrentArgument.Type()->size(),
        .Alignment = adjustedAlignment(*CurrentArgument.Type())
      };

      if (!canBeNext(Distributor,
                     *CurrentArgument.Type(),
                     CurrentArgumentProperties,
                     PreviousArgumentProperties)) {
        // We met a argument we cannot just "add" as is.
        break;
      }

      // Create the argument from this field.
      model::Argument &New = Result.emplace_back();
      model::copyMetadata(New, CurrentArgument);
      New.Index() = Distributor.ArgumentIndex - 1;
      New.Type() = CurrentArgument.Type();

      PreviousArgumentProperties = CurrentArgumentProperties;
      RemainingRange = std::ranges::subrange(std::next(RemainingRange.begin()),
                                             Stack.Fields().end());
    }

    if (PreviousArgumentProperties.has_value()) {
      // Having previous argument property set means that we successfully
      // distributed at least one argument, but it doesn't mean we have handled
      // all of them.
      //
      // So that's exactly what we need to check for now.

      auto [PreviousOffset,
            PreviousSize,
            PreviousAlignment] = *PreviousArgumentProperties;
      uint64_t StartingOffset = PreviousOffset
                                + paddedSizeOnStack(PreviousSize,
                                                    PreviousAlignment);

      uint64_t CurrentAlignment = ABI.MinimumStackArgumentSize();
      if (not RemainingRange.empty())
        CurrentAlignment = adjustedAlignment(*RemainingRange.begin()->Type());
      StartingOffset = llvm::alignToPowerOf2(StartingOffset, CurrentAlignment);

      if (StartingOffset < Stack.Size()) {
        // We still have unhandled data at the end of the stack,
        // try to pack them into a struct and see if such a struct would
        // make any sense.
        revng_log(Log,
                  "Some fields were converted successfully, try to slot in the "
                  "rest as a struct.");

        if (not RemainingRange.empty()
            and RemainingRange.begin()->Offset() != StartingOffset) {
          revng_log(Log,
                    "The remaining arguments do not start where they would "
                    "be distributed (a hole in the stack), so they cannot be "
                    "packed into a struct without changing the layout.");

        } else {
          model::StructDefinition RemainingArgs;
          RemainingArgs.Size() = Stack.Size() - StartingOffset;
          for (const auto &Field : RemainingRange) {
            model::StructField Copy = Field;
            revng_assert(Copy.Offset() >= StartingOffset);
            Copy.Offset() -= StartingOffset;
            RemainingArgs.Fields().emplace(std::move(Copy));
          }

          ArgumentProperties RemainingProperties = {
            .Offset = StartingOffset,
            .Size = RemainingArgs.Size(),
            .Alignment = adjustedAlignment(RemainingArgs)
          };

          const auto &PAS = PreviousArgumentProperties;
          if (canBeNext(Distributor, RemainingArgs, RemainingProperties, PAS)) {
            revng_log(Log, "Struct for the remaining arguments worked.");
            model::Argument &New = Result.emplace_back();
            New.Index() = Distributor.ArgumentIndex - 1;

            auto &RA = RemainingArgs;
            New.Type() = Bucket.makeStructDefinition(std::move(RA)).second;

            return Result;
          }
        }
      } else {
        if (StartingOffset != Stack.Size()) {
          revng_log(Log,
                    "WARNING: The struct ending point does not match the "
                    "expected alignment ("
                      << StartingOffset << " is expected, but " << Stack.Size()
                      << " was found).\n"
                      << "Note that this is not necessarily a problem on its "
                         "own, but it might be an indication that we're "
                         "mishandling something, so proceed with caution.");
        }

        // All good, all the arguments make sense!
        return Result;
      }
    }

    // Reaching this far means that we couldn't do much and that our best bet is
    // to try and use the entire stack struct as a single argument.
    //
    // Note that any distribution attempts we made before this should be
    // discarded before we proceed. And the easiest way to do that is to restore
    // the distributor from the backup created earlier.
    std::swap(BackupDistributor, Distributor);
    Result = {};
  }

  if (ABI.UnusedStackArgumentBytes()) {
    revng_log(Log,
              "Attaching the whole stack as a single struct is not supported "
              "under the ABIs that require a part of it to be stripped "
              "(see `UnusedStackArgumentBytes` within a given ABI definition "
              "for more information).");
    // TODO: We might be able to strip just the problem bytes from the top,
    //       but abort the entire conversion for now.
    return std::nullopt;
  }

  if (not canRepresentArgument(ABI, *StackStruct)) {
    revng_log(Log,
              "FAIL: the stack arguments of type `"
                << StackStruct->toString() << "` cannot be represented under `"
                << model::ABI::getName(ABI.ABI())
                << "`, whose floating point strategy is `Ignored`.");
    return std::nullopt;
  }

  ArgumentProperties FullStackProperties = {
    .Offset = 0, .Size = Stack.Size(), .Alignment = adjustedAlignment(Stack)
  };

  if (!canBeNext(Distributor,
                 *StackStruct,
                 FullStackProperties,
                 std::nullopt)) {
    // Nope, stack struct didn't work either. There's nothing else we can do.
    // Just report that this function cannot be converted.
    return std::nullopt;
  }

  revng_log(Log,
            "Adding the whole stack as a single argument is the best we can "
            "do.");
  model::Argument New;
  New.Type() = StackStruct.copy();
  New.Index() = InitialIndexOffset;

  return { { New } };
}

std::optional<model::UpcastableType>
TCC::tryConvertingReturnValue(RFTReturnValues Registers) {
  if (Registers.size() == 0) {
    // The function doesn't return anything.
    return model::UpcastableType{};
  }

  // We only convert register-based return values: those that are returned using
  // a pointer to memory readied by the callee are technically fine without any
  // intervention (they are just `void` functions that modify some object passed
  // into them with a pointer.
  //
  // We might want to handle this in a different way under some architectures
  // (i.e. ARM64 because it uses a separate `PointerToCopyLocation` register),
  // but for now the dumb approach should suffice.

  auto Unwrap = std::views::transform([](const model::NamedTypedRegister &R) {
    return R.Location();
  });
  auto Deduced = Registers | Unwrap | revng::to<abi::Definition::RegisterSet>();

  if (!UseSoftRegisterStateDeductions)
    Deduced = ABI.enforceReturnValueRegisterState(std::move(Deduced));
  else if (auto R = ABI.tryDeducingReturnValueRegisterState(std::move(Deduced)))
    Deduced = *R;
  else
    return std::nullopt;

  auto Ordered = ABI.sortReturnValues(std::move(Deduced));

  if (Ordered.size() == 1) {
    if (auto Iter = Registers.find(*Ordered.begin()); Iter != Registers.end()) {
      // Before triggering the strategy logic, attempt to refine the type
      // (a 64-bit generic in zmm0 is to be treated as `double`).
      if (auto R = refineGenericType(ABI, *Ordered.begin(), *Iter->Type())) {
        if (not canRepresentReturnValue(ABI, **R)) {
          revng_log(Log,
                    "FAIL: the return value in `"
                      << model::Register::getRegisterName(*Ordered.begin())
                      << "` cannot be represented under `"
                      << model::ABI::getName(ABI.ABI())
                      << "`, whose floating point strategy is `Ignored`.");
          return std::nullopt;
        }

        return R;
      }

      // Only one register is used, just return its type.
      return typeIn(Iter->Location(), Iter->Type());
    } else {
      // One register is used but its type cannot be obtained.
      // Create a register sized return type instead.
      model::Register::Values Register = *Ordered.begin();
      if (model::Register::getPrimitiveKind(Register)
          == model::PrimitiveKind::Float)
        return typeIn(Register, model::PrimitiveType::makeGeneric(Register));
      return model::PrimitiveType::make(Register);
    }
  } else {
    // Multiple registers, it's either a struct or a big scalar.

    // Both are built of general purpose registers only.
    for (model::Register::Values Register : Ordered) {
      if (model::Register::getPrimitiveKind(Register)
          == model::PrimitiveKind::Float) {
        revng_log(Log,
                  "Return values in several registers, one of them a vector "
                  "register, are not supported.");
        return std::nullopt;
      }
    }

    // First, check if it can possibly be a struct.
    if (ABI.MaximumGPRsPerAggregateReturnValue() < Ordered.size()) {
      // It cannot be a struct, it's bigger than allowed.
      if (ABI.MaximumGPRsPerScalarReturnValue() < Ordered.size()) {
        // It cannot be a scalar either.
        revng_log(Log,
                  "No known return value type supports that many registers ("
                    << Ordered.size() << ") under "
                    << model::ABI::getName(ABI.ABI()) << ":\n");
        return std::nullopt;
      }

      // It's probably a scalar, replace its type with a fake one making sure
      // at least the size adds up.
      //
      // TODO: sadly this discards type information from the registers, look
      //       into preserving it at least partially.
      uint64_t PointerSize = model::ABI::getPointerSize(ABI.ABI());
      uint64_t PrimitiveSize = Ordered.size() * PointerSize;
      if (ABI.findIntegerType(PrimitiveSize) != nullptr) {
        return model::PrimitiveType::makeGeneric(PrimitiveSize);
      } else {
        revng_log(Log,
                  "The primitive return value ("
                    << Ordered.size() << " bytes) is not a valid scalar under "
                    << model::ABI::getName(ABI.ABI()) << ":\n");
        return std::nullopt;
      }
    } else {
      // It could be either a struct or a scalar, go the conservative route
      // and make a struct for it.
      auto &&[Definition, ReturnType] = Bucket.makeStructDefinition();
      for (model::Register::Values Register : Ordered) {
        // Make a separate field for each register.
        model::StructField Field;
        Field.Offset() = Definition.Size();

        // Take the type the register currently describes, if any.
        if (auto Iter = Registers.find(Register); Iter != Registers.end())
          Field.Type() = model::copyType(*Iter->Type());
        else
          Field.Type() = model::PrimitiveType::make(Register);

        // Before triggering the strategy logic, attempt to refine the type
        // (a 64-bit generic in zmm0 is to be treated as `double`).
        if (std::optional Refined = refineGenericType(ABI,
                                                      Register,
                                                      *Field.Type()))
          Field.Type() = std::move(*Refined);

        if (not canRepresentReturnValue(ABI, *Field.Type())) {
          revng_log(Log,
                    "FAIL: the return value in `"
                      << model::Register::getRegisterName(Register)
                      << "` cannot be represented under `"
                      << model::ABI::getName(ABI.ABI())
                      << "`, whose floating point strategy is `Ignored`.");
          return std::nullopt;
        }

        // TODO: ensure that the type is in fact naturally aligned

        std::optional<uint64_t> FieldSize = Field.Type()->size();
        revng_assert(FieldSize.has_value() && FieldSize.value() != 0);

        // Round the next offset based on the natural alignment.
        Definition
          .Size() = llvm::alignToPowerOf2(Definition.Size(),
                                          *ABI.alignment(*Field.Type()));

        // Insert the field
        Definition.Fields().insert(std::move(Field));

        // Update the total struct size: insert some padding if necessary.
        Definition.Size() += paddedSizeOnStack(FieldSize.value(),
                                               ABI.MinimumStackArgumentSize());
      }

      revng_assert(Definition.Size() != 0 && !Definition.Fields().empty());
      return std::move(ReturnType);
    }
  }
}

} // namespace abi::FunctionType

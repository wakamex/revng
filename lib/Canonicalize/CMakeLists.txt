#
# This file is distributed under the MIT License. See LICENSE.md for details.
#

revng_add_analyses_library_internal(
  revngCanonicalize
  ArithmeticToGEP.cpp
  ComputeAllocaLifetimeStart.cpp
  ExitSSAPass.cpp
  CoalesceCopiedAllocas.cpp
  DivisionFastPathsPass.cpp
  ExtractValueToGEP.cpp
  FloatFlagComparisonsPass.cpp
  FoldMagicDivisionPass.cpp
  FixPointerSize.cpp
  SplitStructPhis.cpp
  LegalizeIntegerWidthsPass.cpp
  LoopRewriteWithCanonicalIV.cpp
  PeepholeOptimizationPass.cpp
  RemoveConstantArrayReturnsPass.cpp
  RemoveLLVMAssumeCallsPass.cpp
  SimplifyComparisonsPass.cpp
  SimplifySwitchPass.cpp
  SplitExponentialDataflow.cpp
  SplitOverflowIntrinsicsPass.cpp
  SwitchToStatements.cpp
  ThreeWayComparisonsPass.cpp)

target_link_libraries(
  revngCanonicalize
  revngFunctionIsolation
  revngSupport
  revngABI
  revngLocalVariables
  revngModel
  revngPTML
  revngLift
  ${LLVM_LIBRARIES})

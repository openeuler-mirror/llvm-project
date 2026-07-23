//===- UniversalDataPrefetch.h - Universal Data Prefetching ---*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
/// \file
/// This file provides the interface for LLVM's Universal Data Prefetching Pass.
///
/// This pass inserts prefetch instructions based on ARM SPE (Statistical
/// Profiling Extension) load latency profile data. It supports three layers
/// of prefetch candidates:
///   - Layer 1: Loop-local loads (delinquent loads directly in a loop)
///   - Layer 2: Cross-function loads (delinquent loads in un-inlined callees
///              called from within a loop, handled via partial inlining)
///   - Layer 3: Call-chain loads (delinquent loads not in any loop, handled
///              via call-chain delay prefetching)
///
/// Two prefetch placement strategies are used:
///   - Direction B: Loop-based prefetch (prefetch N-th iteration ahead)
///   - Direction A: Call-chain delay prefetch (one-shot prefetch before call)
//===----------------------------------------------------------------------===//

#ifndef LLVM_TRANSFORMS_SCALAR_UNIVERSALDATAPREFETCH_H
#define LLVM_TRANSFORMS_SCALAR_UNIVERSALDATAPREFETCH_H

#include "llvm/IR/PassManager.h"

namespace llvm {

class Function;

/// An optimization pass inserting data prefetches based on SPE load latency
/// profile data.
class UniversalDataPrefetchPass : public PassInfoMixin<UniversalDataPrefetchPass> {
public:
  UniversalDataPrefetchPass() = default;

  /// Run the pass over the function.
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_UNIVERSALDATAPREFETCH_H

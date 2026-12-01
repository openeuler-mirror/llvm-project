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
class Module;

/// Reads the sample profile's load latency section and writes what it says
/// about each load onto the load itself, as `!load_prof` metadata.
///
/// Reaching a load's profile means naming its position in the function it was
/// written in and walking the inline stack that reached it, both of which are
/// keyed on line offsets and discriminators that the profile has to have named
/// the same way. Doing that once, here, leaves one implementation of that
/// keying rather than one per consumer, and it attaches the answer to the load
/// rather than leaving it to be recomputed from a debug location that inlining,
/// unrolling and vectorization go on to move.
class UniversalPrefetchAnnotationPass
    : public PassInfoMixin<UniversalPrefetchAnnotationPass> {
public:
  UniversalPrefetchAnnotationPass() = default;

  PreservedAnalyses run(Module &M, ModuleAnalysisManager &AM);
};

/// An optimization pass inserting data prefetches based on SPE load latency
/// profile data.
class UniversalDataPrefetchPass
    : public PassInfoMixin<UniversalDataPrefetchPass> {
public:
  UniversalDataPrefetchPass() = default;

  /// Run the pass over the function.
  PreservedAnalyses run(Function &F, FunctionAnalysisManager &AM);
};

} // end namespace llvm

#endif // LLVM_TRANSFORMS_SCALAR_UNIVERSALDATAPREFETCH_H

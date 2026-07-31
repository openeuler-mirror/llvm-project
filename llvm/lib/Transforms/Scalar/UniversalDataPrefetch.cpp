//===- UniversalDataPrefetch.cpp - Universal Data Prefetching Pass --------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the Universal Data Prefetching Pass.
//
// This pass inserts prefetch instructions based on ARM SPE load latency
// profile data (SecLoadProfile). It supports:
//
//   Layer 1: Loop-local loads (delinquent loads directly in a loop)
//   Layer 2: Cross-function loads (delinquent loads in un-inlined callees
//            called from within a loop, handled via partial inlining)
//   Layer 3: Call-chain loads (delinquent loads not in any loop, handled
//            via call-chain delay prefetching)
//
// Two prefetch placement strategies:
//   Direction B: Loop-based prefetch (prefetch N-th iteration ahead)
//   Direction A: Call-chain delay prefetch (one-shot prefetch before call)
//
//===----------------------------------------------------------------------===//

#include "llvm/Transforms/Scalar/UniversalDataPrefetch.h"
#include "llvm/InitializePasses.h"

#include "llvm/ADT/DepthFirstIterator.h"
#include "llvm/ADT/SmallSet.h"
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/CodeMetrics.h"
#include "llvm/Analysis/IVDescriptors.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/ProfileData/SampleProf.h"
#include "llvm/ProfileData/SampleProfReader.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/Utils.h"
#include "llvm/Transforms/Utils/Cloning.h"
#include "llvm/Transforms/Utils/LoopSimplify.h"
#include "llvm/Transforms/Utils/LoopUtils.h"
#include "llvm/Transforms/Utils/ScalarEvolutionExpander.h"

#include <algorithm>
#include <cmath>
#include <optional>
#include <vector>

#define DEBUG_TYPE "universal-prefetch"

using namespace llvm;
using namespace sampleprof;

// ============================================================================
// Command-line options
// ============================================================================

static cl::opt<unsigned>
    PrefetchMinLatency("prefetch-min-latency", cl::init(50), cl::Hidden,
                       cl::desc("Minimum load latency (cycles) to consider "
                                "for prefetch insertion"));

static cl::opt<float> PrefetchDistanceFactor(
    "prefetch-distance-factor", cl::init(1.5), cl::Hidden,
    cl::desc("K factor: distance = K * latency / iteration_time"));

static cl::opt<unsigned> PrefetchPartialInlineThreshold(
    "prefetch-partial-inline-threshold", cl::init(50), cl::Hidden,
    cl::desc("Max callee instruction count for partial inlining"));

static cl::opt<unsigned> PrefetchBudgetPerFunction(
    "prefetch-budget-per-function", cl::init(10), cl::Hidden,
    cl::desc("Maximum number of prefetch instructions per function"));

static cl::opt<unsigned> PrefetchCallChainMinInsns(
    "prefetch-call-chain-min-insns", cl::init(0), cl::Hidden,
    cl::desc("Min instructions between prefetch and load for Direction A "
             "(0 = use load latency from profile)"));

static cl::opt<bool> PrefetchVerboseDump(
    "prefetch-verbose-dump", cl::init(false), cl::Hidden,
    cl::desc("Dump detailed prefetch pass decisions to stderr"));

static cl::opt<std::string> PrefetchProfileFile(
    "prefetch-profile-file", cl::Hidden,
    cl::desc("Path to sample profile file with SecLoadProfile for "
             "universal prefetcher"));

static cl::opt<unsigned> PrefetchTopN(
    "prefetch-top-n", cl::init(0), cl::Hidden,
    cl::desc("Only prefetch the top N hottest cache miss loads (0=all)"));

static cl::opt<float> PrefetchIpcMultiplier(
    "prefetch-ipc-multiplier", cl::init(5.0f), cl::Hidden,
    cl::desc("IPC degradation multiplier for cloned instruction overhead "
             "in cost model (default 5.0)"));

static cl::opt<bool> PrefetchUseRingBuffer(
    "prefetch-use-ring-buffer", cl::init(true), cl::Hidden,
    cl::desc("Use ring buffer to eliminate clone load overhead for "
             "two-level indirect prefetch (b[a[i]] pattern). "
             "Replaces the original index load a[i] with an L1-cached "
             "ring buffer read, using a single ahead-load a[i+n] "
             "that the HW prefetcher can track as one stream."));

static cl::opt<unsigned> PrefetchRingBufferMinLatency(
    "prefetch-ring-buffer-min-latency", cl::init(30), cl::Hidden,
    cl::desc("Minimum index load latency (cycles) to use ring buffer. "
             "Below this, clone load is cheap (L1/L2) and ring buffer "
             "overhead is not worth it. Default 30 (L3 boundary)."));

static cl::opt<unsigned> PrefetchMaxIterationsAhead(
    "prefetch-max-iterations-ahead", cl::init(0), cl::Hidden,
    cl::desc("Maximum prefetch iterations ahead (0 = use TTI default). "
             "When > 0, overrides the target's MaxPrefetchIterationsAhead "
             "to allow larger prefetch distances for high-latency loads."));

// ============================================================================
// Statistics
// ============================================================================

STATISTIC(NumCandidatesTotal, "Total prefetch candidates identified");
STATISTIC(NumCandidatesLayer1, "Candidates from Layer 1 (loop-local)");
STATISTIC(NumCandidatesLayer2, "Candidates from Layer 2 (cross-function)");
STATISTIC(NumCandidatesLayer3, "Candidates from Layer 3 (call-chain)");
STATISTIC(NumPrefetchesDirB, "Prefetches inserted (Direction B, loop-based)");
STATISTIC(NumPrefetchesDirBIndirect, "Prefetches inserted (Direction B indirect)");
STATISTIC(NumPrefetchesDirA, "Prefetches inserted (Direction A, call-chain)");
STATISTIC(NumPartialInlined, "Partial inlining performed");
STATISTIC(NumRingBuffersUsed, "Ring buffers used for two-level indirect");
STATISTIC(NumSkippedProfit, "Candidates skipped by profitability check");
STATISTIC(NumSkippedBudget, "Candidates skipped by budget limit");
STATISTIC(NumSkippedSafety, "Candidates skipped by safety check");
STATISTIC(NumSkippedDistance, "Candidates skipped by distance check");
STATISTIC(NumLoopPromotion, "Prefetch promoted to outer loop");

// ============================================================================
// Data structures
// ============================================================================

namespace {

/// Describes which layer a prefetch candidate comes from.
enum class CandidateLayer { LoopLocal, CrossFunction, CallChain };

/// Describes the prefetch placement direction.
enum class PrefetchDirection { Skip, DirectionA, DirectionB, DirectionBIndirect };

/// A delinquent load identified as a prefetch candidate.
struct PrefetchCandidate {
  CandidateLayer Layer;
  LoadInst *Load;
  Function *CallerFunc;
  CallBase *CallSite = nullptr; // For Layer 2 and 3
  Loop *L = nullptr;            // For Layer 1 and 2
  LoadProfileEntry Profile;
  unsigned SliceSize = 0; // Number of instructions in address slice
};

/// Information about an indirect memory access pattern (e.g. b[a[i]]).
/// Stores the use-def chain from the loop induction variable to the
/// target load, enabling two-level prefetch generation.
struct IndirectAccessInfo {
  /// The loop induction variable PHI node.
  PHINode *IV = nullptr;
  /// Constant step of the induction variable.
  int64_t Step = 0;
  /// Whether the step is positive.
  bool PositiveStep = true;

  /// The intermediate index load (e.g. a[i] in b[a[i]]).
  LoadInst *IndexLoad = nullptr;

  /// Instructions from IV to IndexLoad (exclusive of both),
  /// in topological order (definitions before uses).
  /// E.g. [gep a, iv]
  SmallVector<Instruction *, 8> PreIndexInsts;

  /// Instructions from IndexLoad to TargetLoad (exclusive of both),
  /// in topological order.
  /// E.g. [mul idx 16, gep b, ...]
  SmallVector<Instruction *, 8> PostIndexInsts;

  /// Whether the analysis succeeded.
  bool Valid = false;
};

/// Placement decision for a candidate.
struct PlacementDecision {
  PrefetchDirection Dir = PrefetchDirection::Skip;
  Loop *TargetLoop = nullptr;
  unsigned Distance = 0; // Iterations ahead (Direction B) or 0 (Direction A)

  // For DirectionBIndirect: two-level prefetch distances
  unsigned IndexDistance = 0;  // k: index prefetch distance
  unsigned DataDistance = 0;   // k+n: data prefetch distance
  bool CanBoundCheck = true;   // Whether boundary check is possible
  IndirectAccessInfo Indirect;

  // For DirectionA and Layer 2 partial inlining: callee address slice info
  struct CalleeSliceData {
    SmallVector<Instruction *, 16> Slice; // topological order
    Argument *IVArg = nullptr;            // callee arg matching caller IV
    bool Safe = false;
  };
  std::optional<CalleeSliceData> CalleeSlice;
};

/// Module-level precomputed information about delinquent loads.
struct DelinquentInfo {
  DenseSet<Function *> FuncsWithDelinquentLoads;
  DenseMap<Function *, SmallVector<CallBase *, 4>> CalleeToCallers;
  DenseMap<Function *, unsigned> FuncInsns;
  bool Computed = false;
};

} // end anonymous namespace

// ============================================================================
// UniversalDataPrefetch implementation
// ============================================================================

namespace {

/// The core implementation class for universal data prefetching.
class UniversalDataPrefetch {
public:
  UniversalDataPrefetch(Function &F, AliasAnalysis *AA,
                        AssumptionCache *AC, DominatorTree *DT, LoopInfo *LI,
                        ScalarEvolution *SE, const TargetTransformInfo *TTI,
                        OptimizationRemarkEmitter *ORE,
                        SampleProfileReader *SampleReader)
      : F(F), AA(AA), AC(AC), DT(DT), LI(LI), SE(SE), TTI(TTI), ORE(ORE),
        SampleReader(SampleReader) {}

  bool run();

  // Module-level profile reader cache (loaded once per compilation)
  static SampleProfileReader *getOrCreateProfileReader(LLVMContext &Ctx);

private:
  Function &F;
  AliasAnalysis *AA;
  AssumptionCache *AC;
  DominatorTree *DT;
  LoopInfo *LI;
  ScalarEvolution *SE;
  const TargetTransformInfo *TTI;
  OptimizationRemarkEmitter *ORE;
  SampleProfileReader *SampleReader;

  // Module-level cached info
  static DelinquentInfo CachedInfo;
  static std::unique_ptr<SampleProfileReader> CachedProfileReader;
  static std::string CachedProfileFileName;

  // Budget tracking
  unsigned Budget = 0;

  // --- Phase 0: Precompute ---
  void precomputeDelinquentInfo();

  // --- Step 1: Candidate identification ---
  std::vector<PrefetchCandidate> identifyCandidates();

  // --- Step 2: Partial inlining for Layer 2 candidates ---
  bool performPartialInlining(PrefetchCandidate &C);
  bool shouldPartialInline(Function *Callee, CallBase *CB);
  bool analyzeCalleeSlice(Function *Callee, LoadInst *CalleeLoad,
                          CallBase *CB, Loop *L,
                          PlacementDecision::CalleeSliceData &Info);
  bool generatePartialInlinePrefetch(
      PrefetchCandidate &C,
      const PlacementDecision::CalleeSliceData &Info,
      Loop *L, unsigned Distance);

  // --- Step 3: Address slice extraction ---
  void extractAddressSlice(LoadInst *Load,
                           SmallVectorImpl<Instruction *> &Slice);

  // --- Step 4: Placement decision ---
  PlacementDecision findPlacement(PrefetchCandidate &C);
  bool analyzeIndirectAccess(PrefetchCandidate &C, IndirectAccessInfo &Info);

  // --- Step 5: Profitability ---
  bool isProfitable(const PrefetchCandidate &C, unsigned SliceSize,
                    const PlacementDecision &P);
  unsigned computeSliceCostTTI(const SmallVectorImpl<Instruction *> &Slice);

  // --- Step 6: Code generation ---
  bool generateCode(PrefetchCandidate &C, const PlacementDecision &P);
  bool generateIndirectPrefetchCode(PrefetchCandidate &C,
                                    const PlacementDecision &P);
  bool generateIndirectPrefetchCodeWithRingBuffer(
      PrefetchCandidate &C, const PlacementDecision &P);
  bool canUseRingBuffer(const PlacementDecision &P);

  // --- Helper functions ---
  const LoadProfileEntry *getLoadProfile(const Instruction *I);
  bool isDelinquentLoad(const Instruction *I);
  unsigned estimateIterationTime(Loop *L);
  unsigned estimateDistance(const PrefetchCandidate &C, unsigned IterTime);
  unsigned countInsnsBefore(Instruction *I);
  std::vector<LoadInst *> getDelinquentLoadsIn(Function *Callee);
};

DelinquentInfo UniversalDataPrefetch::CachedInfo;
std::unique_ptr<SampleProfileReader> UniversalDataPrefetch::CachedProfileReader;
std::string UniversalDataPrefetch::CachedProfileFileName;

SampleProfileReader *
UniversalDataPrefetch::getOrCreateProfileReader(LLVMContext &Ctx) {
  if (PrefetchProfileFile.empty())
    return nullptr;

  // Return cached reader if the same file was already loaded
  if (CachedProfileReader && CachedProfileFileName == PrefetchProfileFile)
    return CachedProfileReader.get();

  // Load the profile file
  auto FS = vfs::getRealFileSystem();
  auto ReaderOrErr =
      SampleProfileReader::create(PrefetchProfileFile, Ctx, *FS);
  if (std::error_code EC = ReaderOrErr.getError()) {
    LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Failed to load profile: "
                      << EC.message() << "\n");
    return nullptr;
  }
  CachedProfileReader = std::move(ReaderOrErr.get());
  CachedProfileFileName = PrefetchProfileFile;
  if (std::error_code EC = CachedProfileReader->read()) {
    LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Failed to read profile: "
                      << EC.message() << "\n");
    CachedProfileReader.reset();
    CachedProfileFileName.clear();
    return nullptr;
  }
  LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Loaded profile from "
                    << PrefetchProfileFile << "\n");
  return CachedProfileReader.get();
}

// ============================================================================
// Phase 0: Precompute module-level delinquent load info
// ============================================================================

void UniversalDataPrefetch::precomputeDelinquentInfo() {
  if (CachedInfo.Computed)
    return;

  LLVM_DEBUG(dbgs() << "[UniversalPrefetch] === Phase 0: Precompute ===\n");

  Module &M = *F.getParent();

  // Pass 1: Find functions containing delinquent loads
  for (Function &Func : M) {
    if (Func.isDeclaration() || Func.empty())
      continue;
    bool HasDelinquent = false;
    for (BasicBlock &BB : Func) {
      for (Instruction &I : BB) {
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          if (const LoadProfileEntry *LPE = getLoadProfile(LI)) {
            if (LPE->isDelinquent(PrefetchMinLatency)) {
              HasDelinquent = true;
              break;
            }
          }
        }
      }
      if (HasDelinquent)
        break;
    }
    if (HasDelinquent) {
      CachedInfo.FuncsWithDelinquentLoads.insert(&Func);
      // Count instructions in this function
      unsigned Count = 0;
      for (BasicBlock &BB : Func)
        Count += BB.size();
      CachedInfo.FuncInsns[&Func] = Count;
    }
  }

  // Pass 2: Find callers of delinquent functions
  for (Function &Func : M) {
    if (Func.isDeclaration() || Func.empty())
      continue;
    for (BasicBlock &BB : Func) {
      for (Instruction &I : BB) {
        if (auto *CB = dyn_cast<CallBase>(&I)) {
          Function *Callee = CB->getCalledFunction();
          if (Callee && CachedInfo.FuncsWithDelinquentLoads.count(Callee))
            CachedInfo.CalleeToCallers[Callee].push_back(CB);
        }
      }
    }
  }

  CachedInfo.Computed = true;

  LLVM_DEBUG({
    dbgs() << "  Module has " << CachedInfo.FuncsWithDelinquentLoads.size()
           << " functions with delinquent loads\n";
    dbgs() << "  CalleeToCallers map has "
           << CachedInfo.CalleeToCallers.size() << " entries\n";
  });
}

// ============================================================================
// Helper functions
// ============================================================================

const LoadProfileEntry *UniversalDataPrefetch::getLoadProfile(
    const Instruction *I) {
  if (!SampleReader)
    return nullptr;

  const DebugLoc &DL = I->getDebugLoc();
  if (!DL)
    return nullptr;

  const Function *Func = I->getFunction();
  if (!Func)
    return nullptr;

  const FunctionSamples *Samples = SampleReader->getSamplesFor(*Func);
  if (!Samples)
    return nullptr;

  const FunctionSamples *FS = Samples->findFunctionSamples(DL);
  if (!FS)
    return nullptr;

  uint32_t Off = FunctionSamples::getOffset(DL);
  uint32_t Dis = DL->getBaseDiscriminator();
  const LoadProfileEntry *LPE = FS->findLoadProfile(Off, Dis);

  // Fallback: if the inline-tree FunctionSamples doesn't have the LoadProfile
  // (because the writer only serializes top-level LoadProfiles), try looking
  // up the top-level FunctionSamples for the same function name.
  if (!LPE) {
    FunctionId FId = FS->getFunction();
    if (!FId.empty()) {
      auto It = SampleReader->getProfiles().find(FId);
      if (It != SampleReader->getProfiles().end() && &It->second != FS)
        LPE = It->second.findLoadProfile(Off, Dis);
    }
  }

  return LPE;
}

bool UniversalDataPrefetch::isDelinquentLoad(const Instruction *I) {
  if (!isa<LoadInst>(I))
    return false;
  const LoadProfileEntry *LPE = getLoadProfile(I);
  return LPE && LPE->isDelinquent(PrefetchMinLatency);
}

unsigned UniversalDataPrefetch::estimateIterationTime(Loop *L) {
  // Estimate iteration time as the weighted instruction count of the loop body.
  // The distance formula: distance = K * latency / iteration_time
  // where K (PrefetchDistanceFactor) implicitly accounts for IPC.
  // This is equivalent to the existing LoopDataPrefetch approach:
  //   ItersAhead = PrefetchDistance / LoopSize
  SmallPtrSet<const Value *, 16> EphValues;
  CodeMetrics Metrics;
  for (const auto BB : L->blocks())
    Metrics.analyzeBasicBlock(BB, *TTI, EphValues);

  if (!Metrics.NumInsts.isValid())
    return 0;

  unsigned LoopSize = *Metrics.NumInsts.getValue();
  if (!LoopSize)
    LoopSize = 1;

  LLVM_DEBUG(dbgs() << "    Loop " << L->getHeader()->getName()
                    << ": loop_size=" << LoopSize << "\n");

  return LoopSize;
}

unsigned UniversalDataPrefetch::estimateDistance(
    const PrefetchCandidate &C, unsigned IterTime) {
  if (IterTime == 0)
    return 0;
  // distance = K * latency / iteration_time
  float Latency = C.Profile.AvgLatency;
  unsigned Distance =
      (unsigned)std::ceil(PrefetchDistanceFactor * Latency / IterTime);
  return Distance;
}

std::vector<LoadInst *>
UniversalDataPrefetch::getDelinquentLoadsIn(Function *Callee) {
  std::vector<LoadInst *> Result;
  if (!Callee || Callee->isDeclaration() || Callee->empty())
    return Result;

  for (BasicBlock &BB : *Callee) {
    for (Instruction &I : BB) {
      if (auto *LI = dyn_cast<LoadInst>(&I)) {
        if (const LoadProfileEntry *LPE = getLoadProfile(LI)) {
          if (LPE->isDelinquent(PrefetchMinLatency))
            Result.push_back(LI);
        }
      }
    }
  }
  return Result;
}

unsigned UniversalDataPrefetch::countInsnsBefore(Instruction *I) {
  unsigned Count = 0;
  BasicBlock *BB = I->getParent();

  // Count instructions before I in the same block
  for (auto It = BB->begin(); &*It != I; ++It)
    ++Count;

  // Count instructions in all predecessor blocks that dominate this block
  // (simplified: just count all instructions in this function before this
  // point in DFS order from the entry block)
  // For a more accurate estimate, we would need to walk the dominator tree.
  // For now, this simple estimate is sufficient for Direction A.
  return Count;
}

// ============================================================================
// Step 1: Candidate identification
// ============================================================================

std::vector<PrefetchCandidate> UniversalDataPrefetch::identifyCandidates() {
  std::vector<PrefetchCandidate> Candidates;

  LLVM_DEBUG(dbgs() << "[UniversalPrefetch] === Step 1: Candidate "
                       "Identification ===\n"
                    << "  Function: " << F.getName() << "\n");

  // --- Layer 1: Loop-local loads ---
  // Skip loads in epilogue/remainder blocks created by loop unrolling.
  // Epilogue blocks are in the loop's block list but are not dominated by
  // the loop latch (they execute after the main loop body exits).
  // We identify them by checking if the block is the loop header or is
  // dominated by a block that is in the loop's main body.
  // Simple heuristic: a load in the main loop body has its block dominated
  // by the loop header AND the block is not an exit/epilogue block.
  // We use DT->dominates(header, load_block) which is true for both main
  // body and epilogue. To distinguish, we check if the block has a
  // predecessor that is the loop latch (main body) vs coming from outside
  // (epilogue). Actually, the simplest correct check: epilogue blocks are
  // NOT reachable from the loop header through the loop back-edge.
  // 
  // Even simpler: just process ALL loads in the loop, but deduplicate by
  // (Loop, DebugLoc, BasicBlock) to avoid processing the same instruction
  // twice. Different loads with the same DebugLoc in DIFFERENT blocks
  // (main loop vs epilogue) will be processed — but the epilogue load's
  // dependency chain may reference main loop instructions, causing
  // dominator issues. So we still need to skip epilogue loads.
  //
  // Final approach: process all loads in the loop body, but skip loads
  // whose block is not dominated by ALL loop latches. This correctly
  // excludes epilogue blocks.
  SmallPtrSet<BasicBlock *, 8> LoopBodyBlocks;
  for (Loop *TopLoop : LI->getTopLevelLoops()) {
    for (Loop *L : depth_first(TopLoop)) {
      // Collect blocks that are in the main loop body: reachable from
      // header through the loop structure, excluding exit/epilogue blocks.
      SmallVector<BasicBlock *, 8> Latches;
      L->getLoopLatches(Latches);
      // A block is in the main loop body if it's dominated by the header
      // AND it can be reached from at least one latch.
      // Simpler: just use all blocks in L->blocks() — they are all part
      // of the loop. Epilogue blocks are NOT in L->blocks().
      for (BasicBlock *BB : L->blocks())
        LoopBodyBlocks.insert(BB);
    }
  }

  for (Loop *TopLoop : LI->getTopLevelLoops()) {
    for (Loop *L : depth_first(TopLoop)) {
      for (BasicBlock *BB : L->blocks()) {
        for (Instruction &I : *BB) {
          if (auto *LI = dyn_cast<LoadInst>(&I)) {
            const LoadProfileEntry *LPE = getLoadProfile(LI);
            if (LPE && LPE->isDelinquent(PrefetchMinLatency)) {
              PrefetchCandidate C;
              C.Layer = CandidateLayer::LoopLocal;
              C.Load = LI;
              C.CallerFunc = &F;
              C.L = L;
              C.Profile = *LPE;
              Candidates.push_back(C);
              ++NumCandidatesLayer1;

              LLVM_DEBUG(dbgs() << "  [Layer1] Candidate: " << *LI
                     << " latency=" << LPE->AvgLatency
                     << " count=" << LPE->Count
                     << " block=" << BB->getName() << "\n");
            }
          }
        }
      }
    }
  }

  NumCandidatesTotal += Candidates.size();

  LLVM_DEBUG(dbgs() << "  Layer 1 candidates: " << Candidates.size() << "\n");

  // --- Layer 2: Cross-function loads (un-inlined callee in loop) ---
  unsigned Layer2Count = 0;
  for (Loop *TopLoop : LI->getTopLevelLoops()) {
    for (Loop *L : depth_first(TopLoop)) {
      for (BasicBlock *BB : L->blocks()) {
        for (Instruction &I : *BB) {
          if (auto *CB = dyn_cast<CallBase>(&I)) {
            Function *Callee = CB->getCalledFunction();
            if (!Callee || Callee->isDeclaration() || Callee->empty())
              continue;
            // Check if callee has delinquent loads (O(1) lookup)
            if (!CachedInfo.FuncsWithDelinquentLoads.count(Callee))
              continue;

            LLVM_DEBUG(dbgs() << "  [Layer2] Call to delinquent callee: "
                              << Callee->getName() << " at " << *CB << "\n");

            // Get delinquent loads in the callee
            for (LoadInst *DL : getDelinquentLoadsIn(Callee)) {
              const LoadProfileEntry *LPE = getLoadProfile(DL);
              if (!LPE)
                continue;
              PrefetchCandidate C;
              C.Layer = CandidateLayer::CrossFunction;
              C.Load = DL;
              C.CallerFunc = &F;
              C.CallSite = CB;
              C.L = L;
              C.Profile = *LPE;
              Candidates.push_back(C);
              ++Layer2Count;

              LLVM_DEBUG({
                dbgs() << "    [Layer2] Load in callee: " << *DL
                       << " Latency=" << LPE->AvgLatency
                       << " Count=" << LPE->Count << "\n";
              });
            }
          }
        }
      }
    }
  }
  NumCandidatesLayer2 += Layer2Count;
  NumCandidatesTotal += Layer2Count;

  LLVM_DEBUG(dbgs() << "  Layer 2 candidates: " << Layer2Count << "\n");

  // --- Layer 3: Call-chain loads (not in any loop) ---
  unsigned Layer3Count = 0;
  // Only check for Layer 3 if the current function has no loop-local candidates
  // and no cross-function candidates in loops (i.e., this function has no loops
  // or no delinquent loads in its loops).
  // Skip Layer 3 for always_inline functions — they will be inlined into their
  // callers, where Layer 2 (loop-based) prefetch will handle them properly.
  if (Candidates.empty() && !F.hasFnAttribute(Attribute::AlwaysInline)) {
    for (BasicBlock &BB : F) {
      // Skip blocks that are in loops
      if (LI->getLoopFor(&BB))
        continue;
      for (Instruction &I : BB) {
        if (auto *CB = dyn_cast<CallBase>(&I)) {
          Function *Callee = CB->getCalledFunction();
          if (!Callee || Callee->isDeclaration() || Callee->empty())
            continue;
          if (!CachedInfo.FuncsWithDelinquentLoads.count(Callee))
            continue;

          LLVM_DEBUG(dbgs() << "  [Layer3] Call to delinquent callee: "
                            << Callee->getName() << " at " << *CB << "\n");

          for (LoadInst *DL : getDelinquentLoadsIn(Callee)) {
            const LoadProfileEntry *LPE = getLoadProfile(DL);
            if (!LPE)
              continue;
            PrefetchCandidate C;
            C.Layer = CandidateLayer::CallChain;
            C.Load = DL;
            C.CallerFunc = &F;
            C.CallSite = CB;
            C.L = nullptr;
            C.Profile = *LPE;
            Candidates.push_back(C);
            ++Layer3Count;

            LLVM_DEBUG({
              dbgs() << "    [Layer3] Load in callee: " << *DL
                     << " Latency=" << LPE->AvgLatency
                     << " Count=" << LPE->Count << "\n";
            });
          }
        }
      }
    }
  }
  NumCandidatesLayer3 += Layer3Count;
  NumCandidatesTotal += Layer3Count;

  LLVM_DEBUG(dbgs() << "  Layer 3 candidates: " << Layer3Count << "\n");

  // Top-N filtering: only keep the N hottest candidates by Count * AvgLatency
  if (PrefetchTopN > 0 && Candidates.size() > PrefetchTopN) {
    // Sort by "hotness" = Count * AvgLatency (descending)
    std::sort(Candidates.begin(), Candidates.end(),
              [](const PrefetchCandidate &A, const PrefetchCandidate &B) {
                uint64_t HotA = (uint64_t)A.Profile.Count * A.Profile.AvgLatency;
                uint64_t HotB = (uint64_t)B.Profile.Count * B.Profile.AvgLatency;
                return HotA > HotB;
              });
    LLVM_DEBUG({
      dbgs() << "  Top-N filtering: keeping top " << PrefetchTopN
             << " of " << Candidates.size() << " candidates\n";
      for (unsigned i = 0; i < Candidates.size(); ++i) {
        uint64_t hot = (uint64_t)Candidates[i].Profile.Count *
                       Candidates[i].Profile.AvgLatency;
        dbgs() << "    #" << i << " hot=" << hot
               << (i < PrefetchTopN ? " [KEEP]" : " [DROP]") << "\n";
      }
    });
    Candidates.resize(PrefetchTopN);
  }

  return Candidates;
}

// ============================================================================
// Step 3: Address slice extraction
// ============================================================================

void UniversalDataPrefetch::extractAddressSlice(
    LoadInst *Load, SmallVectorImpl<Instruction *> &Slice) {
  // Use DFS post-order to get correct topological order (definitions
  // before uses). This ensures that when we clone instructions in Slice
  // order, all operands are already cloned.
  SmallPtrSet<Instruction *, 32> Visited;

  // Recursive DFS helper using a worklist with explicit stack.
  // Each entry is (Instruction, bool visited_children).
  SmallVector<std::pair<Instruction *, bool>, 32> Worklist;

  Value *Ptr = Load->getPointerOperand()->stripPointerCasts();
  if (auto *I = dyn_cast<Instruction>(Ptr))
    Worklist.push_back({I, false});

  while (!Worklist.empty()) {
    auto [I, Expanded] = Worklist.pop_back_val();
    if (!I || Visited.count(I))
      continue;

    // Stop at: function arguments, constants, globals
    if (isa<Argument>(I) || isa<Constant>(I) || isa<GlobalValue>(I))
      continue;

    if (!Expanded) {
      // First visit: push back with Expanded=true, then push all operands.
      Visited.insert(I);
      Worklist.push_back({I, true});
      for (Use &U : I->operands()) {
        if (auto *Op = dyn_cast<Instruction>(U.get()))
          if (!Visited.count(Op) && !isa<Argument>(Op) &&
              !isa<Constant>(Op) && !isa<GlobalValue>(Op))
            Worklist.push_back({Op, false});
      }
    } else {
      // Second visit: all children processed, add to Slice.
      Slice.push_back(I);
    }
  }
  // Slice is now in topological order (definitions before uses).
}

// ============================================================================
// Step 2: Partial inlining for Layer 2 candidates
// ============================================================================

bool UniversalDataPrefetch::shouldPartialInline(Function *Callee,
                                                 CallBase *CB) {
  if (!Callee || Callee->isDeclaration() || Callee->empty())
    return false;

  // Check callee size
  auto It = CachedInfo.FuncInsns.find(Callee);
  unsigned CalleeSize = (It != CachedInfo.FuncInsns.end()) ? It->second : 0;
  if (CalleeSize > PrefetchPartialInlineThreshold) {
    LLVM_DEBUG(dbgs() << "  [PartialInline] Callee too large: " << CalleeSize
                      << " > " << PrefetchPartialInlineThreshold << "\n");
    return false;
  }

  // Check for vararg
  if (Callee->isVarArg()) {
    LLVM_DEBUG(dbgs() << "  [PartialInline] Callee is vararg\n");
    return false;
  }

  // Check for exceptions (invoke instructions in callee)
  for (BasicBlock &BB : *Callee) {
    if (isa<InvokeInst>(BB.getTerminator())) {
      LLVM_DEBUG(dbgs() << "  [PartialInline] Callee has invoke\n");
      return false;
    }
  }

  // Check for recursive calls
  for (BasicBlock &BB : *Callee) {
    for (Instruction &I : BB) {
      if (auto *CB2 = dyn_cast<CallBase>(&I)) {
        if (CB2->getCalledFunction() == Callee) {
          LLVM_DEBUG(dbgs() << "  [PartialInline] Callee is recursive\n");
          return false;
        }
      }
    }
  }

  return true;
}

// ============================================================================
// Callee slice analysis: extract safe address computation chain from callee
// ============================================================================

bool UniversalDataPrefetch::analyzeCalleeSlice(
    Function *Callee, LoadInst *CalleeLoad, CallBase *CB, Loop *L,
    PlacementDecision::CalleeSliceData &Info) {
  if (!Callee || Callee->isDeclaration() || Callee->empty())
    return false;

  // DFS post-order extraction with safety checks
  SmallPtrSet<Instruction *, 32> Visited;
  SmallVector<std::pair<Instruction *, bool>, 32> Worklist;

  Value *StartPtr = CalleeLoad->getPointerOperand()->stripPointerCasts();
  Instruction *StartInst = dyn_cast<Instruction>(StartPtr);
  if (!StartInst)
    return false;
  Worklist.push_back({StartInst, false});

  while (!Worklist.empty()) {
    auto [I, Expanded] = Worklist.pop_back_val();
    if (!I)
      continue;
    if (!Expanded && Visited.count(I))
      continue;
    if (Expanded && !Visited.count(I))
      continue;
    if (!Expanded)
      Visited.insert(I);

    // Safety checks (only on first visit)
    if (!Expanded) {
      // Reject stores (side effects)
      if (isa<StoreInst>(I)) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject store: " << *I << "\n");
        return false;
      }
      // Reject volatile loads
      if (auto *LI = dyn_cast<LoadInst>(I)) {
        if (LI->isVolatile()) {
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject volatile load: " << *I << "\n");
          return false;
        }
      }
      // Reject calls with side effects
      if (auto *CB2 = dyn_cast<CallBase>(I)) {
        if (CB2->mayReadOrWriteMemory() || !CB2->doesNotThrow()) {
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject side-effect call: " << *I << "\n");
          return false;
        }
      }
      // Reject invoke instructions
      if (isa<InvokeInst>(I)) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject invoke: " << *I << "\n");
        return false;
      }
      // Reject alloca: its initialization store is not in the def-use chain,
      // so cloning the load would read uninitialized memory
      if (isa<AllocaInst>(I)) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject alloca: " << *I << "\n");
        return false;
      }
      // Reject PHI nodes: indicates inner loop in callee, not supported
      if (isa<PHINode>(I)) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject PHI (inner loop?): " << *I << "\n");
        return false;
      }
      // Stop at arguments, constants, globals
      if (isa<Argument>(I) || isa<Constant>(I) || isa<GlobalValue>(I))
        continue;
    }

    if (!Expanded) {
      Worklist.push_back({I, true});
      for (Use &U : I->operands()) {
        Value *Op = U.get();
        if (auto *OpInst = dyn_cast<Instruction>(Op)) {
          if (!Visited.count(OpInst) && !isa<Argument>(OpInst) &&
              !isa<Constant>(OpInst) && !isa<GlobalValue>(OpInst))
            Worklist.push_back({OpInst, false});
        }
      }
    } else {
      Info.Slice.push_back(I);
    }
  }

  // Identify IV argument (only for Layer 2, when L != null)
  if (L) {
    PHINode *IV = L->getInductionVariable(*SE);
    if (IV) {
      // First pass: check if any callee argument IS the IV (directly or through casts)
      for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
        Value *ActualArg = CB->getArgOperand(ArgNo);
        // Match IV directly, or through trunc/zext/sext/casts
        Value *Stripped = ActualArg->stripPointerCasts();
        while (auto *Trunc = dyn_cast<TruncInst>(Stripped))
          Stripped = Trunc->getOperand(0);
        while (auto *ZExt = dyn_cast<ZExtInst>(Stripped))
          Stripped = ZExt->getOperand(0);
        while (auto *SExt = dyn_cast<SExtInst>(Stripped))
          Stripped = SExt->getOperand(0);
        if (ActualArg == IV || Stripped == IV ||
            ActualArg == IV->stripPointerCasts()) {
          Info.IVArg = Callee->getArg(ArgNo);
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] IV arg: " << *Info.IVArg
                            << " (arg " << ArgNo << ")\n");
          break;
        }
      }

      // Second pass: if no direct IV arg, check if any callee argument depends
      // on IV through a computation chain in the caller (e.g., pbpos = hash_values[i] & mask).
      // This handles the pattern: callee takes a computed value, not IV directly.
      // We trace from IV through the caller's instructions to find which arg it feeds.
      // Only check arguments that are actually used in the cloned slice.
      if (!Info.IVArg) {
        // Collect args used in the slice
        SmallSet<unsigned, 8> UsedArgNos;
        for (Instruction *SI : Info.Slice) {
          for (Use &U : SI->operands()) {
            for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
              if (U.get() == Callee->getArg(ArgNo))
                UsedArgNos.insert(ArgNo);
            }
          }
        }
        for (unsigned ArgNo : UsedArgNos) {
          Value *ActualArg = CB->getArgOperand(ArgNo);
          if (!isa<Instruction>(ActualArg))
            continue;
          // Only check integer args — IV is integer, and the offset code
          // only handles integer types (trunc/zext).
          if (!ActualArg->getType()->isIntegerTy())
            continue;
          // Trace def-use chain from IV to ActualArg.
          // If any operand of ActualArg (transitively) reaches IV, this arg
          // depends on IV. SCEV can't see through loads, so we use a simpler
          // def-use traversal.
          SmallVector<Instruction *, 16> Worklist;
          SmallPtrSet<Instruction *, 16> Visited;
          if (auto *ArgInst = dyn_cast<Instruction>(ActualArg))
            Worklist.push_back(ArgInst);
          bool FoundIV = false;
          while (!Worklist.empty()) {
            Instruction *CI = Worklist.pop_back_val();
            if (Visited.count(CI))
              continue;
            Visited.insert(CI);
            if (CI == IV) {
              FoundIV = true;
              break;
            }
            // Stop at loop-invariant instructions
            if (L->isLoopInvariant(CI))
              continue;
            for (Use &U : CI->operands()) {
              if (auto *OpInst = dyn_cast<Instruction>(U.get()))
                if (!Visited.count(OpInst))
                  Worklist.push_back(OpInst);
            }
          }
          if (FoundIV) {
            Info.IVArg = Callee->getArg(ArgNo);
            LLVM_DEBUG(dbgs() << "  [CalleeSlice] IV-dependent arg (via def-use): "
                              << *Info.IVArg << " (arg " << ArgNo << ")\n");
            break;
          }
        }
      }
    }
  }

  Info.Safe = true;

  LLVM_DEBUG({
    dbgs() << "  [CalleeSlice] Analysis succeeded for " << Callee->getName()
           << ": " << Info.Slice.size() << " instructions"
           << (Info.IVArg ? " (has IV arg)" : " (no IV arg)") << "\n";
    for (auto *I : Info.Slice)
      dbgs() << "    " << *I << "\n";
  });

  return true;
}

// ============================================================================
// Generate partial inline prefetch: clone callee slice into caller
// ============================================================================

bool UniversalDataPrefetch::generatePartialInlinePrefetch(
    PrefetchCandidate &C,
    const PlacementDecision::CalleeSliceData &Info,
    Loop *L, unsigned Distance) {

  Function *Callee = C.CallSite->getCalledFunction();
  if (!Callee)
    return false;

  LLVM_DEBUG({
    dbgs() << "[UniversalPrefetch] === Partial Inline Code Gen ===\n";
    dbgs() << "  Callee: " << Callee->getName() << "\n";
    dbgs() << "  Loop: " << (L ? L->getHeader()->getName() : "none") << "\n";
    dbgs() << "  Distance: " << Distance << "\n";
    dbgs() << "  Slice: " << Info.Slice.size() << " instructions\n";
  });

  // Determine insertion point
  IRBuilder<> Builder(C.CallSite);
  if (L) {
    // Layer 2: insert in loop header
    BasicBlock *Header = L->getHeader();
    Instruction *InsertPt = &*Header->getFirstInsertionPt();
    Builder.SetInsertPoint(InsertPt);
    // Check that call arguments used in the slice dominate the loop header.
    // Arguments computed in if-then blocks don't dominate the header.
    // Only check args that are actually used in the cloned slice (and not
    // the IVArg, which will be replaced by the offset IV).
    SmallSet<unsigned, 8> SliceArgNos;
    for (Instruction *SI : Info.Slice) {
      for (Use &U : SI->operands()) {
        for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
          if (U.get() == Callee->getArg(ArgNo))
            SliceArgNos.insert(ArgNo);
        }
      }
    }
    for (unsigned ArgNo : SliceArgNos) {
      if (Info.IVArg && Callee->getArg(ArgNo) == Info.IVArg)
        continue;
      Value *ActualArg = C.CallSite->getArgOperand(ArgNo);
      if (auto *ArgInst = dyn_cast<Instruction>(ActualArg)) {
        if (!DT->dominates(ArgInst, InsertPt)) {
          LLVM_DEBUG(dbgs() << "  [PartialInline] Arg " << ArgNo
                            << " does not dominate header, skipping\n");
          ++NumSkippedSafety;
          return false;
        }
      }
    }
  } else {
    // Direction A: insert before call site.
    // Check that all call arguments dominate the insertion point.
    // If not (e.g., arguments computed in an if-then block), skip —
    // the cloned instructions would reference undefined values.
    Instruction *InsertPt = C.CallSite;
    for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
      Value *ActualArg = C.CallSite->getArgOperand(ArgNo);
      if (auto *ArgInst = dyn_cast<Instruction>(ActualArg)) {
        if (!DT->dominates(ArgInst, InsertPt)) {
          LLVM_DEBUG(dbgs() << "  [PartialInline] Arg " << ArgNo
                            << " does not dominate call site, skipping\n");
          ++NumSkippedSafety;
          return false;
        }
      }
    }
  }

  Module *M = F.getParent();
  Function *PrefetchFunc = Intrinsic::getDeclaration(
      M, Intrinsic::prefetch, Builder.getPtrTy());

  // Build VMap: callee args → caller values
  DenseMap<const Value *, Value *> VMap;

  for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
    Argument *Arg = Callee->getArg(ArgNo);
    Value *ActualArg = C.CallSite->getArgOperand(ArgNo);

    if (Info.IVArg && Arg == Info.IVArg && L && Distance > 0) {
      // Layer 2: offset the IV argument by Distance iterations
      PHINode *IV = L->getInductionVariable(*SE);
      if (!IV) {
        VMap[Arg] = ActualArg;
        continue;
      }

      // Get loop bounds for boundary check
      auto LoopLB = L->getBounds(*SE);
      if (!LoopLB) {
        VMap[Arg] = ActualArg;
        continue;
      }
      Value *EndVal = &LoopLB->getFinalIVValue();
      Value *StepVal = LoopLB->getStepValue();

      // Compute advanced IV: iv + Distance * step
      Type *IVTy = IV->getType();
      if (!IVTy->isIntegerTy()) {
        VMap[Arg] = ActualArg;
        continue;
      }

      // Get SCEV step
      const SCEV *StepSCEV = SE->getSCEV(StepVal);
      const auto *ConstStep = dyn_cast<SCEVConstant>(StepSCEV);
      if (!ConstStep) {
        VMap[Arg] = ActualArg;
        continue;
      }
      int64_t Step = ConstStep->getAPInt().getSExtValue();
      bool PositiveStep = Step > 0;
      if (!PositiveStep) Step = -Step;

      Constant *OffsetVal = ConstantInt::getSigned(
          IVTy, PositiveStep ? (int64_t)Distance * Step
                              : -(int64_t)Distance * Step);
      Value *AdvancedIV = Builder.CreateAdd(IV, OffsetVal, "iv_advanced");

      // Boundary check: clamp to bound (skip if EndVal doesn't dominate)
      Value *SafeIV = AdvancedIV;
      Instruction *HeaderPt = &*Builder.GetInsertPoint();
      if (DT->dominates(EndVal, HeaderPt)) {
        Constant *StepC = ConstantInt::getSigned(IVTy, Step);
        Value *Bound = PositiveStep
            ? Builder.CreateSub(EndVal, StepC, "loop_bound")
            : Builder.CreateAdd(EndVal, StepC, "loop_bound");
        Value *Cmp = Builder.CreateICmp(
            PositiveStep ? CmpInst::ICMP_SLT : CmpInst::ICMP_SGT,
            AdvancedIV, Bound, "bound_check");
        SafeIV = Builder.CreateSelect(Cmp, AdvancedIV, Bound, "safe_iv");
      }

      // If the original call argument was a truncation of the IV,
      // apply the same truncation to the offset IV
      Value *MappedVal = SafeIV;
      Type *ArgTy = Arg->getType();
      if (ArgTy != IVTy) {
        if (ArgTy->isIntegerTy() && IVTy->isIntegerTy()) {
          unsigned ArgBits = ArgTy->getIntegerBitWidth();
          unsigned IVBits = IVTy->getIntegerBitWidth();
          if (ArgBits < IVBits)
            MappedVal = Builder.CreateTrunc(SafeIV, ArgTy, "iv_trunc");
          else if (ArgBits > IVBits)
            MappedVal = Builder.CreateZExt(SafeIV, ArgTy, "iv_zext");
        }
      }

      VMap[Arg] = MappedVal;
      LLVM_DEBUG(dbgs() << "  IV offset: " << *MappedVal << "\n");
    } else if (Info.IVArg && Arg == Info.IVArg && L && Distance > 0) {
      // IV-dependent arg: the argument depends on IV through a computation
      // chain in the caller (e.g., pbpos = hash_values[iv] & mask).
      // Clone the caller's computation chain with offset IV.
      PHINode *IV = L->getInductionVariable(*SE);
      if (!IV) {
        VMap[Arg] = ActualArg;
        continue;
      }
      Type *IVTy = IV->getType();
      if (!IVTy->isIntegerTy()) {
        VMap[Arg] = ActualArg;
        continue;
      }
      // Compute advanced IV: iv + Distance * step
      auto LoopLB = L->getBounds(*SE);
      if (!LoopLB) {
        VMap[Arg] = ActualArg;
        continue;
      }
      Value *StepVal = LoopLB->getStepValue();
      const SCEV *StepSCEV = SE->getSCEV(StepVal);
      const auto *ConstStep = dyn_cast<SCEVConstant>(StepSCEV);
      if (!ConstStep) {
        VMap[Arg] = ActualArg;
        continue;
      }
      int64_t Step = ConstStep->getAPInt().getSExtValue();
      bool PositiveStep = Step > 0;
      if (!PositiveStep) Step = -Step;
      Constant *OffsetVal = ConstantInt::getSigned(
          IVTy, PositiveStep ? (int64_t)Distance * Step
                              : -(int64_t)Distance * Step);
      Value *AdvancedIV = Builder.CreateAdd(IV, OffsetVal, "iv_advanced");

      // Skip boundary check if EndVal doesn't dominate (prefetch is non-faulting)
      Value *SafeIV = AdvancedIV;
      Value *EndVal = &LoopLB->getFinalIVValue();
      Instruction *HeaderInsertPt = &*Builder.GetInsertPoint();
      if (DT->dominates(EndVal, HeaderInsertPt)) {
        Constant *StepC = ConstantInt::getSigned(IVTy, Step);
        Value *Bound = PositiveStep
            ? Builder.CreateSub(EndVal, StepC, "loop_bound")
            : Builder.CreateAdd(EndVal, StepC, "loop_bound");
        Value *Cmp = Builder.CreateICmp(
            PositiveStep ? CmpInst::ICMP_SLT : CmpInst::ICMP_SGT,
            AdvancedIV, Bound, "bound_check");
        SafeIV = Builder.CreateSelect(Cmp, AdvancedIV, Bound, "safe_iv");
      }

      // Clone the caller's computation chain from IV to ActualArg,
      // replacing IV with SafeIV
      DenseMap<Value *, Value *> CallerVMap;
      CallerVMap[IV] = SafeIV;
      // Trace dependencies from IV to ActualArg
      SmallVector<Instruction *, 8> CallerChain;
      SmallPtrSet<Instruction *, 16> CallerVisited;
      SmallVector<Instruction *, 16> CallerWorklist;
      if (auto *ArgInst = dyn_cast<Instruction>(ActualArg))
        CallerWorklist.push_back(ArgInst);
      // Get the insertion point for domination checking
      Instruction *InsertPt = &*Builder.GetInsertPoint();
      while (!CallerWorklist.empty()) {
        Instruction *CI = CallerWorklist.pop_back_val();
        if (CallerVisited.count(CI))
          continue;
        CallerVisited.insert(CI);
        if (CI == IV)
          continue;
        // Stop at loop-invariant instructions
        if (L->isLoopInvariant(CI))
          continue;
        // Skip instructions that don't dominate the insertion point
        // (e.g., instructions in if-then blocks). These can't be safely
        // cloned into the loop header.
        if (!DT->dominates(CI, InsertPt))
          continue;
        CallerChain.push_back(CI);
        for (Use &U : CI->operands()) {
          if (auto *OpInst = dyn_cast<Instruction>(U.get()))
            if (!CallerVisited.count(OpInst) && !L->isLoopInvariant(OpInst))
              CallerWorklist.push_back(OpInst);
        }
      }
      // Reverse to get topological order (defs before uses)
      std::reverse(CallerChain.begin(), CallerChain.end());
      for (Instruction *CI : CallerChain) {
        Instruction *Clone = CI->clone();
        Clone->setDebugLoc(DebugLoc());
        Clone->setName(CI->getName() + ".pref");
        for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
          Value *Op = Clone->getOperand(OpIdx);
          auto It = CallerVMap.find(Op);
          if (It != CallerVMap.end())
            Clone->setOperand(OpIdx, It->second);
        }
        Builder.Insert(Clone);
        CallerVMap[CI] = Clone;
        LLVM_DEBUG(dbgs() << "  Cloned caller chain: " << *Clone << "\n");
      }
      Value *MappedVal = CallerVMap.lookup(ActualArg);
      if (!MappedVal)
        MappedVal = ActualArg;
      VMap[Arg] = MappedVal;
      LLVM_DEBUG(dbgs() << "  IV-dependent arg offset: " << *MappedVal << "\n");
    } else {
      VMap[Arg] = ActualArg;
    }
  }

  // Clone slice instructions in topological order
  Value *ClonedPtr = nullptr;
  Value *OrigPtr = C.Load->getPointerOperand()->stripPointerCasts();

  for (auto *I : Info.Slice) {
    Instruction *Clone = I->clone();
    Clone->setDebugLoc(DebugLoc());
    Clone->setName(I->getName() + ".pref");

    for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
      Value *Op = Clone->getOperand(OpIdx);
      auto It = VMap.find(Op);
      if (It != VMap.end())
        Clone->setOperand(OpIdx, It->second);
    }

    Builder.Insert(Clone);
    VMap[I] = Clone;

    if (I == OrigPtr)
      ClonedPtr = Clone;

    LLVM_DEBUG(dbgs() << "  Cloned: " << *Clone << "\n");
  }

  // Find the prefetch address
  if (!ClonedPtr) {
    auto It = VMap.find(OrigPtr);
    ClonedPtr = (It != VMap.end()) ? It->second : OrigPtr;
  }
  if (!ClonedPtr) {
    LLVM_DEBUG(dbgs() << "  Cannot determine prefetch address\n");
    return false;
  }

  // Insert prefetch
  Value *PrefetchAddr = Builder.CreateBitOrPointerCast(
      ClonedPtr, Builder.getPtrTy());
  CallInst *PrefetchCI = Builder.CreateCall(
      PrefetchFunc,
      {PrefetchAddr, Builder.getInt32(0),  // read
       Builder.getInt32(3),                 // high locality
       Builder.getInt32(1)});               // data cache

  --Budget;
  if (L) {
    ++NumPrefetchesDirB;
  } else {
    ++NumPrefetchesDirA;
  }
  ++NumPartialInlined;

  LLVM_DEBUG(dbgs() << "  Inserted prefetch: " << *PrefetchCI << "\n");

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "PartialInlined", C.CallSite)
            << "Partially inlined address slice from "
            << ore::NV("Callee", Callee->getName())
            << " and inserted prefetch"
            << (L ? " (loop)" : " (call-chain)"));

  return true;
}

bool UniversalDataPrefetch::performPartialInlining(PrefetchCandidate &C) {
  // This is now called from run() directly, not used as a separate step
  return false;
}

// ============================================================================
// Indirect access analysis: analyze use-def chain for b[a[i]] patterns
// ============================================================================

bool UniversalDataPrefetch::analyzeIndirectAccess(PrefetchCandidate &C,
                                                   IndirectAccessInfo &Info) {
  // DFS post-order traversal from the target load's pointer operand
  // to find the loop induction variable and any intermediate loads.
  //
  // For b[a[i]*16]:
  //   TargetLoad = load b[a[i]*16]
  //   → gep b, mul(a[i], 16)        (PostIndexInsts)
  //   → mul a[i], 16                (PostIndexInsts)
  //   → load a[i]  = IndexLoad
  //   → gep a, iv                   (PreIndexInsts)
  //   → phi iv                      (IV found, done)

  LoadInst *TargetLoad = C.Load;
  Loop *L = C.L;
  if (!L || !TargetLoad)
    return false;

  // Only process loads in the main loop body, not in epilogue/exit blocks
  // that are created by loop unrolling. The load's block must be dominated
  // by the loop header and must be part of the loop.
  if (!L->contains(TargetLoad->getParent()))
    return false;

  // For unrolled loops, skip loads in epilogue blocks (blocks that are in
  // the loop but not dominated by the loop latch). A simpler heuristic:
  // the load's block must be reachable from the loop header without going
  // through the loop latch's successor.
  // Actually, the simplest correct check: the load must be in a block that
  // is in the loop AND is dominated by the loop header.
  if (!DT->dominates(L->getHeader(), TargetLoad->getParent()))
    return false;

  // Collect store pointers in the loop for alias checking
  SmallVector<StoreInst *, 4> LoopStores;
  for (BasicBlock *BB : L->blocks())
    for (Instruction &I : *BB)
      if (auto *SI = dyn_cast<StoreInst>(&I))
        LoopStores.push_back(SI);

  // DFS post-order worklist: (instruction, expanded)
  SmallVector<std::pair<Instruction *, bool>, 32> Worklist;
  SmallPtrSet<Instruction *, 32> Visited;

  // Start from the pointer operand of the target load
  Value *StartPtr = TargetLoad->getPointerOperand()->stripPointerCasts();
  Instruction *StartInst = dyn_cast<Instruction>(StartPtr);
  if (!StartInst)
    return false;
  Worklist.push_back({StartInst, false});

  // Post-order result (definitions before uses)
  SmallVector<Instruction *, 16> PostOrder;

  while (!Worklist.empty()) {
    auto [I, Expanded] = Worklist.pop_back_val();
    if (!I)
      continue;

    // For first visit (not expanded), check if already visited
    if (!Expanded && Visited.count(I))
      continue;

    // For second visit (expanded), skip if not in Visited
    if (Expanded && !Visited.count(I))
      continue;

    if (!Expanded)
      Visited.insert(I);

    // Skip instructions not in the loop (e.g., epilogue blocks after
    // unrolling). We can only clone instructions that are in the loop
    // and dominate the insertion point.
    if (!Expanded && !L->contains(I->getParent())) {
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Skip non-loop instruction: "
                        << *I << "\n");
      continue;
    }

    // Stop at arguments, constants, globals
    if (isa<Argument>(I) || isa<Constant>(I) || isa<GlobalValue>(I))
      continue;

    if (!Expanded) {
      // First visit: push back with Expanded=true, then push operands
      Worklist.push_back({I, true});

      for (Use &U : I->operands()) {
        Value *Op = U.get();
        if (auto *OpInst = dyn_cast<Instruction>(Op)) {
          if (!Visited.count(OpInst) &&
              !isa<Argument>(OpInst) && !isa<Constant>(OpInst) &&
              !isa<GlobalValue>(OpInst))
            Worklist.push_back({OpInst, false});
        }
      }
    } else {
      // Second visit: all children processed
      PostOrder.push_back(I);
    }
  }

  // Now scan PostOrder to find IV, IndexLoad, and classify instructions
  bool FoundIV = false;

  for (Instruction *I : PostOrder) {
    if (auto *PN = dyn_cast<PHINode>(I)) {
      // Check if this is a loop induction variable using SCEV
      // (more robust than InductionDescriptor for unrolled loops)
      const SCEV *PHISCEV = SE->getSCEV(PN);
      const auto *AddRec = dyn_cast<SCEVAddRecExpr>(PHISCEV);
      if (AddRec && AddRec->getLoop() == L) {
        const SCEV *StepSCEV = AddRec->getStepRecurrence(*SE);
        if (const auto *ConstStep = dyn_cast<SCEVConstant>(StepSCEV)) {
          Info.IV = PN;
          Info.Step = ConstStep->getAPInt().getSExtValue();
          Info.PositiveStep = Info.Step > 0;
          if (!Info.PositiveStep)
            Info.Step = -Info.Step;
          FoundIV = true;
          LLVM_DEBUG(dbgs() << "  [IndirectAccess] Found IV: " << *PN
                            << " step=" << Info.Step << "\n");
          continue;
        }
      }
      // Non-induction PHI or non-constant step
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Non-induction PHI: " << *I
                        << " SCEV: " << *PHISCEV << "\n");
      return false;
    }

    if (auto *LI = dyn_cast<LoadInst>(I)) {
      // Found a load in the dependency chain
      if (LI == TargetLoad)
        continue; // Skip the target load itself

      // Skip loop-invariant loads (e.g., loading a loop-invariant pointer
      // like prob_table or hash_values.data()). These are not index loads.
      // Check if the pointer SCEV contains an AddRec for this loop — if not,
      // the load value doesn't change across iterations.
      const SCEV *PtrSCEV = SE->getSCEV(LI->getPointerOperand());
      SmallVector<const SCEV *, 8> SCEVWL;
      SCEVWL.push_back(PtrSCEV);
      bool HasAddRec = false;
      while (!SCEVWL.empty()) {
        const SCEV *S = SCEVWL.pop_back_val();
        if (auto *AR = dyn_cast<SCEVAddRecExpr>(S)) {
          if (AR->getLoop() == L) { HasAddRec = true; break; }
        }
        if (auto *NA = dyn_cast<SCEVNAryExpr>(S))
          for (const SCEV *Op : NA->operands()) SCEVWL.push_back(Op);
        if (auto *Cast = dyn_cast<SCEVCastExpr>(S))
          SCEVWL.push_back(Cast->getOperand(0));
      }
      if (!HasAddRec)
        continue;

      if (Info.IndexLoad) {
        // Already have an index load - this is 3+ level indirection
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Multiple intermediate loads, "
                             "not supported (first=" << *Info.IndexLoad
                          << ", second=" << *LI << ")\n");
        return false;
      }

        // Check alias safety: only reject if the store DEFINITELY aliases
        // with the index load (isMustAlias). MayAlias is acceptable because
        // the clone load reads the same address — even if a store might
        // write to the same location, the clone load just reads stale data
        // which is fine for prefetch address computation (the prefetch
        // target won't fault, it just might not be perfectly accurate).
        // However, if the store writes to the SAME array element that the
        // index load reads (isMustAlias), cloning the load would read
        // stale data and produce a wrong prefetch address.
        MemoryLocation LoadLoc = MemoryLocation::get(LI);
        for (StoreInst *SI : LoopStores) {
          MemoryLocation StoreLoc = MemoryLocation::get(SI);
          if (AA->isMustAlias(LoadLoc, StoreLoc)) {
            LLVM_DEBUG(dbgs() << "  [IndirectAccess] Index load must-alias with "
                               "store, skipping\n");
          return false;
        }
      }

      Info.IndexLoad = LI;
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Found index load: " << *LI
                        << "\n");
      continue;
    }

    if (auto *CB = dyn_cast<CallBase>(I)) {
      // Only allow pure, nothrow calls (already inlined functions)
      if (CB->mayReadOrWriteMemory() || !CB->doesNotThrow()) {
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Call with side effects: "
                          << *I << "\n");
        return false;
      }
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Pure call allowed: " << *I
                        << "\n");
    }
  }

  if (!FoundIV) {
    LLVM_DEBUG({
      dbgs() << "  [IndirectAccess] No IV found. PostOrder (" << PostOrder.size() << "):\n";
      for (Instruction *I : PostOrder)
        dbgs() << "    " << *I << "\n";
    });
    return false;
  }

  // If no IndexLoad found, the dependency chain is pure computation
  // (e.g., b[compute_index(i)] where compute_index is inlined).
  // In this case, all instructions are "PreIndex" (between IV and target load),
  // and there's no intermediate load to prefetch or boundary-check.
  // We treat this as a single-level indirect prefetch: clone the entire
  // computation chain with advanced IV, then prefetch the result.
  if (!Info.IndexLoad) {
    // All instructions between IV and target load go into PreIndexInsts
    for (Instruction *I : PostOrder) {
      if (I == Info.IV || I == TargetLoad)
        continue;
      // Include StartInst (target load's pointer) in the chain
      // so it gets cloned and appears in VMap
      Info.PreIndexInsts.push_back(I);
    }

    // Verify: the index load's pointer (i.e., the target load's pointer)
    // should depend on IV through the computation chain
    // (No SCEV check needed since there's no index load)

    Info.Valid = true;
    LLVM_DEBUG({
      dbgs() << "  [IndirectAccess] Analysis succeeded (no index load, "
             << "pure computation chain):\n";
      dbgs() << "    IV: " << *Info.IV << " step=" << Info.Step << "\n";
      dbgs() << "    PreIndexInsts (" << Info.PreIndexInsts.size() << "):\n";
      for (auto *I : Info.PreIndexInsts)
        dbgs() << "      " << *I << "\n";
    });
    return true;
  }

  // Now split PostOrder into PreIndexInsts and PostIndexInsts
  // PreIndexInsts: instructions after IndexLoad in PostOrder (i.e.,
  //   between IV and IndexLoad, since PostOrder is topological)
  // PostIndexInsts: instructions before IndexLoad in PostOrder (i.e.,
  //   between IndexLoad and TargetLoad)
  //
  // PostOrder is: [IV, ..., PreIndex, IndexLoad, PostIndex, ..., TargetLoadPtr]
  // We want:
  //   PreIndexInsts  = everything between IV (exclusive) and IndexLoad (exclusive)
  //   PostIndexInsts = everything between IndexLoad (exclusive) and end (exclusive of target load's ptr)

  bool FoundIndexLoad = false;
  for (Instruction *I : PostOrder) {
    if (I == Info.IV)
      continue;
    if (I == Info.IndexLoad) {
      FoundIndexLoad = true;
      continue;
    }
    if (I == TargetLoad || I == StartInst)
      continue;

    if (!FoundIndexLoad) {
      // Between IV and IndexLoad
      Info.PreIndexInsts.push_back(I);
    } else {
      // Between IndexLoad and TargetLoad
      Info.PostIndexInsts.push_back(I);
    }
  }

  // Verify: the index load's pointer operand should be SCEV-analyzable
  // (i.e., &a[iv] is affine). The SCEV may be wrapped in zext/mul/add
  // (e.g., from i % N optimization to i & (N-1) with narrow types).
  // Search for an AddRec by stripping wrapper expressions.
  Value *IndexLoadPtr = Info.IndexLoad->getPointerOperand();
  const SCEV *IndexPtrSCEV = SE->getSCEV(IndexLoadPtr);

  // Recursively search for an AddRec in the SCEV tree
  SmallVector<const SCEV *, 8> SCEVWorklist;
  SCEVWorklist.push_back(IndexPtrSCEV);
  bool FoundAddRec = false;
  while (!SCEVWorklist.empty()) {
    const SCEV *S = SCEVWorklist.pop_back_val();
    if (auto *AR = dyn_cast<SCEVAddRecExpr>(S)) {
      if (AR->getLoop() == L) {
        FoundAddRec = true;
        break;
      }
    }
    if (auto *NA = dyn_cast<SCEVNAryExpr>(S)) {
      for (const SCEV *Op : NA->operands())
        SCEVWorklist.push_back(Op);
    }
    if (auto *Cast = dyn_cast<SCEVCastExpr>(S))
      SCEVWorklist.push_back(Cast->getOperand(0));
  }

  if (!FoundAddRec) {
    LLVM_DEBUG(dbgs() << "  [IndirectAccess] Index load pointer not affine: "
                      << *IndexPtrSCEV << "\n");
    return false;
  }

  Info.Valid = true;

  LLVM_DEBUG({
    dbgs() << "  [IndirectAccess] Analysis succeeded!\n";
    dbgs() << "    IV: " << *Info.IV << " step=" << Info.Step << "\n";
    dbgs() << "    IndexLoad: " << *Info.IndexLoad << "\n";
    dbgs() << "    PreIndexInsts (" << Info.PreIndexInsts.size() << "):\n";
    for (auto *I : Info.PreIndexInsts)
      dbgs() << "      " << *I << "\n";
    dbgs() << "    PostIndexInsts (" << Info.PostIndexInsts.size() << "):\n";
    for (auto *I : Info.PostIndexInsts)
      dbgs() << "      " << *I << "\n";
  });

  return true;
}

PlacementDecision UniversalDataPrefetch::findPlacement(
    PrefetchCandidate &C) {
  PlacementDecision P;

  // Direction B: Loop-based prefetch
  if (C.L) {
    // Check stride via SCEV
    Value *LoadPtr = C.Load->getPointerOperand();
    const SCEV *PtrSCEV = SE->getSCEV(LoadPtr);
    LLVM_DEBUG(dbgs() << "  [findPlacement] LoadPtr SCEV: " << *PtrSCEV << "\n");
    const SCEVAddRecExpr *AddRec = dyn_cast<SCEVAddRecExpr>(PtrSCEV);
    if (!AddRec || !AddRec->isAffine()) {
      // SCEV can't analyze this load - try indirect access analysis
      LLVM_DEBUG(dbgs() << "  Load pointer not affine, trying indirect access...\n");

      if (analyzeIndirectAccess(C, P.Indirect)) {
        const LoadProfileEntry *TargetProfile = getLoadProfile(C.Load);
        if (!TargetProfile || !TargetProfile->isDelinquent(PrefetchMinLatency)) {
          LLVM_DEBUG(dbgs() << "  Target load not delinquent, skipping indirect\n");
          ++NumSkippedDistance;
          return P;
        }

        unsigned IterTime = estimateIterationTime(C.L);
        if (IterTime == 0) {
          ++NumSkippedDistance;
          return P;
        }

        unsigned k, n;
        if (P.Indirect.IndexLoad) {
          // Two-level indirect prefetch (b[a[i]] pattern).
          // Always do data prefetch (clone a[iv+n] → prefetch b[a[iv+n]]).
          // Only do index prefetch (&a[iv+k]) if the index load is also
          // delinquent (misses cache). If the index array is sequential
          // and fits in cache, the HW prefetcher handles it — no need
          // for software index prefetch.
          const LoadProfileEntry *IndexProfile =
              getLoadProfile(P.Indirect.IndexLoad);

          // Determine clone load cost and whether to do index prefetch
          unsigned indexLatency = 4; // default L1 latency
          bool doIndexPrefetch = false;
          if (IndexProfile && IndexProfile->isDelinquent(PrefetchMinLatency)) {
            // Index load misses cache → clone load will also miss.
            // Need index prefetch to cover the clone load.
            indexLatency = IndexProfile->AvgLatency;
            doIndexPrefetch = true;
          } else {
            // Index load is L1/L2 hit (sequential, small array).
            // HW prefetcher handles it. No index prefetch needed.
            // Clone load a[iv+n] is also L1/L2 hit → low overhead.
            LLVM_DEBUG(dbgs() << "  Index load in cache (L1/L2), "
                              << "skipping index prefetch\n");
          }

          // n = data prefetch distance (always computed)
          unsigned n_base = (unsigned)std::ceil(
              PrefetchDistanceFactor * TargetProfile->AvgLatency / IterTime);
          // k = index prefetch distance (only if index is delinquent)
          unsigned k_base = (unsigned)std::ceil(
              PrefetchDistanceFactor * indexLatency / IterTime);
          n = std::max(n_base, k_base);
          if (n < 1) n = 1;
          // k = n only if we need index prefetch; otherwise k=0
          k = doIndexPrefetch ? n : 0;
        } else {
          // Single-level: no index load, pure computation chain
          k = 0;
          n = (unsigned)std::ceil(
              PrefetchDistanceFactor * TargetProfile->AvgLatency / IterTime);
          if (n < 1) n = 1;
        }

        unsigned MaxAhead = PrefetchMaxIterationsAhead > 0
                                ? PrefetchMaxIterationsAhead
                                : TTI->getMaxPrefetchIterationsAhead();
        if (n > MaxAhead) {
          LLVM_DEBUG(dbgs() << "  Data distance " << n << " > max "
                            << MaxAhead << ", skipping\n");
          ++NumSkippedDistance;
          return P;
        }

        // Check trip count
        unsigned TripCount = SE->getSmallConstantMaxTripCount(C.L);
        if (TripCount && TripCount < n + 1) {
          LLVM_DEBUG(dbgs() << "  Trip count " << TripCount << " < n+1 "
                            << (n + 1) << ", skipping\n");
          ++NumSkippedDistance;
          return P;
        }

        BasicBlock *Preheader = C.L->getLoopPreheader();
        if (!Preheader) {
          ++NumSkippedSafety;
          return P;
        }

        // Check that loop bounds values dominate the preheader.
        // After unrolling/optimization, EndVal might be computed inside
        // the loop body. Try to hoist it to the preheader.
        // If hoisting fails, we skip the boundary check — llvm.prefetch
        // is non-faulting, so out-of-bounds prefetches are harmless.
        auto LoopLB = C.L->getBounds(*SE);
        if (!LoopLB) {
          ++NumSkippedSafety;
          return P;
        }
        Value *EndVal = &LoopLB->getFinalIVValue();
        bool CanBoundCheck = true;
        if (auto *EndInst = dyn_cast<Instruction>(EndVal)) {
          if (!DT->dominates(EndInst, Preheader->getTerminator())) {
            bool Changed = false;
            if (!C.L->makeLoopInvariant(EndInst, Changed))
              CanBoundCheck = false;
          }
        }

        P.Dir = PrefetchDirection::DirectionBIndirect;
        P.TargetLoop = C.L;
        P.IndexDistance = k;
        P.DataDistance = n;
        P.CanBoundCheck = CanBoundCheck;

        LLVM_DEBUG({
          dbgs() << "  [DirectionBIndirect] k=" << k << " n=" << n
                 << " IterTime=" << IterTime;
          if (P.Indirect.IndexLoad) {
            const LoadProfileEntry *IP = getLoadProfile(P.Indirect.IndexLoad);
            dbgs() << " IndexLat=" << (IP ? IP->AvgLatency : 0);
          }
          dbgs() << " DataLat=" << TargetProfile->AvgLatency << "\n";
        });

        return P;
      }

      LLVM_DEBUG(dbgs() << "  Indirect access analysis failed, skipping\n");
      ++NumSkippedDistance;
      return P;
    }

    // Check stride is large enough.
    // For HIP09/HIP12, MinPrefetchStride=1024. This is designed for
    // hardware prefetcher interaction (avoid interfering with HW prefetcher
    // on small strides). For software prefetch, the threshold should be
    // lower — we should prefetch any strided access that causes cache misses.
    // Use a lower threshold: prefetch if stride >= CacheLineSize (64 bytes).
    unsigned TargetMinStride = TTI->getMinPrefetchStride(0, 0, 0, false);
    unsigned CacheLineSize = TTI->getCacheLineSize();
    if (CacheLineSize > 0 && CacheLineSize < TargetMinStride)
      TargetMinStride = CacheLineSize;  // Lower threshold: at least 1 cache line
    if (TargetMinStride > 1) {
      const auto *ConstStride = dyn_cast<SCEVConstant>(AddRec->getStepRecurrence(*SE));
      if (!ConstStride) {
        // Non-constant stride (e.g., runtime parameter like cols).
        // If the load is delinquent (from profile), prefetch it regardless
        // of stride — the profile tells us it causes cache misses.
        LLVM_DEBUG(dbgs() << "  Non-constant stride, but load is delinquent, "
                          << "continuing without stride check\n");
      } else {
        unsigned AbsStride = std::abs(ConstStride->getAPInt().getSExtValue());
        if (TargetMinStride > AbsStride) {
          LLVM_DEBUG(dbgs() << "  Stride " << AbsStride << " < min "
                            << TargetMinStride << ", skipping\n");
          ++NumSkippedDistance;
          return P;
        }
      }
    }

    unsigned IterTime = estimateIterationTime(C.L);
    LLVM_DEBUG(dbgs() << "  [findPlacement] IterTime=" << IterTime << "\n");
    if (IterTime == 0) {
      ++NumSkippedDistance;
      return P;
    }

    unsigned Distance = estimateDistance(C, IterTime);
    LLVM_DEBUG(dbgs() << "  [findPlacement] Distance=" << Distance << "\n");
    if (Distance < 1) {
      ++NumSkippedDistance;
      return P;
    }

    unsigned MaxAhead = PrefetchMaxIterationsAhead > 0
                            ? PrefetchMaxIterationsAhead
                            : TTI->getMaxPrefetchIterationsAhead();
    LLVM_DEBUG(dbgs() << "  [findPlacement] MaxAhead=" << MaxAhead << "\n");
    if (Distance > MaxAhead) {
      LLVM_DEBUG(dbgs() << "    Distance " << Distance << " > max "
                        << MaxAhead << ", skipping\n");
      ++NumSkippedDistance;
      return P;
    }

    // Check trip count
    unsigned ConstantMaxTripCount = SE->getSmallConstantMaxTripCount(C.L);
    LLVM_DEBUG(dbgs() << "  [findPlacement] TripCount=" << ConstantMaxTripCount << "\n");
    if (ConstantMaxTripCount && ConstantMaxTripCount < Distance + 1) {
      LLVM_DEBUG(dbgs() << "  Trip count " << ConstantMaxTripCount
                        << " < distance+1 " << (Distance + 1)
                        << ", skipping\n");
      ++NumSkippedDistance;
      return P;
    }

    // Check that the prefetch address is safe to expand
    const SCEV *Stride = AddRec->getStepRecurrence(*SE);
    const SCEV *DistanceSCEV = SE->getConstant(APInt(64, Distance));
    const SCEV *OffsetSCEV = SE->getMulExpr(Stride, DistanceSCEV);
    const SCEV *PrefetchAddrSCEV = SE->getAddExpr(PtrSCEV, OffsetSCEV);

    BasicBlock *Preheader = C.L->getLoopPreheader();
    if (!Preheader) {
      LLVM_DEBUG(dbgs() << "  No preheader, skipping\n");
      ++NumSkippedSafety;
      return P;
    }

    SCEVExpander Expander(*SE, F.getParent()->getDataLayout(),
                          "prefetch_addr");
    if (!Expander.isSafeToExpand(PrefetchAddrSCEV)) {
      LLVM_DEBUG(dbgs() << "  Prefetch address not safe to expand, skipping\n");
      ++NumSkippedSafety;
      return P;
    }

    P.Dir = PrefetchDirection::DirectionB;
    P.TargetLoop = C.L;
    P.Distance = Distance;

    LLVM_DEBUG(dbgs() << "  [DirectionB] Loop="
                      << C.L->getHeader()->getName()
                      << " Distance=" << Distance
                      << " IterTime=" << IterTime
                      << " Latency=" << C.Profile.AvgLatency << "\n");

    return P;
  }

  // Direction A: Call-chain delay (for Layer 3 candidates not in any loop)
  if (C.Layer == CandidateLayer::CallChain && C.CallSite) {
    Function *Callee = C.CallSite->getCalledFunction();
    if (!Callee) {
      LLVM_DEBUG(dbgs() << "  [DirectionA] No direct callee, skipping\n");
      ++NumSkippedSafety;
      return P;
    }

    // Analyze callee slice
    PlacementDecision::CalleeSliceData SliceInfo;
    if (!analyzeCalleeSlice(Callee, C.Load, C.CallSite, nullptr, SliceInfo)) {
      LLVM_DEBUG(dbgs() << "  [DirectionA] Callee slice unsafe, skipping\n");
      ++NumSkippedSafety;
      return P;
    }

    if (!shouldPartialInline(Callee, C.CallSite)) {
      ++NumSkippedSafety;
      return P;
    }

    // Check instruction gap between call site and load
    unsigned MinInsns = PrefetchCallChainMinInsns;
    if (MinInsns == 0)
      MinInsns = C.Profile.AvgLatency;

    unsigned CallerInsns = countInsnsBefore(C.CallSite);
    auto It = CachedInfo.FuncInsns.find(Callee);
    unsigned CalleeInsns = (It != CachedInfo.FuncInsns.end())
                               ? It->second : 0;
    unsigned InsnsBetween = CallerInsns + CalleeInsns;

    LLVM_DEBUG({
      dbgs() << "  [DirectionA] MinInsns=" << MinInsns
             << " CallerInsns=" << CallerInsns
             << " CalleeInsns=" << CalleeInsns
             << " Total=" << InsnsBetween
             << (InsnsBetween >= MinInsns ? " [OK]" : " [too few]") << "\n";
    });

    if (InsnsBetween < MinInsns) {
      ++NumSkippedDistance;
      return P;
    }

    P.Dir = PrefetchDirection::DirectionA;
    P.Distance = 0;
    P.TargetLoop = nullptr;
    P.CalleeSlice = std::move(SliceInfo);

    LLVM_DEBUG(dbgs() << "  [DirectionA] CallSite in "
                      << C.CallSite->getFunction()->getName()
                      << " Distance=0\n");
    return P;
  }

  return P;
}

// ============================================================================
// Step 5: Profitability
// ============================================================================

unsigned UniversalDataPrefetch::computeSliceCostTTI(
    const SmallVectorImpl<Instruction *> &Slice) {
  // Compute total throughput cost (cycles) of cloned instructions using TTI
  unsigned TotalCost = 1; // +1 for prefetch instruction itself
  for (Instruction *I : Slice) {
    auto Cost = TTI->getInstructionCost(I, TTI::TCK_RecipThroughput);
    if (Cost.isValid()) {
      auto V = Cost.getValue();
      if (V && *V > 0)
        TotalCost += static_cast<unsigned>(*V);
    }
  }
  return TotalCost;
}

bool UniversalDataPrefetch::isProfitable(const PrefetchCandidate &C,
                                          unsigned SliceSize,
                                          const PlacementDecision &P) {
  // Coverage check: if the prefetch distance cannot cover the load latency,
  // the prefetch will arrive too late to be useful. This adds overhead
  // without benefit, so skip it.
  // coverage = distance_iterations * iteration_time (cycles)
  // The PrefetchDistanceFactor already scales the distance, so we compare
  // coverage against latency * factor (not raw latency) to avoid being
  // too aggressive — the factor includes a safety margin by design.
  if (P.TargetLoop && C.Profile.AvgLatency > 0) {
    unsigned IterTime = estimateIterationTime(P.TargetLoop);
    if (IterTime > 0) {
      unsigned Dist = P.Distance;
      if (P.Dir == PrefetchDirection::DirectionBIndirect)
        Dist = P.DataDistance;
      unsigned Coverage = Dist * IterTime;
      // Allow coverage >= 50% of latency (prefetch still partially useful
      // even if it doesn't fully cover the latency — it reduces miss penalty)
      unsigned NeededLatency = (unsigned)(C.Profile.AvgLatency * 0.5f);
      if (Coverage < NeededLatency) {
        LLVM_DEBUG(dbgs() << "  [Profitability] Coverage " << Coverage
                          << " < 50% latency " << NeededLatency
                          << " (dist=" << Dist << " iterTime=" << IterTime
                          << "), skipping\n");
        ++NumSkippedDistance;
        return false;
      }
    }
  }

  // Benefit: latency saved per occurrence * execution count
  float Benefit = (float)C.Profile.AvgLatency * C.Profile.Count;

  // Overhead computation using TTI instruction cost when available
  float Overhead;

  if (P.Dir == PrefetchDirection::DirectionBIndirect &&
      P.Indirect.IndexLoad) {
    // Two-level indirect: clone load accesses the index array (e.g. a[iv+n])
    // The clone load's cost depends on the index array's cache behavior.
    // Use the index load's profile latency if available (even if not
    // "delinquent" — L2 latency is still significant overhead).
    // If no profile, default to L1 latency (4 cycles).
    const LoadProfileEntry *IndexProfile =
        getLoadProfile(P.Indirect.IndexLoad);
    float CloneLoadCost = 4.0f; // default L1 latency
    if (IndexProfile)
      CloneLoadCost = (float)IndexProfile->AvgLatency;

    // With ring buffer, the ahead-load is a single stride-1 stream that
    // the HW prefetcher tracks efficiently. Clone load cost drops to L1
    // latency. Ring buffer read + write add ~2 cycles (L1 cached).
    bool UseRingBuf = PrefetchUseRingBuffer && canUseRingBuffer(P);
    if (UseRingBuf) {
      CloneLoadCost = 4.0f; // L1 latency (HW prefetcher handles single stream)
      CloneLoadCost += 2.0f; // ring buffer read + write (L1 cached)
    }

    // Use TTI cost for the computation instructions
    unsigned ComputeCost = computeSliceCostTTI(P.Indirect.PreIndexInsts);
    ComputeCost += computeSliceCostTTI(P.Indirect.PostIndexInsts);
    // Clone load doesn't cause IPC degradation (it's a memory op, not ALU).
    // For two-level indirect, the clone load is the main overhead.
    // Use a lower IPC multiplier (3x) for ALU instructions since the
    // clone load cost already accounts for most of the overhead.
    Overhead = (CloneLoadCost * C.Profile.Count) +
               ((float)ComputeCost * C.Profile.Count * 
                (PrefetchIpcMultiplier * 0.6f));
  } else if (P.Dir == PrefetchDirection::DirectionBIndirect) {
    // Single-level indirect: only ALU overhead, no clone load.
    // Apply IPC degradation multiplier for loop body expansion.
    // TTI RecipThroughput returns 1 for most ALU ops, but real cost includes
    // pipeline stalls, instruction cache pressure, register pressure, etc.
    unsigned ComputeCost = computeSliceCostTTI(P.Indirect.PreIndexInsts);
    Overhead = (float)ComputeCost * C.Profile.Count * PrefetchIpcMultiplier;
  } else if (P.CalleeSlice && P.CalleeSlice->Safe) {
    // Partial inlining (Layer 2 or Direction A): TTI-based cost
    // Apply IPC degradation multiplier for loop body expansion.
    unsigned ComputeCost = computeSliceCostTTI(P.CalleeSlice->Slice);
    Overhead = (float)ComputeCost * C.Profile.Count * PrefetchIpcMultiplier;
  } else {
    // Direct SCEV-based: just prefetch instruction overhead
    Overhead = 1.0f * C.Profile.Count;
  }

  float Threshold = 1.5f;
  bool Profitable = Benefit > Overhead * Threshold;

  LLVM_DEBUG(dbgs() << "  [Profitability] Dir=" << (int)P.Dir
                    << " Benefit=" << Benefit
                    << " Overhead=" << Overhead
                    << " Threshold=" << Threshold
                    << " Profitable=" << (Profitable ? "yes" : "no") << "\n");

  if (!Profitable) {
    ++NumSkippedProfit;
    return false;
  }

  if (Budget == 0) {
    ++NumSkippedBudget;
    return false;
  }

  return true;
}

// ============================================================================
// Step 6: Code generation
// ============================================================================

// Check if the ring buffer approach is applicable for this candidate.
// The ring buffer replaces the original index load a[iv] with an L1-cached
// ring buffer read, using a single ahead-load a[iv+n] that the HW prefetcher
// can track as one stride-1 stream. This requires:
// - Two-level indirect (IndexLoad is present)
// - Index load is not volatile
// - No may-alias stores in the loop (ring buffer value must be correct)
// - Loop bounds are available
// - Data distance n >= 1
bool UniversalDataPrefetch::canUseRingBuffer(const PlacementDecision &P) {
  const IndirectAccessInfo &Info = P.Indirect;
  Loop *L = P.TargetLoop;

  if (!Info.IndexLoad || !Info.Valid)
    return false;

  if (P.DataDistance < 1)
    return false;

  // Reject volatile index load — can't replace it with ring buffer read
  if (Info.IndexLoad->isVolatile())
    return false;

  // Reject if there are may-alias stores in the loop.
  // The ring buffer replaces the original index load, so the ring buffer
  // value must be correct. If a store may-alias with the index load,
  // the ring buffer value could be stale.
  MemoryLocation IndexLoc = MemoryLocation::get(Info.IndexLoad);
  for (BasicBlock *BB : L->blocks()) {
    for (Instruction &I : *BB) {
      if (auto *SI = dyn_cast<StoreInst>(&I)) {
        MemoryLocation StoreLoc = MemoryLocation::get(SI);
        if (AA->alias(IndexLoc, StoreLoc) != AliasResult::NoAlias) {
          LLVM_DEBUG(dbgs() << "  [RingBuffer] Rejecting: may-alias store in "
                            << "loop\n");
          return false;
        }
      }
    }
  }

  // Check loop bounds are available
  auto LoopLB = L->getBounds(*SE);
  if (!LoopLB)
    return false;

  // Only use ring buffer when the index load has high latency (L3/DRAM).
  // For L1/L2 index loads, the clone load is cheap and the ring buffer
  // overhead (read + write + ALU) makes it slower.
  const LoadProfileEntry *IndexProfile = getLoadProfile(Info.IndexLoad);
  if (!IndexProfile || IndexProfile->AvgLatency < PrefetchRingBufferMinLatency) {
    LLVM_DEBUG({
      dbgs() << "  [RingBuffer] Rejecting: index latency too low (";
      if (IndexProfile)
        dbgs() << IndexProfile->AvgLatency;
      else
        dbgs() << "no profile";
      dbgs() << " < " << PrefetchRingBufferMinLatency << ")\n";
    });
    return false;
  }

  return true;
}

// Generate prefetch code using a ring buffer for two-level indirect (b[a[i]]).
//
// The ring buffer eliminates the clone load overhead by:
// 1. Replacing the original index load a[iv] with an L1-cached ring buffer read
// 2. Using a single ahead-load a[iv+n] to fill the ring buffer
// 3. The HW prefetcher tracks the single ahead-load stream efficiently
//
// Generated code structure:
//
// Preheader:
//   ring = alloca [n x elem_ty]   // ring buffer on stack
//   // Initialize: load a[0..n-1] sequentially (HW prefetcher friendly)
//   ring[0] = load &a[start]
//   ring[1] = load &a[start+step]
//   ...
//   ring[n-1] = load &a[start+(n-1)*step]
//
// Loop header (inserted before original index load):
//   cached_idx = ring[iv % n]        // = a[iv], L1-cached read
//   safe_iv = clamp(iv + n*step, bound)  // boundary check
//   future_idx = load &a[safe_iv]    // = a[iv+n], the only memory load for a[]
//   ring[iv % n] = future_idx        // store for future use
//   // Clone post-index instructions with future_idx → &b[future_idx]
//   prefetch &b[future_idx]          // data prefetch
//   // Replace original index load a[iv] with cached_idx
bool UniversalDataPrefetch::generateIndirectPrefetchCodeWithRingBuffer(
    PrefetchCandidate &C, const PlacementDecision &P) {
  Loop *L = P.TargetLoop;
  const IndirectAccessInfo &Info = P.Indirect;
  unsigned n = P.DataDistance;

  LLVM_DEBUG({
    dbgs() << "[UniversalPrefetch] === Step 6: Ring Buffer Code Gen ===\n";
    dbgs() << "  Direction: B-Indirect (ring buffer)\n";
    dbgs() << "  TargetLoop: " << L->getHeader()->getName() << "\n";
    dbgs() << "  RingBuffer size: " << n << "\n";
  });

  BasicBlock *Preheader = L->getLoopPreheader();
  BasicBlock *Header = L->getHeader();
  Module *M = F.getParent();

  if (!Preheader) {
    ++NumSkippedSafety;
    return false;
  }

  // Get loop bounds
  auto LoopLB = L->getBounds(*SE);
  if (!LoopLB) {
    ++NumSkippedSafety;
    return false;
  }
  Value *StartVal = &LoopLB->getInitialIVValue();
  Value *EndVal = &LoopLB->getFinalIVValue();

  // Get index load's pointer SCEV (must be AddRec — checked in analysis)
  Value *IndexLoadPtr = Info.IndexLoad->getPointerOperand();
  const SCEV *IndexPtrSCEV = SE->getSCEV(IndexLoadPtr);
  const SCEVAddRecExpr *IndexAddRec = dyn_cast<SCEVAddRecExpr>(IndexPtrSCEV);
  if (!IndexAddRec || !IndexAddRec->isAffine()) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: index ptr not affine AddRec\n");
    ++NumSkippedSafety;
    return false;
  }

  const SCEV *StrideSCEV = IndexAddRec->getStepRecurrence(*SE);
  const SCEV *BaseSCEV = IndexAddRec->getStart();

  SCEVExpander Expander(*SE, M->getDataLayout(), "ring");
  if (!Expander.isSafeToExpand(BaseSCEV) || !Expander.isSafeToExpand(StrideSCEV)) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: SCEV not safe to expand\n");
    ++NumSkippedSafety;
    return false;
  }

  // ========================================================================
  // Part 0: Allocate ring buffer in function entry block
  // ========================================================================
  Type *ElemTy = Info.IndexLoad->getType();
  Type *RingTy = ArrayType::get(ElemTy, n);

  BasicBlock &EntryBlock = F.getEntryBlock();
  IRBuilder<> EntryBuilder(&EntryBlock, EntryBlock.getFirstInsertionPt());
  AllocaInst *RingBuf = EntryBuilder.CreateAlloca(
      RingTy, nullptr, "prefetch_ring");
  RingBuf->setAlignment(Align(M->getDataLayout().getTypeAllocSize(ElemTy)));

  // ========================================================================
  // Part 1: Initialize ring buffer in preheader
  // Sequentially load a[start], a[start+step], ..., a[start+(n-1)*step]
  // These are sequential loads — HW prefetcher handles them efficiently.
  // ========================================================================
  IRBuilder<> PreBuilder(Preheader->getTerminator());

  // Expand base address: &a[StartVal]
  Value *BasePtr = Expander.expandCodeFor(
      BaseSCEV, PreBuilder.getPtrTy(), Preheader->getTerminator());

  // Expand stride value (bytes per iteration)
  Value *StrideVal = Expander.expandCodeFor(
      StrideSCEV, PreBuilder.getInt64Ty(), Preheader->getTerminator());

  // Initialize: for j = 0 to n-1, ring[j] = load a[StartVal + j*step]
  Value *CurPtr = BasePtr;
  for (unsigned j = 0; j < n; ++j) {
    // Load from current position
    Value *Val = PreBuilder.CreateLoad(
        ElemTy, CurPtr, "ring_init." + Twine(j));

    // Store into ring[j]
    Value *SlotPtr = PreBuilder.CreateGEP(
        RingTy, RingBuf,
        {PreBuilder.getInt32(0), PreBuilder.getInt32(j)},
        "ring_slot." + Twine(j));
    PreBuilder.CreateStore(Val, SlotPtr);

    // Advance pointer by stride (byte-level GEP)
    if (j + 1 < n) {
      CurPtr = PreBuilder.CreateGEP(
          PreBuilder.getInt8Ty(), CurPtr, StrideVal,
          "ring_ptr.next." + Twine(j));
    }
  }

  LLVM_DEBUG(dbgs() << "  Ring buffer initialized with " << n
                    << " elements\n");

  // ========================================================================
  // Part 2: Ring buffer read + ahead-load + data prefetch in loop header
  // ========================================================================
  // Insert at the first insertion point (after PHI nodes).
  // This is before the original index load, so CachedIdx dominates all
  // uses of the original index load.
  Instruction *InsertPt = &*Header->getFirstInsertionPt();
  IRBuilder<> Builder(InsertPt);

  Function *PrefetchFunc = Intrinsic::getDeclaration(
      M, Intrinsic::prefetch, Builder.getPtrTy());

  PHINode *IV = Info.IV;
  Type *IVTy = IV->getType();
  if (!IVTy->isIntegerTy()) {
    ++NumSkippedSafety;
    return false;
  }

  // Compute ring buffer index: ((iv - start) / |step|) % n
  // The IV may have a non-unit step (e.g., unrolled loop with step=2),
  // so we must compute the iteration number, not use IV directly.
  Value *RingIdx;
  {
    // offset = (iv - start) for positive step, (start - iv) for negative
    Value *Offset;
    if (Info.PositiveStep)
      Offset = Builder.CreateSub(IV, StartVal, "ring_offset");
    else
      Offset = Builder.CreateSub(StartVal, IV, "ring_offset");

    // iter = offset / |step| (exact unsigned division)
    Constant *AbsStepC = ConstantInt::get(IVTy, Info.Step);
    Value *Iter = Builder.CreateUDiv(Offset, AbsStepC, "ring_iter");

    // ring_idx = iter % n (or iter & (n-1) for power-of-2)
    if (isPowerOf2_64(n)) {
      RingIdx = Builder.CreateAnd(
          Iter, ConstantInt::get(IVTy, n - 1), "ring_idx");
    } else {
      RingIdx = Builder.CreateURem(
          Iter, ConstantInt::get(IVTy, n), "ring_idx");
    }
  }

  // Read ring[iv % n] → cached_idx (= a[iv], loaded n iterations ago)
  Value *ReadSlot = Builder.CreateGEP(
      RingTy, RingBuf, {Builder.getInt32(0), RingIdx}, "ring_read");
  LoadInst *CachedIdx = Builder.CreateLoad(
      ElemTy, ReadSlot, "cached_idx");

  LLVM_DEBUG(dbgs() << "  Ring buffer read: " << *CachedIdx << "\n");

  // Compute safe_iv = clamp(iv + n*step, bound) for boundary check
  Constant *OffsetVal = ConstantInt::getSigned(
      IVTy, Info.PositiveStep ? (int64_t)n * Info.Step
                               : -(int64_t)n * Info.Step);
  Value *AdvancedIV = Builder.CreateAdd(IV, OffsetVal, "iv_advanced");

  Constant *StepC = ConstantInt::getSigned(IVTy, Info.Step);
  Value *Bound;
  if (Info.PositiveStep) {
    Bound = Builder.CreateSub(EndVal, StepC, "loop_bound");
  } else {
    Bound = Builder.CreateAdd(EndVal, StepC, "loop_bound");
  }

  Value *Cmp = Builder.CreateICmp(
      Info.PositiveStep ? CmpInst::ICMP_SLT : CmpInst::ICMP_SGT,
      AdvancedIV, Bound, "bound_check");
  Value *SafeIV = Builder.CreateSelect(Cmp, AdvancedIV, Bound, "safe_iv");

  LLVM_DEBUG(dbgs() << "  SafeIV: " << *SafeIV << "\n");

  // Clone PreIndexInsts with SafeIV → compute &a[safe_iv]
  DenseMap<Value *, Value *> VMap;
  VMap[IV] = SafeIV;

  for (Instruction *I : Info.PreIndexInsts) {
    Instruction *Clone = I->clone();
    Clone->setDebugLoc(DebugLoc());
    Clone->setName(I->getName() + ".rb");
    Builder.Insert(Clone);
    for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
      Value *Op = Clone->getOperand(OpIdx);
      auto It = VMap.find(Op);
      if (It != VMap.end())
        Clone->setOperand(OpIdx, It->second);
    }
    VMap[I] = Clone;
    LLVM_DEBUG(dbgs() << "  Cloned pre-index: " << *Clone << "\n");
  }

  // Ahead-load: load a[safe_iv] — the ONLY memory load for array a[]
  // This is a stride-1 stream that the HW prefetcher tracks efficiently.
  Value *OrigIndexPtr = Info.IndexLoad->getPointerOperand();
  Value *NewIndexPtr = VMap.lookup(OrigIndexPtr);
  if (!NewIndexPtr) {
    Value *Stripped = OrigIndexPtr->stripPointerCasts();
    if (auto *StrippedInst = dyn_cast<Instruction>(Stripped))
      NewIndexPtr = VMap.lookup(StrippedInst);
  }
  if (!NewIndexPtr || NewIndexPtr == OrigIndexPtr) {
    LLVM_DEBUG(dbgs() << "  Cannot find transformed index ptr\n");
    ++NumSkippedSafety;
    return false;
  }

  LoadInst *AheadLoad = cast<LoadInst>(Info.IndexLoad->clone());
  AheadLoad->setDebugLoc(DebugLoc());
  AheadLoad->setName(Info.IndexLoad->getName() + ".ahead");
  AheadLoad->setOperand(0, NewIndexPtr);
  Builder.Insert(AheadLoad);
  VMap[Info.IndexLoad] = AheadLoad;

  LLVM_DEBUG(dbgs() << "  Ahead-load: " << *AheadLoad << "\n");

  // Store ahead-load into ring[iv % n] for future use (n iterations later)
  Builder.CreateStore(AheadLoad, ReadSlot);

  // Clone PostIndexInsts with AheadLoad → compute &b[ahead_load]
  for (Instruction *I : Info.PostIndexInsts) {
    Instruction *Clone = I->clone();
    Clone->setDebugLoc(DebugLoc());
    Clone->setName(I->getName() + ".rb");
    Builder.Insert(Clone);
    for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
      Value *Op = Clone->getOperand(OpIdx);
      auto It = VMap.find(Op);
      if (It != VMap.end())
        Clone->setOperand(OpIdx, It->second);
    }
    VMap[I] = Clone;
    LLVM_DEBUG(dbgs() << "  Cloned post-index: " << *Clone << "\n");
  }

  // Compute data prefetch address
  Value *DataPrefetchAddr = nullptr;
  if (!Info.PostIndexInsts.empty())
    DataPrefetchAddr = VMap.lookup(Info.PostIndexInsts.back());
  if (!DataPrefetchAddr) {
    Value *TargetPtr = C.Load->getPointerOperand()->stripPointerCasts();
    DataPrefetchAddr = VMap.lookup(TargetPtr);
  }
  if (!DataPrefetchAddr) {
    LLVM_DEBUG(dbgs() << "  Cannot determine data prefetch address\n");
    ++NumSkippedSafety;
    return false;
  }

  Value *DataPrefetchPtr = Builder.CreateBitOrPointerCast(
      DataPrefetchAddr, Builder.getPtrTy());

  // Insert data prefetch: prefetch b[a[iv+n]]
  CallInst *DataPrefetch = Builder.CreateCall(
      PrefetchFunc,
      {DataPrefetchPtr, Builder.getInt32(0),  // read
       Builder.getInt32(3),                     // high locality
       Builder.getInt32(1)});                   // data cache

  LLVM_DEBUG(dbgs() << "  Inserted data prefetch: " << *DataPrefetch << "\n");

  // ========================================================================
  // Part 3: Index prefetch (if index load is delinquent)
  // With ring buffer, the ahead-load a[iv+n] is the only memory load for
  // array a[]. If the index array is large (L3/DRAM), prefetch ahead for
  // the ahead-load: prefetch &a[iv + 2n] to cover future ahead-loads.
  // ========================================================================
  if (P.IndexDistance > 0) {
    // Index prefetch at distance 2n: covers the ahead-load n iterations ahead
    unsigned k = 2 * n;
    unsigned MaxAhead = PrefetchMaxIterationsAhead > 0
                            ? PrefetchMaxIterationsAhead
                            : TTI->getMaxPrefetchIterationsAhead();
    if (k <= MaxAhead) {
      const SCEV *kSCEV = SE->getConstant(APInt(64, k));
      const SCEV *IndexOffsetSCEV = SE->getMulExpr(StrideSCEV, kSCEV);
      const SCEV *IndexPrefetchAddrSCEV =
          SE->getAddExpr(IndexPtrSCEV, IndexOffsetSCEV);

      if (Expander.isSafeToExpand(IndexPrefetchAddrSCEV)) {
        Value *IndexPrefetchAddr = Expander.expandCodeFor(
            IndexPrefetchAddrSCEV, Builder.getPtrTy(), InsertPt);
        CallInst *IndexPrefetch = Builder.CreateCall(
            PrefetchFunc,
            {IndexPrefetchAddr, Builder.getInt32(0),  // read
             Builder.getInt32(3),                      // high locality
             Builder.getInt32(1)});                    // data cache
        LLVM_DEBUG(dbgs() << "  Inserted index prefetch: "
                          << *IndexPrefetch << "\n");
        --Budget;
      }
    }
  }

  // ========================================================================
  // Part 4: Replace original index load with ring buffer read
  // CachedIdx (in header) dominates all uses of Info.IndexLoad (in loop body).
  // After replacement, the original index load becomes dead → DCE removes it.
  // ========================================================================
  Info.IndexLoad->replaceAllUsesWith(CachedIdx);
  LLVM_DEBUG(dbgs() << "  Replaced index load " << *Info.IndexLoad
                    << " with " << *CachedIdx << "\n");

  // Update statistics and budget
  Budget -= 1; // One data prefetch (index prefetch already decremented above)
  NumPrefetchesDirBIndirect += P.IndexDistance > 0 ? 2 : 1;
  ++NumRingBuffersUsed;

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "RingBufferPrefetchInserted", C.Load)
            << "Inserted ring buffer indirect prefetch (size="
            << ore::NV("RingSize", n)
            << ", data distance=" << ore::NV("n", n) << ")");

  return true;
}

bool UniversalDataPrefetch::generateIndirectPrefetchCode(
    PrefetchCandidate &C, const PlacementDecision &P) {
  Loop *L = P.TargetLoop;
  const IndirectAccessInfo &Info = P.Indirect;
  unsigned k = P.IndexDistance;
  unsigned n = P.DataDistance;

  // Try ring buffer approach first for two-level indirect (b[a[i]] pattern)
  if (PrefetchUseRingBuffer && Info.IndexLoad && canUseRingBuffer(P)) {
    if (generateIndirectPrefetchCodeWithRingBuffer(C, P))
      return true;
    LLVM_DEBUG(dbgs() << "  Ring buffer generation failed, falling back "
                      << "to clone-load approach\n");
  }

  LLVM_DEBUG({
    dbgs() << "[UniversalPrefetch] === Step 6: Indirect Code Generation ===\n";
    dbgs() << "  Direction: B-Indirect (two-level prefetch)\n";
    dbgs() << "  TargetLoop: " << L->getHeader()->getName() << "\n";
    dbgs() << "  IndexDistance (k): " << k << "\n";
    dbgs() << "  DataDistance (k+n): " << n << "\n";
  });

  // Get the loop preheader and header for insertion
  BasicBlock *Header = L->getHeader();
  Instruction *InsertPt = &*Header->getFirstInsertionPt();
  IRBuilder<> Builder(InsertPt);

  Module *M = F.getParent();
  Function *PrefetchFunc = Intrinsic::getDeclaration(
      M, Intrinsic::prefetch, Builder.getPtrTy());

  // Get loop bounds for boundary checking
  auto LoopLB = L->getBounds(*SE);
  if (!LoopLB) {
    LLVM_DEBUG(dbgs() << "  Cannot get loop bounds for boundary check\n");
    ++NumSkippedSafety;
    return false;
  }

  Value *StartVal = &LoopLB->getInitialIVValue();
  Value *EndVal = &LoopLB->getFinalIVValue();
  Value *StepVal = LoopLB->getStepValue();

  // ========================================================================
  // Part 1: Index prefetch (distance k, no boundary check needed)
  // Only when there's an index load (two-level pattern).
  // ========================================================================
  if (Info.IndexLoad && k > 0) {
    // prefetch &a[iv + k]
    // The index load's pointer is SCEV-analyzable (&a[iv] is affine).

  Value *IndexLoadPtr = Info.IndexLoad->getPointerOperand();
  const SCEV *IndexPtrSCEV = SE->getSCEV(IndexLoadPtr);
  const SCEVAddRecExpr *IndexAddRec = cast<SCEVAddRecExpr>(IndexPtrSCEV);

  // Compute &a[iv + k] = base + k * stride
  const SCEV *IndexStride = IndexAddRec->getStepRecurrence(*SE);
  const SCEV *kSCEV = SE->getConstant(APInt(64, k));
  const SCEV *IndexOffsetSCEV = SE->getMulExpr(IndexStride, kSCEV);
  const SCEV *IndexPrefetchAddrSCEV = SE->getAddExpr(IndexPtrSCEV, IndexOffsetSCEV);

  SCEVExpander Expander(*SE, M->getDataLayout(), "prefetch");
  if (!Expander.isSafeToExpand(IndexPrefetchAddrSCEV)) {
    LLVM_DEBUG(dbgs() << "  Index prefetch addr not safe to expand\n");
    ++NumSkippedSafety;
    return false;
  }

  Value *IndexPrefetchAddr = Expander.expandCodeFor(
      IndexPrefetchAddrSCEV, Builder.getPtrTy(), InsertPt);

  // Insert index prefetch
  CallInst *IndexPrefetch = Builder.CreateCall(
      PrefetchFunc,
      {IndexPrefetchAddr, Builder.getInt32(0),  // read
       Builder.getInt32(3),                      // high locality
       Builder.getInt32(1)});                    // data cache

  LLVM_DEBUG(dbgs() << "  Inserted index prefetch: " << *IndexPrefetch << "\n");
  } // end if (Info.IndexLoad && k > 0)

  // ========================================================================
  // Part 2: Data prefetch (distance n, needs boundary check)
  // ========================================================================

  // Get IV type
  PHINode *IV = Info.IV;
  Type *IVTy = IV->getType();
  if (!IVTy->isIntegerTy()) {
    LLVM_DEBUG(dbgs() << "  IV is not integer type\n");
    ++NumSkippedSafety;
    return false;
  }

  // Compute advanced IV value: iv + (k+n) * step
  Constant *OffsetVal = ConstantInt::getSigned(
      IVTy, Info.PositiveStep ? (int64_t)n * Info.Step
                               : -(int64_t)n * Info.Step);
  Value *AdvancedIV = Builder.CreateAdd(IV, OffsetVal, "iv_advanced");

  // Boundary check: clamp to bound
  // bound = EndVal - Step (for positive step) or EndVal + Step (for negative)
  // If CanBoundCheck is false (EndVal not available), skip clamping —
  // llvm.prefetch is non-faulting, so out-of-bounds prefetches are harmless.
  Value *SafeIV = AdvancedIV;
  if (P.CanBoundCheck) {
    Value *Bound = nullptr;
    {
      IRBuilder<> PreBuilder(L->getLoopPreheader()->getTerminator());
      if (Info.PositiveStep) {
        Constant *StepC = ConstantInt::getSigned(IVTy, Info.Step);
        Bound = PreBuilder.CreateSub(EndVal, StepC, "loop_bound");
      } else {
        Constant *StepC = ConstantInt::getSigned(IVTy, Info.Step);
        Bound = PreBuilder.CreateAdd(EndVal, StepC, "loop_bound");
      }
    }

    Value *Cmp = Builder.CreateICmp(
        Info.PositiveStep ? CmpInst::ICMP_SLT : CmpInst::ICMP_SGT,
        AdvancedIV, Bound, "bound_check");
    SafeIV = Builder.CreateSelect(Cmp, AdvancedIV, Bound, "safe_iv");

    LLVM_DEBUG(dbgs() << "  AdvancedIV: " << *AdvancedIV << "\n"
                      << "  Bound: " << *Bound << "\n"
                      << "  SafeIV: " << *SafeIV << "\n");
  } else {
    LLVM_DEBUG(dbgs() << "  Skipping boundary check (EndVal not available)\n"
                      << "  SafeIV (no clamp): " << *SafeIV << "\n");
  }

  // Clone PreIndexInsts: replace IV with SafeIV
  DenseMap<Value *, Value *> VMap;
  VMap[IV] = SafeIV;

  for (Instruction *I : Info.PreIndexInsts) {
    Instruction *Clone = I->clone();
    Clone->setDebugLoc(DebugLoc());
    Clone->setName(I->getName() + ".pref");
    Builder.Insert(Clone);

    // Remap operands
    for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
      Value *Op = Clone->getOperand(OpIdx);
      auto It = VMap.find(Op);
      if (It != VMap.end())
        Clone->setOperand(OpIdx, It->second);
    }
    VMap[I] = Clone;
    LLVM_DEBUG(dbgs() << "  Cloned pre-index: " << *Clone << "\n");
  }

  // Clone the index load (if present) and post-index instructions
  if (Info.IndexLoad) {
    // Clone the index load with the new pointer
    Value *OrigIndexPtr = Info.IndexLoad->getPointerOperand();
    Value *NewIndexPtr = VMap.lookup(OrigIndexPtr);
    if (!NewIndexPtr) {
      Value *Stripped = OrigIndexPtr->stripPointerCasts();
      if (auto *StrippedInst = dyn_cast<Instruction>(Stripped))
        NewIndexPtr = VMap.lookup(StrippedInst);
    }

    if (!NewIndexPtr || NewIndexPtr == OrigIndexPtr) {
      LLVM_DEBUG(dbgs() << "  Cannot find transformed index load pointer\n");
      ++NumSkippedSafety;
      return false;
    }

    LoadInst *ClonedIndexLoad = cast<LoadInst>(Info.IndexLoad->clone());
    ClonedIndexLoad->setDebugLoc(DebugLoc());
    ClonedIndexLoad->setName(Info.IndexLoad->getName() + ".pref");
    ClonedIndexLoad->setOperand(0, NewIndexPtr);
    Builder.Insert(ClonedIndexLoad);
    VMap[Info.IndexLoad] = ClonedIndexLoad;
    LLVM_DEBUG(dbgs() << "  Cloned index load: " << *ClonedIndexLoad << "\n");

    // Clone PostIndexInsts: replace IndexLoad with ClonedIndexLoad
    for (Instruction *I : Info.PostIndexInsts) {
      Instruction *Clone = I->clone();
      Clone->setDebugLoc(DebugLoc());
      Clone->setName(I->getName() + ".pref");
      Builder.Insert(Clone);
      for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
        Value *Op = Clone->getOperand(OpIdx);
        auto It = VMap.find(Op);
        if (It != VMap.end())
          Clone->setOperand(OpIdx, It->second);
      }
      VMap[I] = Clone;
      LLVM_DEBUG(dbgs() << "  Cloned post-index: " << *Clone << "\n");
    }
  }

  // The data prefetch address is the result of the last cloned instruction
  // in PostIndexInsts (which computes &b[a[iv+n]*16]).
  // If PostIndexInsts is empty, the data address is ClonedIndexLoad itself
  // (e.g., b[a[i]] where b is the same as a).
  Value *DataPrefetchAddr = nullptr;
  if (!Info.PostIndexInsts.empty()) {
    DataPrefetchAddr = VMap.lookup(Info.PostIndexInsts.back());
  }
  if (!DataPrefetchAddr) {
    // The target load's pointer is directly the index load or a simple GEP
    Value *TargetPtr = C.Load->getPointerOperand()->stripPointerCasts();
    DataPrefetchAddr = VMap.lookup(TargetPtr);
  }
  if (!DataPrefetchAddr) {
    LLVM_DEBUG(dbgs() << "  Cannot determine data prefetch address\n");
    ++NumSkippedSafety;
    return false;
  }

  // Cast to i8* for prefetch
  Value *DataPrefetchPtr = Builder.CreateBitOrPointerCast(
      DataPrefetchAddr, Builder.getPtrTy());

  // Insert data prefetch
  CallInst *DataPrefetch = Builder.CreateCall(
      PrefetchFunc,
      {DataPrefetchPtr, Builder.getInt32(0),  // read
       Builder.getInt32(3),                    // high locality
       Builder.getInt32(1)});                  // data cache

  LLVM_DEBUG(dbgs() << "  Inserted data prefetch: " << *DataPrefetch << "\n");

  Budget -= 2; // Two prefetches
  NumPrefetchesDirBIndirect += 2;

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "IndirectPrefetchInserted", C.Load)
            << "Inserted two-level indirect prefetch (index distance="
            << ore::NV("k", k) << ", data distance="
            << ore::NV("n", n) << ")");

  return true;
}

bool UniversalDataPrefetch::generateCode(PrefetchCandidate &C,
                                          const PlacementDecision &P) {
  if (P.Dir == PrefetchDirection::DirectionB) {
    // Direction B: Insert prefetch in loop for N-th iteration ahead
    Loop *L = P.TargetLoop;
    unsigned Distance = P.Distance;

    LLVM_DEBUG({
      dbgs() << "[UniversalPrefetch] === Step 6: Code Generation ===\n";
      dbgs() << "  Direction: B (loop-based)\n";
      dbgs() << "  TargetLoop: " << L->getHeader()->getName() << "\n";
      dbgs() << "  Distance: " << Distance << " iterations\n";
    });

    // Extract address slice for debugging/profiling
    SmallVector<Instruction *, 16> Slice;
    extractAddressSlice(C.Load, Slice);

    LLVM_DEBUG({
      dbgs() << "  Slice for load: " << *C.Load << "\n";
      for (auto *I : Slice)
        dbgs() << "    " << *I << "\n";
      dbgs() << "  Slice size: " << Slice.size() << " instructions\n";
    });

    // Compute the prefetch address using SCEV
    Value *LoadPtr = C.Load->getPointerOperand();
    const SCEV *PtrSCEV = SE->getSCEV(LoadPtr);
    const SCEVAddRecExpr *AddRec = cast<SCEVAddRecExpr>(PtrSCEV);

    // prefetch_addr = base + Distance * stride
    // For the prefetch, we need the address Distance iterations ahead.
    // Instead of using SCEVExpander (which can create complex code),
    // we compute the offset manually: Distance * stride_bytes.
    const SCEV *Stride = AddRec->getStepRecurrence(*SE);
    const SCEV *DistanceSCEV = SE->getConstant(APInt(64, Distance));
    const SCEV *OffsetSCEV = SE->getMulExpr(Stride, DistanceSCEV);
    const SCEV *PrefetchAddrSCEV = SE->getAddExpr(PtrSCEV, OffsetSCEV);

    // Expand the prefetch address in the loop preheader
    BasicBlock *Preheader = L->getLoopPreheader();
    // Insert prefetch intrinsic in the loop header, before the first
    // non-PHI instruction. Compute the address there to ensure all
    // loop variables are available.
    BasicBlock *Header = L->getHeader();
    Instruction *InsertPt = &*Header->getFirstInsertionPt();
    IRBuilder<> Builder(InsertPt);
    Type *I8PtrTy = Builder.getPtrTy();
    SCEVExpander Expander(*SE, F.getParent()->getDataLayout(),
                          "prefetch_addr");
    Value *PrefetchAddr = Expander.expandCodeFor(PrefetchAddrSCEV, I8PtrTy,
                                                  InsertPt);

    // llvm.prefetch(addr, read=0, locality=3, data=1)
    Function *PrefetchFunc = Intrinsic::getDeclaration(
        F.getParent(), Intrinsic::prefetch, PrefetchAddr->getType());
    CallInst *PrefetchCI = Builder.CreateCall(
        PrefetchFunc,
        {PrefetchAddr, Builder.getInt32(0),  // read
         Builder.getInt32(3),                 // high locality
         Builder.getInt32(1)});               // data cache

    --Budget;
    ++NumPrefetchesDirB;

    LLVM_DEBUG(dbgs() << "  Inserted prefetch: " << *PrefetchCI << "\n"
                      << "  Prefetch addr: " << *PrefetchAddr << "\n");

    ORE->emit(OptimizationRemark(DEBUG_TYPE, "PrefetchInserted", C.Load)
              << "Inserted prefetch for load (latency="
              << ore::NV("Latency", C.Profile.AvgLatency)
              << ", direction=B"
              << ", distance=" << ore::NV("Distance", Distance) << ")");

    return true;
  }

  if (P.Dir == PrefetchDirection::DirectionBIndirect) {
    return generateIndirectPrefetchCode(C, P);
  }

  if (P.Dir == PrefetchDirection::DirectionA) {
    // Direction A: Call-chain delay prefetch
    // Clone the safe address slice from callee to caller, insert prefetch
    // before the call site. Distance = 0 (one-shot, no loop).
    if (!P.CalleeSlice || !P.CalleeSlice->Safe) {
      ++NumSkippedSafety;
      return false;
    }
    return generatePartialInlinePrefetch(C, *P.CalleeSlice, nullptr, 0);
  }

  return false;
}

// ============================================================================
// Main entry point
// ============================================================================

bool UniversalDataPrefetch::run() {
  bool Changed = false;
  Budget = PrefetchBudgetPerFunction;

  LLVM_DEBUG({
    dbgs() << "[UniversalPrefetch] Processing function: " << F.getName()
           << " (profile=" << (SampleReader ? "yes" : "no") << ")\n";
  });

  if (PrefetchVerboseDump) {
    errs() << "[Prefetch] Function: " << F.getName()
           << " (profile=" << (SampleReader ? "yes" : "no") << ")\n";
  }

  // Phase 0: Precompute module-level info
  precomputeDelinquentInfo();

  // Step 1: Identify candidates
  std::vector<PrefetchCandidate> Candidates = identifyCandidates();
  if (Candidates.empty()) {
    LLVM_DEBUG(dbgs() << "  No candidates found.\n");
    return false;
  }

  // Process each candidate
  for (auto &C : Candidates) {
    LLVM_DEBUG(dbgs() << "\n[UniversalPrefetch] Processing candidate: "
                      << *C.Load << "\n");

    // Step 2: For Layer 2 (cross-function), try partial inlining.
    // Clone the safe address computation from the callee, offset the IV
    // by the prefetch distance, and insert a prefetch in the loop header.
    if (C.Layer == CandidateLayer::CrossFunction) {
      Function *Callee = C.CallSite->getCalledFunction();
      if (!Callee) {
        ++NumSkippedSafety;
        continue;
      }

      if (!shouldPartialInline(Callee, C.CallSite)) {
        ++NumSkippedSafety;
        continue;
      }

      // Analyze callee slice
      PlacementDecision::CalleeSliceData SliceInfo;
      if (!analyzeCalleeSlice(Callee, C.Load, C.CallSite, C.L, SliceInfo)) {
        LLVM_DEBUG(dbgs() << "  Layer 2: callee slice unsafe, skipping\n");
        ++NumSkippedSafety;
        continue;
      }

      // Compute prefetch distance
      unsigned IterTime = estimateIterationTime(C.L);
      if (IterTime == 0) {
        ++NumSkippedDistance;
        continue;
      }
      unsigned Distance = estimateDistance(C, IterTime);
      if (Distance < 1) {
        ++NumSkippedDistance;
        continue;
      }
      unsigned MaxAhead = PrefetchMaxIterationsAhead > 0
                              ? PrefetchMaxIterationsAhead
                              : TTI->getMaxPrefetchIterationsAhead();
      if (Distance > MaxAhead) {
        LLVM_DEBUG(dbgs() << "  Layer 2: distance " << Distance << " > max "
                          << MaxAhead << ", skipping\n");
        ++NumSkippedDistance;
        continue;
      }

      // Check trip count
      unsigned TripCount = SE->getSmallConstantMaxTripCount(C.L);
      if (TripCount && TripCount < Distance + 1) {
        ++NumSkippedDistance;
        continue;
      }

      // Check profitability with TTI-based cost model
      PlacementDecision P;
      P.Dir = PrefetchDirection::DirectionB; // reuse DirectionB for cost
      P.CalleeSlice = std::move(SliceInfo);
      unsigned SliceCost = computeSliceCostTTI(P.CalleeSlice->Slice);
      if (!isProfitable(C, SliceCost, P)) {
        continue;
      }

      // Generate code
      if (generatePartialInlinePrefetch(C, *P.CalleeSlice, C.L, Distance)) {
        Changed = true;
      }
      continue;
    }

    // Step 4: Find placement
    PlacementDecision P = findPlacement(C);
    if (P.Dir == PrefetchDirection::Skip) {
      LLVM_DEBUG(dbgs() << "  Skipped: no valid placement\n");
      continue;
    }

    // Step 5: Check profitability
    unsigned EffectiveSliceSize = C.SliceSize;
    if (P.Dir == PrefetchDirection::DirectionBIndirect) {
      // For indirect prefetch, the real overhead is the number of cloned
      // instructions, not just the address slice.
      EffectiveSliceSize = P.Indirect.PreIndexInsts.size() +
                           P.Indirect.PostIndexInsts.size() +
                           (P.Indirect.IndexLoad ? 1 : 0);
    }

    if (!isProfitable(C, EffectiveSliceSize, P)) {
      LLVM_DEBUG(dbgs() << "  Skipped: not profitable\n");
      continue;
    }

    // Step 6: Generate code
    if (generateCode(C, P)) {
      Changed = true;
    }
  }

  // Print summary
  LLVM_DEBUG({
    dbgs() << "\n[UniversalPrefetch] === Summary for " << F.getName()
           << " ===\n";
    dbgs() << "  Candidates: " << Candidates.size() << "\n";
    dbgs() << "  Prefetches inserted: "
           << (NumPrefetchesDirB + NumPrefetchesDirA) << "\n";
    dbgs() << "  Skipped (profit): " << NumSkippedProfit << "\n";
    dbgs() << "  Skipped (budget): " << NumSkippedBudget << "\n";
    dbgs() << "  Skipped (safety): " << NumSkippedSafety << "\n";
    dbgs() << "  Skipped (distance): " << NumSkippedDistance << "\n";
  });

  return Changed;
}

// ============================================================================
// Legacy pass wrapper
// ============================================================================

class UniversalDataPrefetchLegacyPass : public FunctionPass {
public:
  static char ID;
  std::string ProfileFileFromTM;

  UniversalDataPrefetchLegacyPass(StringRef ProfileFile = "")
      : FunctionPass(ID), ProfileFileFromTM(ProfileFile) {
    initializeUniversalDataPrefetchLegacyPassPass(
        *PassRegistry::getPassRegistry());
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.addRequired<AAResultsWrapperPass>();
    AU.addRequired<AssumptionCacheTracker>();
    AU.addRequired<DominatorTreeWrapperPass>();
    AU.addRequired<LoopInfoWrapperPass>();
    AU.addRequiredID(LoopSimplifyID);
    AU.addRequired<OptimizationRemarkEmitterWrapperPass>();
    AU.addRequired<ScalarEvolutionWrapperPass>();
    AU.addRequired<TargetTransformInfoWrapperPass>();
  }

  bool runOnFunction(Function &F) override {
    if (skipFunction(F))
      return false;

    auto *AA = &getAnalysis<AAResultsWrapperPass>().getAAResults();
    auto *AC = &getAnalysis<AssumptionCacheTracker>().getAssumptionCache(F);
    auto *DT = &getAnalysis<DominatorTreeWrapperPass>().getDomTree();
    auto *LI = &getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
    auto *SE = &getAnalysis<ScalarEvolutionWrapperPass>().getSE();
    auto *TTI = &getAnalysis<TargetTransformInfoWrapperPass>().getTTI(F);
    auto *ORE = &getAnalysis<OptimizationRemarkEmitterWrapperPass>().getORE();

    // If --prefetch-profile-file is not set but the TM provided a profile
    // file (from -fprofile-sample-use), use that as fallback.
    if (PrefetchProfileFile.empty() && !ProfileFileFromTM.empty())
      PrefetchProfileFile = ProfileFileFromTM;

    // Use module-level cached profile reader (loaded once per compilation)
    SampleProfileReader *Reader =
        UniversalDataPrefetch::getOrCreateProfileReader(F.getContext());

    UniversalDataPrefetch Impl(F, AA, AC, DT, LI, SE, TTI, ORE, Reader);
    return Impl.run();
  }
};

} // end anonymous namespace

char UniversalDataPrefetchLegacyPass::ID = 0;
INITIALIZE_PASS_BEGIN(UniversalDataPrefetchLegacyPass,
                      "universal-data-prefetch",
                      "Universal Data Prefetch", false, false)
INITIALIZE_PASS_DEPENDENCY(AAResultsWrapperPass)
INITIALIZE_PASS_DEPENDENCY(AssumptionCacheTracker)
INITIALIZE_PASS_DEPENDENCY(DominatorTreeWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LoopInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LoopSimplify)
INITIALIZE_PASS_DEPENDENCY(OptimizationRemarkEmitterWrapperPass)
INITIALIZE_PASS_DEPENDENCY(ScalarEvolutionWrapperPass)
INITIALIZE_PASS_DEPENDENCY(TargetTransformInfoWrapperPass)
INITIALIZE_PASS_END(UniversalDataPrefetchLegacyPass,
                    "universal-data-prefetch",
                    "Universal Data Prefetch", false, false)

FunctionPass *llvm::createUniversalDataPrefetchPass(StringRef ProfileFile) {
  return new UniversalDataPrefetchLegacyPass(ProfileFile);
}

// ============================================================================
// New PM pass
// ============================================================================

PreservedAnalyses
UniversalDataPrefetchPass::run(Function &F, FunctionAnalysisManager &AM) {
  auto &AA = AM.getResult<AAManager>(F);
  auto &AC = AM.getResult<AssumptionAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);
  auto &ORE = AM.getResult<OptimizationRemarkEmitterAnalysis>(F);

  // Use module-level cached profile reader (loaded once per compilation)
  SampleProfileReader *Reader =
      UniversalDataPrefetch::getOrCreateProfileReader(F.getContext());

  UniversalDataPrefetch Impl(F, &AA, &AC, &DT, &LI, &SE, &TTI, &ORE, Reader);
  bool Changed = Impl.run();

  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}

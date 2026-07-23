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
#include "llvm/ADT/Statistic.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/CodeMetrics.h"
#include "llvm/Analysis/LoopInfo.h"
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

#include <cmath>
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

// ============================================================================
// Statistics
// ============================================================================

STATISTIC(NumCandidatesTotal, "Total prefetch candidates identified");
STATISTIC(NumCandidatesLayer1, "Candidates from Layer 1 (loop-local)");
STATISTIC(NumCandidatesLayer2, "Candidates from Layer 2 (cross-function)");
STATISTIC(NumCandidatesLayer3, "Candidates from Layer 3 (call-chain)");
STATISTIC(NumPrefetchesDirB, "Prefetches inserted (Direction B, loop-based)");
STATISTIC(NumPrefetchesDirA, "Prefetches inserted (Direction A, call-chain)");
STATISTIC(NumPartialInlined, "Partial inlining performed");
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
enum class PrefetchDirection { Skip, DirectionA, DirectionB };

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

/// Placement decision for a candidate.
struct PlacementDecision {
  PrefetchDirection Dir = PrefetchDirection::Skip;
  Loop *TargetLoop = nullptr;
  unsigned Distance = 0; // Iterations ahead (Direction B) or 0 (Direction A)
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

  // Budget tracking
  unsigned Budget = 0;

  // --- Phase 0: Precompute ---
  void precomputeDelinquentInfo();

  // --- Step 1: Candidate identification ---
  std::vector<PrefetchCandidate> identifyCandidates();

  // --- Step 3: Address slice extraction ---
  void extractAddressSlice(LoadInst *Load,
                           SmallVectorImpl<Instruction *> &Slice);

  // --- Step 4: Placement decision ---
  PlacementDecision findPlacement(PrefetchCandidate &C);

  // --- Step 5: Profitability ---
  bool isProfitable(const PrefetchCandidate &C, unsigned SliceSize);

  // --- Step 6: Code generation ---
  bool generateCode(PrefetchCandidate &C, const PlacementDecision &P);

  // --- Helper functions ---
  const LoadProfileEntry *getLoadProfile(const Instruction *I);
  bool isDelinquentLoad(const Instruction *I);
  unsigned estimateIterationTime(Loop *L);
  unsigned estimateDistance(const PrefetchCandidate &C, unsigned IterTime);
};

DelinquentInfo UniversalDataPrefetch::CachedInfo;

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
  return FS->findLoadProfile(Off, Dis);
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

// ============================================================================
// Step 1: Candidate identification
// ============================================================================

std::vector<PrefetchCandidate> UniversalDataPrefetch::identifyCandidates() {
  std::vector<PrefetchCandidate> Candidates;

  LLVM_DEBUG(dbgs() << "[UniversalPrefetch] === Step 1: Candidate "
                       "Identification ===\n"
                    << "  Function: " << F.getName() << "\n");

  // --- Layer 1: Loop-local loads ---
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

              LLVM_DEBUG({
                dbgs() << "  [Layer1] Load: " << *LI
                       << " Latency=" << LPE->AvgLatency
                       << " Count=" << LPE->Count << "\n";
              });
            }
          }
        }
      }
    }
  }

  NumCandidatesTotal += Candidates.size();

  LLVM_DEBUG(dbgs() << "  Layer 1 candidates: " << Candidates.size() << "\n");

  return Candidates;
}

// ============================================================================
// Step 3: Address slice extraction
// ============================================================================

void UniversalDataPrefetch::extractAddressSlice(
    LoadInst *Load, SmallVectorImpl<Instruction *> &Slice) {
  SmallPtrSet<Instruction *, 32> Visited;
  SmallVector<Instruction *, 16> Worklist;

  // Start from the pointer operand
  Value *Ptr = Load->getPointerOperand()->stripPointerCasts();
  if (auto *I = dyn_cast<Instruction>(Ptr))
    Worklist.push_back(I);

  while (!Worklist.empty()) {
    Instruction *I = Worklist.pop_back_val();
    if (!I || Visited.count(I))
      continue;
    Visited.insert(I);

    // Stop at: function arguments, constants, globals
    if (isa<Argument>(I) || isa<Constant>(I) || isa<GlobalValue>(I))
      continue;

    Slice.push_back(I);

    // Recurse into operands
    for (Use &U : I->operands()) {
      if (auto *Op = dyn_cast<Instruction>(U.get()))
        if (!Visited.count(Op))
          Worklist.push_back(Op);
    }
  }
}

// ============================================================================
// Step 4: Placement decision
// ============================================================================

PlacementDecision UniversalDataPrefetch::findPlacement(
    PrefetchCandidate &C) {
  PlacementDecision P;

  // Direction B: Loop-based prefetch
  if (C.L) {
    // Check stride via SCEV
    Value *LoadPtr = C.Load->getPointerOperand();
    const SCEV *PtrSCEV = SE->getSCEV(LoadPtr);
    const SCEVAddRecExpr *AddRec = dyn_cast<SCEVAddRecExpr>(PtrSCEV);
    if (!AddRec || !AddRec->isAffine()) {
      LLVM_DEBUG(dbgs() << "  Load pointer is not affine AddRec, skipping\n");
      ++NumSkippedDistance;
      return P;
    }

    // Check stride is large enough
    unsigned TargetMinStride = TTI->getMinPrefetchStride(0, 0, 0, false);
    if (TargetMinStride > 1) {
      const auto *ConstStride = dyn_cast<SCEVConstant>(AddRec->getStepRecurrence(*SE));
      if (!ConstStride) {
        LLVM_DEBUG(dbgs() << "  Non-constant stride with MinStride>1, skipping\n");
        ++NumSkippedDistance;
        return P;
      }
      unsigned AbsStride = std::abs(ConstStride->getAPInt().getSExtValue());
      if (TargetMinStride > AbsStride) {
        LLVM_DEBUG(dbgs() << "  Stride " << AbsStride << " < min "
                          << TargetMinStride << ", skipping\n");
        ++NumSkippedDistance;
        return P;
      }
    }

    unsigned IterTime = estimateIterationTime(C.L);
    if (IterTime == 0) {
      ++NumSkippedDistance;
      return P;
    }

    unsigned Distance = estimateDistance(C, IterTime);
    if (Distance < 1) {
      ++NumSkippedDistance;
      return P;
    }

    unsigned MaxAhead = TTI->getMaxPrefetchIterationsAhead();
    if (Distance > MaxAhead) {
      LLVM_DEBUG(dbgs() << "    Distance " << Distance << " > max "
                        << MaxAhead << ", skipping\n");
      ++NumSkippedDistance;
      return P;
    }

    // Check trip count
    unsigned ConstantMaxTripCount = SE->getSmallConstantMaxTripCount(C.L);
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

  // Direction A: Call-chain delay (implemented in Phase 5)
  return P;
}

// ============================================================================
// Step 5: Profitability
// ============================================================================

bool UniversalDataPrefetch::isProfitable(const PrefetchCandidate &C,
                                          unsigned SliceSize) {
  // Benefit: latency * count (profile-based)
  float Benefit = (float)C.Profile.AvgLatency * C.Profile.Count;

  // Overhead: slice size + 1 (prefetch intrinsic)
  float Overhead = (float)(SliceSize + 1);

  // Simple threshold: benefit must exceed overhead * 3
  float Threshold = 3.0f;
  bool Profitable = Benefit > Overhead * Threshold;

  LLVM_DEBUG(dbgs() << "  [Profitability] Benefit=" << Benefit
                    << " Overhead=" << Overhead
                    << " Profitable=" << (Profitable ? "yes" : "no") << "\n");

  if (!Profitable) {
    ++NumSkippedProfit;
    return false;
  }

  // Check budget
  if (Budget == 0) {
    ++NumSkippedBudget;
    return false;
  }

  return true;
}

// ============================================================================
// Step 6: Code generation
// ============================================================================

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
    const SCEV *Stride = AddRec->getStepRecurrence(*SE);
    const SCEV *DistanceSCEV = SE->getConstant(APInt(64, Distance));
    const SCEV *OffsetSCEV = SE->getMulExpr(Stride, DistanceSCEV);
    const SCEV *PrefetchAddrSCEV = SE->getAddExpr(PtrSCEV, OffsetSCEV);

    // Expand the prefetch address in the loop preheader
    BasicBlock *Preheader = L->getLoopPreheader();
    IRBuilder<> Builder(Preheader->getTerminator());
    Type *I8PtrTy = Builder.getPtrTy();
    SCEVExpander Expander(*SE, F.getParent()->getDataLayout(),
                          "prefetch_addr");
    Value *PrefetchAddr = Expander.expandCodeFor(PrefetchAddrSCEV, I8PtrTy,
                                                  Preheader->getTerminator());

    // Insert prefetch intrinsic in the loop header, before the first
    // non-PHI instruction.
    BasicBlock *Header = L->getHeader();
    IRBuilder<> PrefetchBuilder(&*Header->getFirstInsertionPt());

    // llvm.prefetch(addr, read=0, locality=3, data=1)
    CallInst *PrefetchCI = PrefetchBuilder.CreateIntrinsic(
        Intrinsic::prefetch,
        {PrefetchAddr->getType(), PrefetchBuilder.getInt32Ty()},
        {PrefetchAddr, PrefetchBuilder.getInt32(0),  // read
         PrefetchBuilder.getInt32(3),                 // high locality
         PrefetchBuilder.getInt32(1)});               // data cache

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
           << "\n";
  });

  if (PrefetchVerboseDump) {
    dbgs() << "[Prefetch] Function: " << F.getName() << "\n";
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

    // Step 4: Find placement
    PlacementDecision P = findPlacement(C);
    if (P.Dir == PrefetchDirection::Skip) {
      LLVM_DEBUG(dbgs() << "  Skipped: no valid placement\n");
      continue;
    }

    // Step 5: Check profitability
    SmallVector<Instruction *, 16> Slice;
    extractAddressSlice(C.Load, Slice);
    C.SliceSize = Slice.size();

    if (!isProfitable(C, C.SliceSize)) {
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
  UniversalDataPrefetchLegacyPass() : FunctionPass(ID) {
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

    // Load the sample profile reader if a profile file is specified.
    // The profile should contain SecLoadProfile entries with load latency
    // information collected by ARM SPE.
    std::unique_ptr<SampleProfileReader> ProfileReader;
    if (!PrefetchProfileFile.empty()) {
      LLVMContext &Ctx = F.getContext();
      auto FS = vfs::getRealFileSystem();
      auto ReaderOrErr =
          SampleProfileReader::create(PrefetchProfileFile, Ctx, *FS);
      if (std::error_code EC = ReaderOrErr.getError()) {
        LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Failed to load profile: "
                          << EC.message() << "\n");
      } else {
        ProfileReader = std::move(ReaderOrErr.get());
        if (std::error_code EC = ProfileReader->read()) {
          LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Failed to read profile: "
                            << EC.message() << "\n");
          ProfileReader.reset();
        } else {
          LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Loaded profile from "
                            << PrefetchProfileFile << "\n");
        }
      }
    }

    UniversalDataPrefetch Impl(F, AA, AC, DT, LI, SE, TTI, ORE,
                               ProfileReader.get());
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

FunctionPass *llvm::createUniversalDataPrefetchPass() {
  return new UniversalDataPrefetchLegacyPass();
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

  std::unique_ptr<SampleProfileReader> ProfileReader;
  if (!PrefetchProfileFile.empty()) {
    LLVMContext &Ctx = F.getContext();
    auto FS = vfs::getRealFileSystem();
    auto ReaderOrErr =
        SampleProfileReader::create(PrefetchProfileFile, Ctx, *FS);
    if (!ReaderOrErr.getError()) {
      ProfileReader = std::move(ReaderOrErr.get());
      if (ProfileReader->read())
        ProfileReader.reset();
    }
  }

  UniversalDataPrefetch Impl(F, &AA, &AC, &DT, &LI, &SE, &TTI, &ORE,
                             ProfileReader.get());
  bool Changed = Impl.run();

  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses PA;
  PA.preserveSet<CFGAnalyses>();
  return PA;
}

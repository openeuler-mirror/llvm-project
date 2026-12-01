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
#include "llvm/ADT/bit.h"
#include "llvm/Analysis/AliasAnalysis.h"
#include "llvm/Analysis/AssumptionCache.h"
#include "llvm/Analysis/BasicAliasAnalysis.h"
#include "llvm/Analysis/BlockFrequencyInfo.h"
#include "llvm/Analysis/CodeMetrics.h"
#include "llvm/Analysis/IVDescriptors.h"
#include "llvm/Analysis/LazyBlockFrequencyInfo.h"
#include "llvm/Analysis/Loads.h"
#include "llvm/Analysis/LoopInfo.h"
#include "llvm/Analysis/MemoryLocation.h"
#include "llvm/Analysis/MustExecute.h"
#include "llvm/Analysis/OptimizationRemarkEmitter.h"
#include "llvm/Analysis/PostDominators.h"
#include "llvm/Analysis/ProfileSummaryInfo.h"
#include "llvm/Analysis/ScalarEvolution.h"
#include "llvm/Analysis/ScalarEvolutionExpressions.h"
#include "llvm/Analysis/TargetLibraryInfo.h"
#include "llvm/Analysis/TargetTransformInfo.h"
#include "llvm/Analysis/ValueTracking.h"
#include "llvm/IR/DebugInfoMetadata.h"
#include "llvm/IR/Dominators.h"
#include "llvm/IR/Function.h"
#include "llvm/IR/InstIterator.h"
#include "llvm/IR/IntrinsicInst.h"
#include "llvm/IR/Intrinsics.h"
#include "llvm/IR/IntrinsicsAArch64.h"
#include "llvm/IR/Module.h"
#include "llvm/IR/PatternMatch.h"
#include "llvm/ProfileData/SampleProf.h"
#include "llvm/ProfileData/SampleProfReader.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/VirtualFileSystem.h"
#include "llvm/Support/WithColor.h"
#include "llvm/TargetParser/Triple.h"
#include "llvm/Transforms/Scalar.h"
#include "llvm/Transforms/Utils.h"
#include "llvm/Transforms/Utils/BasicBlockUtils.h"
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
using namespace llvm::PatternMatch;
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

static cl::opt<float> PrefetchLatencyCoverage(
    "prefetch-latency-coverage", cl::init(0.9), cl::Hidden,
    cl::desc("The share of a load's accesses the distance is meant to give "
             "enough lead time for. The formula divides an average, which "
             "covers the faster half and leaves the rest late; this says how "
             "far into the slow tail to schedule instead. It is read against "
             "the profile's distribution over the memory levels, so it changes "
             "nothing for a load the profile says is answered from one level "
             "every time."));

static cl::opt<float> PrefetchIndirectThreshold(
    "prefetch-indirect-threshold", cl::init(1.5), cl::Hidden,
    cl::desc("Threshold is a factor of Benefit over Overhead."));

static cl::opt<unsigned> PrefetchPartialInlineThreshold(
    "prefetch-partial-inline-threshold", cl::init(50), cl::Hidden,
    cl::desc("Max instruction count of the address slice cloned out of a "
             "callee"));

static cl::opt<unsigned> PrefetchProbePositions(
    "prefetch-probe-positions", cl::init(2), cl::Hidden,
    cl::desc("How many arms of a merged address to prefetch"));

static cl::opt<unsigned> PrefetchBudgetPerFunction(
    "prefetch-budget-per-function", cl::init(40), cl::Hidden,
    cl::desc("How many instructions the pass may add to the loop bodies of one "
             "function. Prefetches are not all the same size -- a strided one "
             "is an address and a call, an indirect one carries its whole "
             "address computation -- so the limit is spent in instructions "
             "rather than in prefetches. Code left in a preheader runs once "
             "and is not charged."));

static cl::opt<unsigned> PrefetchCallChainMinInsns(
    "prefetch-call-chain-min-insns", cl::init(0), cl::Hidden,
    cl::desc("Min instructions between prefetch and load for Direction A "
             "(0 = use load latency from profile)"));

static cl::opt<bool> PrefetchCallChainHonestLead(
    "prefetch-call-chain-honest-lead", cl::init(true), cl::Hidden,
    cl::desc("Measure Direction A's lead time as the instructions certain to "
             "run between the prefetch and the load, rather than as the "
             "instructions before the call site plus the callee's whole static "
             "size. The prefetch goes immediately before the call, so the "
             "former run before it is issued and buy no lead at all, and the "
             "latter counts every arm of every branch the load is not on. On "
             "by default: three A/B groups on xalancbmk, each pinned and "
             "alternated and each with the machine to itself, came out +1.43%, "
             "+0.73% and +0.62%; the two taken together are +0.67% with a 95% "
             "interval of [+0.08%, +1.27%], 12 rounds faster against 5 slower. "
             "On gcc it removes 353 of 451 call-chain placements and on "
             "perlbench 116 of 130 and neither moves by more than the "
             "measurement's own half-width -- those prefetches were bought "
             "with lead time that did not exist and were not earning it back. "
             "omnetpp remains unmeasured; its group was too noisy to say "
             "anything."));

// How to run a slice load that no object bounds. The default keeps every SVE
// target byte-identical: the branch is tried only where the target carries no
// non-faulting instruction at all, never as a per-load substitute on one that
// does. -prefetch-use-non-faulting-loads=false on an SVE target therefore
// leaves such a load with neither mechanism under `auto`; `branch` is the way
// to get the branch there.
enum class UnsafeLoadMechanism { Auto, NonFaulting, Branch };
static cl::opt<UnsafeLoadMechanism> PrefetchUnsafeLoadMechanism(
    "prefetch-unsafe-load-mechanism", cl::Hidden,
    cl::init(UnsafeLoadMechanism::Auto),
    cl::desc("How the cloned slice reads a load whose address no object "
             "bounds"),
    cl::values(
        clEnumValN(UnsafeLoadMechanism::Auto, "auto",
                   "The bypass branch on targets with no non-faulting load; "
                   "the non-faulting load where the target has one."),
        clEnumValN(UnsafeLoadMechanism::NonFaulting, "nonfaulting",
                   "The non-faulting load only."),
        clEnumValN(UnsafeLoadMechanism::Branch, "branch",
                   "The bypass branch wherever the source's own null test "
                   "makes it sound, the non-faulting load elsewhere; for A/B "
                   "against the non-faulting load.")));

static cl::opt<bool> PrefetchGuardStableIndexLoads(
    "prefetch-guard-stable-index-loads", cl::init(true), cl::Hidden,
    cl::desc("Copy the source's null test into the clone only if no store in "
             "the loop may write an index load the tested value is built "
             "from. Off skips that alias query, which is unsafe: a test run "
             "on a value the loop has since rewritten may admit a load the "
             "source would not run."));

static cl::opt<bool> PrefetchUseNonFaultingLoads(
    "prefetch-use-non-faulting-loads", cl::init(true), cl::Hidden,
    cl::desc("Read a slice load whose address cannot be bounded inside a known "
             "object with SVE's non-faulting load, which answers zero rather "
             "than faulting. AArch64 with SVE only; elsewhere such a load "
             "leaves the candidate rejected."));

static cl::opt<bool> PrefetchVerboseDump(
    "prefetch-verbose-dump", cl::init(false), cl::Hidden,
    cl::desc("Dump detailed prefetch pass decisions to stderr"));

static cl::opt<std::string> PrefetchProfileFile(
    "prefetch-profile-file", cl::Hidden,
    cl::desc("Path to sample profile file with SecLoadProfile for "
             "universal prefetcher"));

static cl::opt<bool> PrefetchMatchDriftedProfiles(
    "prefetch-match-drifted-profiles", cl::init(true), cl::Hidden,
    cl::desc("Attribute a load profile whose source location matches no load "
             "to the only loop-varying load of the loop it names"));

static cl::opt<bool> PrefetchAllowLineZeroProfile(
    "prefetch-allow-line-zero-profile", cl::init(false), cl::Hidden,
    cl::desc("Key a load's profile on a line-zero debug location, which names "
             "no source line and so collects every load in the function that "
             "lost its own location. Off, because what it collects is not a "
             "description of any one load. Provided to measure what acting on "
             "it was worth."));

static cl::opt<bool> PrefetchInlinedNeedsCallerSamples(
    "prefetch-inlined-needs-caller-samples", cl::init(true), cl::Hidden,
    cl::desc("Annotate an inlined load only where the function it was inlined "
             "into has samples of its own in the load profile. SPE profiles "
             "attribute a sample to the innermost inlined frame alone, so a "
             "caller has samples only when a load written in it was sampled. "
             "On, as it has always been, until turning it off is measured."));

// ============================================================================
// !load_prof metadata
// ============================================================================
//
// What the profile says about a load, written on the load. The operands are
// the fields of LoadProfileEntry in order, all i64:
//
//   !{i64 count, i64 avg_latency, i64 max_latency,
//     i64 l1, i64 l2, i64 l3, i64 dram, i64 remote, i64 tlb_walks}
//
// Reaching this from the profile takes a line offset, a discriminator and a
// walk down the inline stack, all of which have to agree with how the profile
// was written; see UniversalPrefetchAnnotationPass. Reading it back takes
// none of that, and it stays right when inlining and unrolling copy the load
// or the vectorizer moves its debug location.

static constexpr unsigned NumLoadProfMDOperands =
    3 + LoadProfileEntry::NumDataSources + 1;

static void setLoadProfileMetadata(Instruction &I, const LoadProfileEntry &E) {
  LLVMContext &Ctx = I.getContext();
  auto *I64 = Type::getInt64Ty(Ctx);
  SmallVector<Metadata *, NumLoadProfMDOperands> Ops;
  auto Add = [&](uint64_t V) {
    Ops.push_back(ConstantAsMetadata::get(ConstantInt::get(I64, V)));
  };
  Add(E.Count);
  Add(E.AvgLatency);
  Add(E.MaxLatency);
  for (uint64_t C : E.SourceCounts)
    Add(C);
  Add(E.TlbWalkCount);
  I.setMetadata(LLVMContext::MD_load_prof, MDNode::get(Ctx, Ops));
}

static std::optional<LoadProfileEntry>
getLoadProfileMetadata(const Instruction &I) {
  MDNode *MD = I.getMetadata(LLVMContext::MD_load_prof);
  if (!MD || MD->getNumOperands() != NumLoadProfMDOperands)
    return std::nullopt;
  uint64_t Vals[NumLoadProfMDOperands];
  for (unsigned Idx = 0; Idx != NumLoadProfMDOperands; ++Idx) {
    auto *CAM = dyn_cast<ConstantAsMetadata>(MD->getOperand(Idx));
    if (!CAM)
      return std::nullopt;
    auto *CI = dyn_cast<ConstantInt>(CAM->getValue());
    if (!CI)
      return std::nullopt;
    Vals[Idx] = CI->getZExtValue();
  }
  LoadProfileEntry E;
  E.Count = Vals[0];
  E.AvgLatency = Vals[1];
  E.MaxLatency = Vals[2];
  for (unsigned Idx = 0; Idx != LoadProfileEntry::NumDataSources; ++Idx)
    E.SourceCounts[Idx] = Vals[3 + Idx];
  E.TlbWalkCount = Vals[3 + LoadProfileEntry::NumDataSources];
  return E;
}

/// The name of the module-level node holding how many load samples the whole
/// profile contains.
///
/// Asking whether a load matters to the program needs a denominator, and the
/// prefetch pass is a function pass that never opens the profile -- only the
/// annotator does. So the annotator records the total while it still holds the
/// reader, and the prefetch pass reads it back off the module.
///
/// Named metadata rather than a module flag: flags are merged when modules are,
/// and a merge of two unequal totals is a diagnostic rather than a choice. Two
/// modules annotated from the same profile do hold the same number, but a
/// module compiled without the annotator holds none, and that asymmetry should
/// not be able to fail a link.
static constexpr const char *ProfileTotalMDName = "llvm.prefetch.profile.total";

static void setProfileTotalCount(Module &M, uint64_t Total) {
  LLVMContext &Ctx = M.getContext();
  NamedMDNode *NMD = M.getOrInsertNamedMetadata(ProfileTotalMDName);
  NMD->clearOperands();
  NMD->addOperand(MDNode::get(Ctx, ConstantAsMetadata::get(ConstantInt::get(
                                       Type::getInt64Ty(Ctx), Total))));
}

/// What setProfileTotalCount wrote, or zero where nothing did. Zero means the
/// total is unknown, never that the profile was empty: a gate dividing by it
/// has to leave the candidate alone rather than refuse it.
static uint64_t getProfileTotalCount(const Module &M) {
  const NamedMDNode *NMD = M.getNamedMetadata(ProfileTotalMDName);
  if (!NMD || NMD->getNumOperands() != 1)
    return 0;
  const MDNode *Op = NMD->getOperand(0);
  if (!Op || Op->getNumOperands() != 1)
    return 0;
  auto *CAM = dyn_cast<ConstantAsMetadata>(Op->getOperand(0));
  if (!CAM)
    return 0;
  auto *CI = dyn_cast<ConstantInt>(CAM->getValue());
  return CI ? CI->getZExtValue() : 0;
}

// ============================================================================
// Annotation: profile -> !load_prof
// ============================================================================

/// The name \p Name is looked up under in the load profile: the rule of
/// FunctionSamples::getCanonicalFnName, with whether the profile's names keep
/// their ".__uniq." suffixes taken from the profile itself. getCanonicalFnName
/// takes it from FunctionSamples::HasUniqSuffix instead, which belongs to
/// whichever sample profile the process read last -- under ThinLTO, another
/// backend thread's execution profile.
static StringRef canonicalProfileName(StringRef Name, StringRef Policy,
                                      bool ProfileHasUniqSuffix) {
  if (Policy.empty() || Policy == "all")
    return Name.split('.').first;
  if (Policy != "selected")
    return Name;
  // A suffix appended after another is stripped first.
  for (StringRef Suffix : {StringRef(FunctionSamples::LLVMSuffix),
                           StringRef(FunctionSamples::PartSuffix),
                           StringRef(FunctionSamples::UniqSuffix)}) {
    if (Suffix == FunctionSamples::UniqSuffix && ProfileHasUniqSuffix)
      continue;
    size_t It = Name.rfind(Suffix);
    if (It != StringRef::npos && Name.rfind('.') == It + Suffix.size() - 1)
      Name = Name.substr(0, It);
  }
  return Name;
}

namespace {

/// Walks a module's loads and writes each one's profile onto it.
///
/// Nothing here reads the process-wide FunctionSamples flags, directly or
/// through getCanonicalFnName, findFunctionSamples or
/// SampleProfileReader::getSamplesFor(const Function &): they describe the
/// execution profile, and under ThinLTO another backend thread may be reading
/// one while this runs.
class LoadProfileAnnotator {
public:
  LoadProfileAnnotator(SampleProfileReader &Reader) : Reader(Reader) {}

  void annotateModule(Module &M);

private:
  SampleProfileReader &Reader;

  const FunctionSamples *samplesFor(const Function &F) const;
  const FunctionSamples *samplesFor(const DISubprogram &SP) const;
  const LoadProfileEntry *resolve(const Instruction *I) const;
  void matchDriftedProfiles(
      Function &F, const FunctionSamples &Samples, LoopInfo &LI,
      DenseMap<Instruction *, const LoadProfileEntry *> &Resolved) const;
  void reportUnmatchedProfile(Function &F, const FunctionSamples &Samples,
                              OptimizationRemarkEmitter &ORE) const;
};

} // end anonymous namespace

/// \p F's own samples, under the name F's suffix-elision policy gives it.
const FunctionSamples *
LoadProfileAnnotator::samplesFor(const Function &F) const {
  StringRef Policy = F.getFnAttribute("sample-profile-suffix-elision-policy")
                         .getValueAsString();
  return Reader.getSamplesFor(
      canonicalProfileName(F.getName(), Policy, Reader.hasUniqSuffix()));
}

/// The samples of the function \p SP describes. A subprogram has no
/// attributes, so its name is canonicalised under "selected", the policy
/// FunctionSamples::findFunctionSamplesAt uses for an inlined callee.
const FunctionSamples *
LoadProfileAnnotator::samplesFor(const DISubprogram &SP) const {
  StringRef Name = SP.getLinkageName();
  if (Name.empty())
    Name = SP.getName();
  if (Name.empty())
    return nullptr;
  return Reader.getSamplesFor(
      canonicalProfileName(Name, "selected", Reader.hasUniqSuffix()));
}

/// The profile entry for \p I, found the way the profile was written: by the
/// load's line offset and discriminator within the function it was written in,
/// looked up under that function's own name. An inlined load is looked at
/// only where the function it was inlined into has samples too, unless
/// -prefetch-inlined-needs-caller-samples is off.
const LoadProfileEntry *
LoadProfileAnnotator::resolve(const Instruction *I) const {
  const DebugLoc &DL = I->getDebugLoc();
  if (!DL)
    return nullptr;

  // A line-zero location says the instruction corresponds to no source line --
  // it is what is left when a location is dropped or two are merged -- and it
  // is not a key. Every key here is `line - subprogram line`, so line zero
  // wraps to one huge offset per function that every such instruction shares,
  // on both sides: the profiler buckets all of the function's unattributed
  // program counters into it, and then this hands that one bucket to each of
  // the loads. The bucket is real in that the samples happened, but its count
  // is a sum over unrelated loads and its latency and level mix is an average
  // over them, so no load it is given to is described by it.
  if (!PrefetchAllowLineZeroProfile && DL->getLine() == 0)
    return nullptr;

  const Function *Func = I->getFunction();
  if (!Func)
    return nullptr;

  // The containing function's samples. An inlined load does not need them --
  // it is looked up below in the function it is written in -- but by default
  // is looked at only where they exist. That is what is left of the walk down
  // the inline stack, which started from them; SPE profiles give a caller
  // samples only when a load written in it was sampled, so it keeps out every
  // load inlined into a caller whose own loads were not.
  const FunctionSamples *Samples = samplesFor(*Func);
  bool Inlined = DL->getInlinedAt();
  if (!Samples && (!Inlined || PrefetchInlinedNeedsCallerSamples))
    return nullptr;

  uint32_t Off = FunctionSamples::getOffset(DL);
  uint32_t Dis = DL->getBaseDiscriminator();

  // A load that was not inlined is written in Func, whose samples these are.
  if (!Inlined)
    if (const LoadProfileEntry *LPE = Samples->findLoadProfile(Off, Dis))
      return LPE;

  // Otherwise ask the function the load is written in, by its own name: Off
  // and Dis are its position there, whatever path inlined it. That costs the
  // inline context -- a callee inlined at a hot site and at a cold one gets
  // the sites' loads confused -- but the profile has none to offer: load
  // entries are written and read on top-level samples only, never on an
  // inlined callee's. So there is no walk down the inline tree. It used to be
  // done, with FunctionSamples::findFunctionSamples, and all it ever did was
  // name this function; it also keyed each step on the process-wide
  // ProfileIsProbeBased, which a probe-based execution profile sets, and then
  // looked probe ids up in this line-keyed profile and arrived nowhere.
  const DISubprogram *SP = DL->getScope()->getSubprogram();
  if (!SP)
    return nullptr;
  const FunctionSamples *LeafFS = samplesFor(*SP);
  return LeafFS ? LeafFS->findLoadProfile(Off, Dis) : nullptr;
}

// A load profile is keyed on the source location of the load, but what the
// profiler saw was a program counter, and the line the binary's line table
// gives for that program counter need not be the line the IR load carries.
// Address arithmetic and the load itself are separate machine instructions and
// are routinely attributed to different lines -- a load spelled in the body of
// a loop commonly comes out on the `for` line -- and the vectorizer and
// unroller move locations around further. When that happens every key lookup
// in the function misses and the pass silently does nothing, on a profile that
// is describing a real and hot miss.
//
// The drift stays inside the loop, though, because that is as far as the
// instructions it came from move. So an entry landing on any line of a loop
// names a miss in that loop, and if the loop reads exactly one address that
// changes from iteration to iteration there is no question which load it
// means. Two such loads and there is a question, so leave the loop alone
// rather than move a hot profile onto an arbitrary one of them.
void LoadProfileAnnotator::matchDriftedProfiles(
    Function &F, const FunctionSamples &Samples, LoopInfo &LI,
    DenseMap<Instruction *, const LoadProfileEntry *> &Resolved) const {
  // An entry a load in this function already answers for did not drift.
  DenseSet<uint64_t> Claimed;
  for (BasicBlock &BB : F)
    for (Instruction &I : BB)
      if (isa<LoadInst>(&I))
        if (const DebugLoc &DL = I.getDebugLoc())
          Claimed.insert(LineLocation(FunctionSamples::getOffset(DL),
                                      DL->getBaseDiscriminator())
                             .getHashCode());

  for (Loop *TopLoop : LI.getTopLevelLoops()) {
    for (Loop *L : depth_first(TopLoop)) {
      LoadInst *Only = nullptr;
      bool Ambiguous = false;
      DenseSet<uint32_t> Offsets;
      for (BasicBlock *BB : L->blocks()) {
        if (LI.getLoopFor(BB) != L)
          continue;
        for (Instruction &I : *BB) {
          // A line-zero offset would make the function's bucket of unattributed
          // samples eligible here, and `Best` below takes the largest count --
          // which that bucket, holding every program counter the line table
          // could not place, very often is. Drift matching exists to find the
          // load an entry drifted off of; this entry drifted off nothing.
          if (const DebugLoc &DL = I.getDebugLoc())
            if (PrefetchAllowLineZeroProfile || DL->getLine() != 0)
              Offsets.insert(FunctionSamples::getOffset(DL));
          auto *Load = dyn_cast<LoadInst>(&I);
          if (!Load || L->isLoopInvariant(Load->getPointerOperand()))
            continue;
          Ambiguous |= Only != nullptr;
          Only = Load;
        }
      }
      if (!Only || Ambiguous || Resolved.count(Only))
        continue;

      const LineLocation *BestLoc = nullptr;
      const LoadProfileEntry *Best = nullptr;
      for (const auto &KV : Samples.getLoadProfiles()) {
        if (!Offsets.count(KV.first.LineOffset) ||
            Claimed.count(KV.first.getHashCode()))
          continue;
        if (!Best || KV.second.Count > Best->Count) {
          BestLoc = &KV.first;
          Best = &KV.second;
        }
      }
      if (!Best)
        continue;

      LLVM_DEBUG(dbgs() << "  [Drift] Profile at " << *BestLoc
                        << " matches no load; attributing to the only "
                           "loop-varying load in "
                        << L->getHeader()->getName() << ": " << *Only << "\n");
      Resolved[Only] = Best;
    }
  }
}

// Producing nothing is the normal outcome for a function the profile has
// nothing to say about, so the pass cannot be loud about it. A function the
// profile does have entries for, none of which reached a load, is a different
// thing: the profile and the IR disagree about where the code is, and no
// amount of tuning the heuristics will help until that is fixed. Say so, under
// -Rpass-analysis=universal-prefetch, so the disagreement is visible rather
// than looking like an unprofitable loop.
void LoadProfileAnnotator::reportUnmatchedProfile(
    Function &F, const FunctionSamples &Samples,
    OptimizationRemarkEmitter &ORE) const {
  ORE.emit([&]() {
    OptimizationRemarkAnalysis R(DEBUG_TYPE, "UnmatchedLoadProfile", &F);
    R << "load profile has "
      << ore::NV("Entries", Samples.getLoadProfiles().size())
      << " entries for this function but none of them names a load in it; "
         "the profile's source locations and the IR's debug locations "
         "disagree";
    return R;
  });
  LLVM_DEBUG(dbgs() << "  [Drift] " << Samples.getLoadProfiles().size()
                    << " profile entries, none matched a load in "
                    << F.getName() << "\n");
}

/// Every load sample the profile holds, including the ones recorded against
/// functions inlined into others.
///
/// This is a property of the profile file rather than of the module in hand, so
/// under ThinLTO every backend module arrives at the same number and a load's
/// share of the program does not depend on which module it was compiled in.
static uint64_t sumLoadProfileCounts(const FunctionSamples &FS) {
  uint64_t Total = 0;
  for (const auto &KV : FS.getLoadProfiles())
    Total += KV.second.Count;
  for (const auto &CS : FS.getCallsiteSamples())
    for (const auto &KV : CS.second)
      Total += sumLoadProfileCounts(KV.second);
  return Total;
}

void LoadProfileAnnotator::annotateModule(Module &M) {
  uint64_t TotalCount = 0;
  for (const auto &KV : Reader.getProfiles())
    TotalCount += sumLoadProfileCounts(KV.second);
  if (TotalCount)
    setProfileTotalCount(M, TotalCount);

  for (Function &F : M) {
    if (F.isDeclaration() || F.empty())
      continue;

    DenseMap<Instruction *, const LoadProfileEntry *> Resolved;
    for (BasicBlock &BB : F)
      for (Instruction &I : BB) {
        // Anything left over from an earlier run would answer for a profile
        // this one is not reading.
        I.setMetadata(LLVMContext::MD_load_prof, nullptr);
        if (!isa<LoadInst>(&I))
          continue;
        if (const LoadProfileEntry *E = resolve(&I))
          Resolved[&I] = E;
      }

    // Drift matching and the disagreement remark both need the function's own
    // samples; without them there is nothing that could have drifted and
    // nothing to disagree with.
    const FunctionSamples *Samples = samplesFor(F);
    if (Samples && !Samples->getLoadProfiles().empty()) {
      if (PrefetchMatchDriftedProfiles) {
        DominatorTree DT(F);
        LoopInfo LI(DT);
        matchDriftedProfiles(F, *Samples, LI, Resolved);
      }
      if (Resolved.empty()) {
        OptimizationRemarkEmitter ORE(&F);
        reportUnmatchedProfile(F, *Samples, ORE);
      }
    }

    for (const auto &KV : Resolved)
      setLoadProfileMetadata(*KV.first, *KV.second);
    LLVM_DEBUG(if (!Resolved.empty()) dbgs()
               << "[UniversalPrefetch] Annotated " << Resolved.size()
               << " load(s) in " << F.getName() << "\n");
  }
}

/// Reads the profile named by -prefetch-profile-file. Returns null where there
/// is no profile to read or it cannot be read, which is not an error: the
/// prefetcher then finds no annotated load and does nothing.
static std::unique_ptr<SampleProfileReader> readLoadProfile(LLVMContext &Ctx) {
  StringRef Path = PrefetchProfileFile;
  if (Path.empty())
    return nullptr;

  auto FS = vfs::getRealFileSystem();
  auto ReaderOrErr = SampleProfileReader::create(Path.str(), Ctx, *FS);
  if (std::error_code EC = ReaderOrErr.getError()) {
    LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Failed to load profile: "
                      << EC.message() << "\n");
    return nullptr;
  }
  std::unique_ptr<SampleProfileReader> Reader = std::move(ReaderOrErr.get());
  // The process-wide FunctionSamples flags describe the execution profile the
  // sample loader reads. Under ThinLTO the backends are threads of one
  // process, so a load profile read here that wrote them -- one with no
  // ".__uniq." name clears HasUniqSuffix -- changed how some other backend's
  // sample loader looked its functions up, and which backends that hit
  // depended on thread timing.
  Reader->setUpdatesGlobalFlags(false);
  if (std::error_code EC = Reader->read()) {
    LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Failed to read profile: "
                      << EC.message() << "\n");
    return nullptr;
  }
  LLVM_DEBUG(dbgs() << "[UniversalPrefetch] Loaded profile from " << Path
                    << "\n");
  return Reader;
}

static void annotateLoadProfiles(Module &M) {
  if (std::unique_ptr<SampleProfileReader> Reader =
          readLoadProfile(M.getContext()))
    LoadProfileAnnotator(*Reader).annotateModule(M);
}

/// Defined below with the function pass that holds it. The prefetch pass scans
/// the whole module once and keeps what it found for the rest of that module's
/// functions; this is the module boundary the new pass manager gives the pair,
/// and what the cache holds is worthless past it.
namespace {
void invalidateDelinquentInfoCache();
} // end anonymous namespace

PreservedAnalyses
UniversalPrefetchAnnotationPass::run(Module &M, ModuleAnalysisManager &) {
  invalidateDelinquentInfoCache();
  annotateLoadProfiles(M);
  // Metadata only; nothing an analysis is derived from.
  return PreservedAnalyses::all();
}

static cl::opt<unsigned> PrefetchTopN(
    "prefetch-top-n", cl::init(0), cl::Hidden,
    cl::desc("Only prefetch the top N hottest cache miss loads (0=all)"));

static cl::opt<float> PrefetchIpcMultiplier(
    "prefetch-ipc-multiplier", cl::init(5.0f), cl::Hidden,
    cl::desc("IPC degradation multiplier for cloned instruction overhead "
             "in cost model (default 5.0)"));

static cl::opt<bool> PrefetchUseRingBuffer(
    "prefetch-use-ring-buffer", cl::init(true), cl::Hidden,
    cl::desc("Whether the ring buffer is available as a way of getting a[i+n] "
             "in hand for b[a[i]]. It is picked over cloning the index read "
             "when reading a[] costs more than the ring's own accesses; this "
             "switch takes it off the table entirely."));

/// What a load costs when it hits in the first-level cache. It is the floor for
/// an index load the profile says nothing about, and it is what an access to a
/// ring slot costs, the ring being a handful of stack words.
static constexpr float L1LatencyCycles = 4.0f;

/// What the ring charges besides the slot read that stands in for the demand
/// load: writing the next value into the slot, and the mask that wraps the
/// index.
static constexpr float RingAccessCycles = 3.0f;

static cl::opt<float> PrefetchMinExposedStall(
    "prefetch-min-exposed-stall", cl::init(L1LatencyCycles), cl::Hidden,
    cl::desc(
        "Skip a load whose accesses expose less than this many cycles of "
        "wait on average. A prefetch is issued on every iteration while "
        "only the accesses that missed had anything to hide, so a load "
        "that misses rarely enough pays for the instruction out of a "
        "stall it seldom has. The default is the cost of an L1 hit: below "
        "that, the fetch is worth less than the access it stands in for."));

static cl::opt<unsigned> PrefetchMinProfileCount(
    "prefetch-min-profile-count", cl::init(0), cl::Hidden,
    cl::desc("Skip a load whose profile entry holds fewer than this many "
             "samples. Everything the model asks of an entry -- which level it "
             "reached, how long it waited, how often it walked -- is a "
             "proportion of its samples, and a proportion of one sample is "
             "either 0 or 1. Such an entry does not say the load is slow; it "
             "says one access was, and every shape the model can read off it "
             "is at full confidence. Zero, the default, keeps today's "
             "behaviour of admitting any nonzero count."));

static cl::opt<float> PrefetchMinProfileCountShare(
    "prefetch-min-profile-count-share", cl::init(0.0f), cl::Hidden,
    cl::desc("Skip a load holding a smaller fraction of the profile's load "
             "samples than this. Candidate ranking and -prefetch-top-n are "
             "both per function, so the hottest load in a function the program "
             "barely enters is selected on the same terms as the hottest load "
             "in the program, and nothing else the pass asks of a candidate is "
             "a question about the program rather than about the load. A "
             "fraction rather than a count because a count scales with how "
             "long the profiling run lasted, which makes no value of it "
             "portable between profiles. Zero, the default, keeps today's "
             "behaviour. Has no effect where the annotation pass did not run, "
             "since that is what records the denominator."));

static cl::opt<float> PrefetchMinAttributedShare(
    "prefetch-min-attributed-share", cl::init(0.5f), cl::Hidden,
    cl::desc("Require this fraction of a load's samples to have been placed "
             "at a data level before the slow-latency recovery runs. The "
             "recovery divides the mean by the slow share, and bills every "
             "sample the share leaves out at the L1 baseline -- a bill that "
             "is only a measurement when those samples were placed somewhere. "
             "Below the floor, and for a profile that counted page walks "
             "alone or nothing at all, the load is judged on its mean alone. "
             "Zero keeps the original reading, which trusted any evidence at "
             "all."));

static cl::opt<bool> PrefetchIncludeL2(
    "prefetch-include-l2", cl::init(false), cl::Hidden,
    cl::desc("Include L2 misses in the slow-share calculation. By default "
             "only L3 and beyond count as slow; this lowers the threshold "
             "so loads that miss mainly in L2 can also be prefetched."));

static cl::opt<float> PrefetchMinPathFrequency(
    "prefetch-min-path-frequency", cl::init(0.1f), cl::Hidden,
    cl::desc("Skip a load whose block runs on a smaller fraction of the loop's "
             "iterations than this. The prefetch is issued from the header on "
             "every iteration while the load it covers runs only on the ones "
             "reaching its block, and below some fraction that trade stops "
             "paying however slow the load is. Only consulted where the "
             "function carries a branch profile."));

static cl::opt<unsigned> PrefetchHotSitePercentile(
    "prefetch-hot-site-percentile", cl::init(990000), cl::Hidden,
    cl::desc("Skip a candidate whose block's execution count is below this "
             "percentile of the program's counts, in parts per million, at "
             "most 999999. The load profile says a load is slow, not how "
             "often this path reaches it. For a load in a callee the block "
             "is the call site's. 0 turns this off. Only consulted where the "
             "module carries a profile summary; there, a function with no "
             "count counts as cold."));

static cl::opt<float> PrefetchMaxMissDensity(
    "prefetch-max-miss-density", cl::init(0.09f), cl::Hidden,
    cl::desc("Skip a loop when its delinquent loads per instruction exceed "
             "this. Such a loop is limited by memory throughput rather than "
             "by any single load's latency, so prefetches only add pressure. "
             "Set to 0 to disable the filter."));

static cl::opt<bool> PrefetchUseStreamingHint(
    "prefetch-use-streaming-hint", cl::init(true), cl::Hidden,
    cl::desc("Ask the hardware to drop a line early where the profile says the "
             "load that reads it finds nothing in cache. A line that is gone "
             "before it is read again is not kept by holding it; it only "
             "occupies the cache in place of a line that would have been "
             "reused. Off restores a single hint for every prefetch."));

static cl::opt<float> PrefetchStreamingShare(
    "prefetch-streaming-share", cl::init(0.9f), cl::Hidden,
    cl::desc("The share of a load's attributed accesses that must have been "
             "answered by memory rather than by any cache before its line is "
             "treated as one that will not be reused. High because the costs "
             "are not symmetric: dropping a line that would have been read "
             "again spends a miss, while keeping a streaming line only leaves "
             "things as they were."));

static cl::opt<float> PrefetchMaxTlbWalkShare(
    "prefetch-max-tlbwalk-share", cl::init(1.0f), cl::Hidden,
    cl::desc("The share of a load's accesses that may have walked the page "
             "tables before the load is treated as waiting on translation "
             "rather than on data and left alone; only a load whose walks also "
             "outweigh its cache misses is refused. Off by default (1 refuses "
             "nothing), because measurement did not support it: on SPEC the "
             "refusal took 74 of xalancbmk's 192 prefetches and 45 of gcc's "
             "784 -- both winners -- while moving omnetpp, the one confirmed "
             "regression, by a single prefetch. Kept as a knob because the "
             "question recurs; see "
             "universal-prefetcher-spec2017-optimization.md."));

static cl::opt<int> PrefetchAArch64StreamingLevel(
    "prefetch-aarch64-streaming-level", cl::init(-1), cl::Hidden,
    cl::desc(
        "Which cache a dropped line is staged in: 0=L1, 1=L2, 2=L3, and "
        "-1 (the default) to leave it to the portable intrinsic. AArch64 "
        "only, and unset by default, because reaching it means leaving "
        "llvm.prefetch -- that intrinsic sets the stream bit only for "
        "locality zero and locality zero also pins the level to L1, so "
        "pldl2strm cannot be spelled through it. Ignored on other "
        "targets, for prefetches that are keeping their line, and for any "
        "other value, which is warned about once and then treated as -1."));

// How far ahead a prefetch can usefully run is bounded by what the cache holds:
// the lines between a prefetch and the load that consumes it have to stay
// resident for the whole distance, and once that working set outgrows the cache
// the line is evicted before the demand load arrives -- the prefetch then costs
// an instruction, a memory request, and the eviction of something else. The
// footprint is one line per iteration of distance, so the bound is a line
// count; a single stream is not entitled to the whole cache, and 256 lines is a
// quarter of a 64 KiB L1D.
//
// The target's MaxPrefetchIterationsAhead is deliberately not consulted. It
// bounds PrefetchDistance / LoopSize in the heuristic LoopDataPrefetch pass,
// which makes it a restatement of "do not prefetch in loops with fewer than N
// instructions per iteration" -- a miss-density guard, and this pass makes that
// judgement separately, from measured data. At the value AArch64 cores set (8)
// it would reject every distance a DRAM-latency profile implies.
static cl::opt<unsigned> PrefetchMaxIterationsAhead(
    "prefetch-max-iterations-ahead", cl::init(256), cl::Hidden,
    cl::desc("Cap on how many iterations ahead a prefetch may run. A larger "
             "computed distance is reduced to this rather than the load being "
             "skipped: the cap is the point where the prefetched line starts "
             "being evicted before use, so it is also the best distance still "
             "available."));

static cl::opt<unsigned> PrefetchPreLoopCount(
    "prefetch-preloop-count", cl::init(8), cl::Hidden,
    cl::desc("How many prefetches the preheader may issue to cover the "
             "iterations the in-loop prefetch starts too late for. They are "
             "issued back to back and so are outstanding together, which is "
             "where the gain is; past the number of misses the machine can "
             "keep in flight there is no more overlap to be had. A gap wider "
             "than this many prefetches is left uncovered rather than "
             "partly covered."));

static cl::opt<unsigned> PrefetchMinShortLoopDistance(
    "prefetch-min-short-loop-distance", cl::init(2), cl::Hidden,
    cl::desc("When a loop's trip count is too small for the computed prefetch "
             "distance, the distance is reduced to half the trip count rather "
             "than the loop being skipped. Give up if that leaves fewer than "
             "this many iterations of lead time."));

// The cloned-slice path carries its distance in iterations from end to end and
// never converts it back to bytes, so nothing on it notices a prefetch aimed
// inside the line the loop is already reading. Such a prefetch cannot help at
// any latency or trip count, and it is not free: in 523.xalancbmk_r they cost
// eight instructions an iteration to ask for 8, 16 and 56 bytes ahead of a
// 64-byte line. On by default: turning it on is worth 3.30% on that subject
// (n=10, 95% CI [+2.65%, +3.96%], ten rounds of ten agreeing, against a
// zero-difference control whose interval contains zero), and it refuses
// nothing on 505.mcf_r, whose candidates are the genuine indirections this
// leaves alone. Section 19 of the measurement record.
static cl::opt<bool> PrefetchIndirectLineGate(
    "prefetch-indirect-line-gate", cl::init(true), cl::Hidden,
    cl::desc("Refuse a cloned-slice prefetch whose address is a known distance "
             "from the address being read and that distance is less than one "
             "cache line. Where the distance is not a fixed number -- a "
             "genuine b[a[i]], whose target is whatever a[i+n] holds -- the "
             "candidate is left alone."));

// analyzeIndirectAccess() would take a loop's induction variable only if its
// recurrence stepped by a constant, and a header PHI it refuses as the
// induction variable sinks the whole analysis -- so a loop stepping by a value
// it only learns at run time was refused before its address slice had been
// looked at. The direct SCEVAddRec path has never had that restriction. It is
// what keeps 505.mcf_r's heaviest indirect candidate out: pbeampp.c:135 reads
// arc->tail->potential in `for( ; arc < *end_arc; arc += num_threads )`, a
// textbook double indirection whose only unusual feature is that num_threads
// is a parameter.
//
// What the constant bought was the *sign* of the step, which decides the
// direction of the clamp that keeps a cloned load inside its object. With a
// run-time step the sign is a run-time value, so the loop pays one more
// instruction -- an xor of the clamp's comparison against a loop-invariant
// "the step is negative", computed once in the preheader. See the spec,
// docs/superpowers/specs/2026-09-17-nonconstant-indirect-step-design.md.
//
// On by default since 2026-09-18. It was held off until it could be shown to
// pay, because it adds instructions to a binary rather than removing them: a
// paired A/B on 505.mcf_r is +3.78% (n=10, 95%CI [+3.02%, +4.53%], 10/10
// rounds agreeing) against a same-protocol zero-difference control of +0.21%
// (95%CI [-0.52%, +0.94%]), the two intervals disjoint. Across the other eight
// subjects it changes nothing: a replayed link with the option off and on
// gives one sha256 for each of 500, 502, 520, 523, 525, 531, 541 and 557. So
// the cost is paid only where the shape occurs, and where it occurs it pays.
// universal-prefetcher-spec2017-optimization.md §20.7 and §20.8.
static cl::opt<bool> PrefetchNonConstantIndirectStep(
    "prefetch-nonconstant-indirect-step", cl::init(true), cl::Hidden,
    cl::desc("Let the cloned-slice path take a loop whose induction variable "
             "steps by a loop-invariant value that is not a compile-time "
             "constant, settling the direction of its bound check at run "
             "time."));

// The one recurrence the sliced paths refuse that is worth having: a load
// whose own result, fed back through the back edge, is the index of its next
// access -- a hash-chain slot, a probe sequence, a linked walk. The distance
// is not a choice here -- one step of the chain is the furthest any
// speculation can see without walking it -- so the prefetch is a copy of the
// load at the top of the loop, one step early, issuing the prefetch that
// covers the copy's own next step. The copy reads ahead of the loop only in
// the sense of running the load the loop is about to run in the same
// iteration; where the loop can break out before that, the copy is read with
// SVE's non-faulting load, the same stand-in the slice paths use for a load
// with no object to bound it in.
static cl::opt<bool> PrefetchChainPipeline(
    "prefetch-chain-pipeline", cl::init(false), cl::Hidden,
    cl::desc("Prefetch a load whose own value is the index of its next "
             "access by copying the load one iteration early and prefetching "
             "the slot the copy names."));

// What a chain loop has to carry besides the chain itself for the copy to be
// worth its instruction: work the prefetch and the out-of-order core can
// hide the miss behind. A bare chain -- the load, the test, the branch --
// has none, and the copy there only moves the miss it was meant to remove.
//
// The quantity compared against is estimateIterationTime()'s, which is not a
// count of instructions but the target's reciprocal-throughput cost of one
// iteration weighted by block frequency -- issue slots, near enough to cycles
// to be read as them. zlib's hash-chain loop measures around twenty-five of
// them; a bare linked walk measures a handful. Eight is between the two and
// has no other justification than that, so it is a knob rather than a
// constant until a census of chain loops gives it one.
static cl::opt<unsigned> PrefetchChainMinIteration(
    "prefetch-chain-min-iteration", cl::init(8), cl::Hidden,
    cl::desc("Refuse a chain-slot prefetch whose loop body issues for fewer "
             "than this many cycles (estimateIterationTime's units), there "
             "being nothing in it for a prefetch to land behind."));

// What a prefetched chain slot is worth keeping. The line has one known
// consumer -- the next iteration's copy -- and llvm.prefetch's locality
// argument is defined by how many times the line is read: 0 not again, 1
// once, 3 high reuse. One is the structurally correct answer for a walk that
// never comes back, and on AArch64 it is what keeps the slot out of a 64KB L1
// that the loop's own working set needs. It is a knob because a chain whose
// tails are shared -- zlib's own prev[] is re-walked by later searches -- may
// have reuse this does not encode, and only a measurement can say.
static cl::opt<unsigned> PrefetchChainLocality(
    "prefetch-chain-locality", cl::init(1), cl::Hidden,
    cl::desc("Locality hint (0-3) for a chain-slot prefetch, the default 1 "
             "saying the slot is read once and not kept."));

// The chase pipeline: a chase whose slot the chain direction cannot name,
// because the projection from the carrier to the load runs through a GEP
// whose index the loop varies -- the level of a skiplist walk -- and whose
// carrier sits in an enclosing loop, because the compiler restructured the
// walk into a nest. What the loop guards by testing the chased value for
// null is the lead: the compare body between this iteration's tower read
// and the next one's key load. The pipeline reads the NEXT hop's slot
// inside that guard -- the same read the loop makes an advance-iteration
// later, moved earlier -- and prefetches what the hop names. Off by
// default like the chain and batch variant.
static cl::opt<bool> PrefetchChasePipeLine(
    "prefetch-chase-pipeline", cl::init(false), cl::Hidden,
    cl::desc("Prefetch a load read through a pointer the loop is chasing, "
             "by reading the next hop's slot inside the source's own null "
             "test and prefetching what it names."));

// The line the loop reads through the node the hop names, at a fixed
// distance from it.
static cl::opt<unsigned> PrefetchChasePayloadOffset(
    "prefetch-chase-payload-offset", cl::init(0), cl::Hidden,
    cl::desc("Bytes from the chased node for the second prefetch, on the "
             "side the loop's stride walks: a descending slot walk "
             "take the line before the node, an ascending one the line "
             "after it. With the flag absent the distance is deriver instead:"
             " candidate load's profiled average latency (0 disables)."));

// A pointer produced in one loop and consumed in the next: the batch
// pipeline. Loop A fills a pointer array (nodes[], rules[]); loop B, which
// runs after A, dereferences the stored pointers at a fixed offset and is
// delinquent on it. The manual prefetch patches this pass was measured
// against on OpenVSwitch (patches/0002+0003, +4.95% plain / +4.13% on
// ThinLTO+FDO) are exactly this shape, and every existing direction loses
// them before any cost model: the reader loop's trip count is too short for
// any distance (the gates refuse on a non-LTO build), and a distance counted
// in the filling loop's iterations is the wrong clock entirely (the LTO
// build's promoted placements overrun the batch at 31-45). The lead time of
// a batch-pipeline load is not a distance in any loop: it is the boundary
// between two loops, and the prefetch is issued at the store that produces
// the pointer, where the address is already materialized as data by the
// program itself -- no projection, no clamp, the first direction with no
// speculation at all. Off by default like the chain variant; the spec is
// docs/superpowers/specs/2026-09-25-batch-pipeline-prefetch-design.md.
static cl::opt<bool> PrefetchBatchPipeline(
    "prefetch-batch-pipeline", cl::init(false), cl::Hidden,
    cl::desc("Prefetch a load that reads a fixed offset through pointers a "
             "finished loop stored into an array, by issuing the prefetch "
             "at each qualifying store in that loop."));

// What the structural gap between the store in the producing loop and the
// reader in the consuming loop must supply, in cycles, for a batch-pipeline
// prefetch to be kept. The distance gates of the same-loop directions ask
// this of a distance; here the lead is structural -- the producing loop's
// remaining iterations, whatever separates the two loops, and the reader's
// own progress up to the load -- and this is its floor. Thirty-two cycles
// is about one bucket scan in the motivating workload, the "one bucket pass
// of headroom" the manual patch 0003 was written against; it is a knob for
// the same reason every other lead figure here is.
static cl::opt<unsigned> PrefetchBatchMinLead(
    "prefetch-batch-min-lead", cl::init(32), cl::Hidden,
    cl::desc("Refuse a batch-pipeline prefetch whose structural lead, from "
             "the producing store to the consuming load, is estimated below "
             "this many cycles."));

// What is cloned into the caller is the address slice, and analyzeCalleeSlice()
// decides what may be in that -- a self-call may not, because a callee holding
// a delinquent load reads memory. A self-call elsewhere in the callee is not
// the clone's concern, and refusing for it was the single gate that left
// 531.deepsjeng_r with no prefetch at all. Off until the A/B in
// universal-prefetcher-spec2017-optimization.md clears its control.
// docs/superpowers/specs/2026-09-20-partial-inline-recursion-scope-design.md.
static cl::opt<bool> PrefetchPartialInlineRecursive(
    "prefetch-partial-inline-recursive", cl::init(false), cl::Hidden,
    cl::desc("Partially inline a callee that calls itself somewhere its "
             "address slice does not reach."));

// Which of the three ways of reaching a load are allowed to produce
// candidates. Both default on; they exist to bisect a regression down to the
// path that caused it, which is the only method that has held up here --
// every heuristic reasoned out from the profile has behaved backwards when
// measured, because what a profile says about a load and what the pass does
// with it are related through the loop structure and the call graph, and the
// profile records neither.
static cl::opt<bool> PrefetchEnableCrossFunction(
    "prefetch-enable-cross-function", cl::init(true), cl::Hidden,
    cl::desc("Allow Layer 2 candidates: a load in a callee, fetched for from "
             "a loop in the caller by cloning the address computation."));

static cl::opt<bool> PrefetchEnableCallChain(
    "prefetch-enable-call-chain", cl::init(true), cl::Hidden,
    cl::desc("Allow Layer 3 candidates: a load in a callee, fetched for at "
             "the call site, with the call itself as the lead time."));

static cl::opt<bool> PrefetchProfileTripCount(
    "prefetch-profile-trip-count", cl::init(true), cl::Hidden,
    cl::desc("Estimate the trip count of a loop SCEV cannot usefully bound, "
             "from the sample counts the profile already carries. SPE samples "
             "memory accesses at a fixed rate, so a load in the loop body and "
             "a load ahead of the loop stand in the ratio of the average trip "
             "count. On by default: remeasured once the estimator could "
             "actually run -- pinned core, five runs a side, sides "
             "interleaved -- it never came out worse and moved every "
             "benchmark toward the un-prefetched build. omnetpp -1.75% to "
             "-1.26%, xalancbmk -1.24% to -0.66% (a regression that cleared "
             "the noise floor becomes one that does not), gcc -0.45% to "
             "-0.11%, perlbench unchanged. What it removes are prefetches "
             "issued a hundred iterations ahead of loops that run once or "
             "twice. Off leaves such a loop's trip count unknown, which the "
             "pass reads as long enough to fetch ahead in."));

static cl::opt<bool> PrefetchCappedDistanceNeedsTripCount(
    "prefetch-capped-distance-needs-trip-count", cl::init(false), cl::Hidden,
    cl::desc(
        "Refuse a load whose distance came out past "
        "-prefetch-max-iterations-ahead in a loop whose trip count is "
        "unknown. Asking for more lead than the cap allows, in a loop that "
        "may run twice, leaves the address clamp fetching the same last "
        "element on every iteration."));

static cl::opt<bool> PrefetchRingRoundUpNeedsTripCount(
    "prefetch-ring-round-up-needs-trip-count", cl::init(false), cl::Hidden,
    cl::desc("Round a ring buffer's distance down rather than up when nothing "
             "bounds the loop's trip count. Rounding up to a power of two can "
             "very nearly double the lead time, which is only worth having if "
             "the loop is long enough to reach it; rounding down keeps the "
             "power of two and only costs coverage."));

static cl::opt<unsigned> PrefetchMaxCredibleTripCount(
    "prefetch-max-credible-trip-count", cl::init(1u << 20), cl::Hidden,
    cl::desc("Largest constant maximum trip count still read as a bound on the "
             "loop. SCEV bounds a loop counting an int to a runtime value by "
             "the range of the int, and such a bound describes the counter "
             "rather than the loop; past this it is discarded and the trip "
             "count is taken to be unknown."));

/// Whether a load stalls on memory long enough when it stalls, and often
/// enough, to be worth fetching for.
///
/// These are two questions and the profile's average answers neither. An
/// average is taken over the hits as well as the misses, and the two part
/// company exactly where the question is interesting: a load answered by L1
/// nine times in ten and by memory the tenth averages out near the L1 figure,
/// while the tenth waits as long as any load in the program does. Reading a
/// latency threshold against that average turns such a load away, and it is the
/// one with the most stall to remove.
///
/// So the depth question is asked of the misses alone -- how long the accesses
/// that missed actually waited -- and the frequency question of the stall they
/// expose spread back over every access, which is what a prefetch issued on
/// every iteration has to pay for. A load can fail either: one answered from
/// L2 every time is never slow enough, and one that reaches memory a thousandth
/// of the time is not slow often enough, however far away that thousandth went.
///
/// Nothing downstream turns the second sort away. The profitability test
/// compares a benefit and an overhead both proportional to the sample count,
/// which cancels the count out and leaves no floor on frequency at all.

/// slowShare including L2 misses, mirroring LoadProfileEntry::slowShare but
/// adding DS_L2 to the set of "slow" data sources.
static float slowShareWithL2(const LoadProfileEntry &P) {
  float Share = P.sourceShare(LoadProfileEntry::DS_L2);
  for (uint8_t Level : {LoadProfileEntry::DS_L3, LoadProfileEntry::DS_DRAM,
                        LoadProfileEntry::DS_REMOTE})
    Share += P.sourceShare(Level);
  return std::max(Share, P.tlbWalkShare());
}

/// slowLatency including L2, mirroring LoadProfileEntry::slowLatency.
static float slowLatencyWithL2(const LoadProfileEntry &P, float FastBaseline) {
  if (!P.Count)
    return 0.0f;
  float Mean = (float)P.AvgLatency;
  if (!P.attributionTrusted(PrefetchMinAttributedShare))
    return Mean;
  float Share = slowShareWithL2(P);
  if (Share <= 0.0f)
    return 0.0f;
  float Slow = (Mean - (1.0f - Share) * FastBaseline) / Share;
  return std::clamp(Slow, Mean, std::max((float)P.MaxLatency, Mean));
}

/// exposedStall including L2, mirroring LoadProfileEntry::exposedStall.
static float exposedStallWithL2(const LoadProfileEntry &P, float FastBaseline) {
  float Slow = slowLatencyWithL2(P, FastBaseline);
  if (Slow <= FastBaseline)
    return 0.0f;
  float Share = P.attributionTrusted(PrefetchMinAttributedShare)
                    ? slowShareWithL2(P)
                    : 1.0f;
  return Share * (Slow - FastBaseline);
}

/// Returns the slow share, L2-inclusive when -prefetch-include-l2 is set.
static float effectiveSlowShare(const LoadProfileEntry &P) {
  return PrefetchIncludeL2 ? slowShareWithL2(P) : P.slowShare();
}

/// Returns the slow latency, L2-inclusive when -prefetch-include-l2 is set.
static float effectiveSlowLatency(const LoadProfileEntry &P,
                                  float FastBaseline) {
  return PrefetchIncludeL2
             ? slowLatencyWithL2(P, FastBaseline)
             : P.slowLatency(FastBaseline, PrefetchMinAttributedShare);
}

/// Returns the exposed stall, L2-inclusive when -prefetch-include-l2 is set,
/// and read under the same -prefetch-min-attributed-share floor as
/// effectiveSlowLatency(), so that the gate, the verbose dump and the remark
/// all report the figure the decision was taken on.
static float effectiveExposedStall(const LoadProfileEntry &P,
                                   float FastBaseline) {
  return PrefetchIncludeL2
             ? exposedStallWithL2(P, FastBaseline)
             : P.exposedStall(FastBaseline, PrefetchMinAttributedShare);
}

/// The share of the accesses that came from memory rather than from any cache.
///
/// L3 is excluded, which is what separates this from slowShare(): an access
/// answered by the last-level cache found the line still resident, and that is
/// the thing being asked about. slowShare() counts L3 as slow because in
/// latency terms it is, but here it points the other way.
static float memoryShare(const LoadProfileEntry &P) {
  return P.sourceShare(LoadProfileEntry::DS_DRAM) +
         P.sourceShare(LoadProfileEntry::DS_REMOTE);
}

/// Whether the line this load reads is gone by the time it is read again.
///
/// Not a question about the source, which would have to be answered across
/// call boundaries and would answer the wrong thing anyway -- a line
/// re-referenced after it has been evicted was fetched twice, not reused. The
/// profile records where each access was answered, which settles it directly.
///
/// False where no sample's level was determined: sourceShare divides by the
/// attributed count, so absent evidence reads as no evidence rather than as
/// evidence of reuse, and the line is kept.
static bool isStreamingLoad(const LoadProfileEntry &P) {
  return P.attributedCount() && memoryShare(P) >= PrefetchStreamingShare;
}

/// The share of the accesses some cache level was slow to answer, with the page
/// walk left out of it.
///
/// slowShare() takes the larger of this and the walk share, because a sample
/// that walked waited on memory whether or not the level it names says so. Here
/// the two have to be told apart instead, since what a prefetch can do about
/// them is not the same thing. Follows -prefetch-include-l2, so that the misses
/// weighed against the walk are the ones the rest of the model is counting.
static float cacheSlowShare(const LoadProfileEntry &P) {
  float Share =
      PrefetchIncludeL2 ? P.sourceShare(LoadProfileEntry::DS_L2) : 0.0f;
  for (uint8_t Level : {LoadProfileEntry::DS_L3, LoadProfileEntry::DS_DRAM,
                        LoadProfileEntry::DS_REMOTE})
    Share += P.sourceShare(Level);
  return Share;
}

/// Whether what this load waits on is the translation rather than the data.
///
/// A page walk is a chain of memory accesses in its own right, and the model
/// counts it as stall because in latency terms it is. The thought this asks
/// about is that a prefetch fetches a line into cache and puts no translation
/// anywhere the load can reach, so on a load whose wait is mostly page table it
/// would remove nothing and leave an instruction per iteration behind.
///
/// Measurement did not bear that out and the refusal is off by default: on
/// AArch64 a prfm translates its address and fills the TLB like any other
/// access, and xalancbmk's hot XMLReader scanning loads -- which reach no cache
/// level the profile can name and are delinquent on their walk share alone --
/// are on the winning side. See universal-prefetcher-spec2017-optimization.md
/// §8.
///
/// Two conditions, so that neither alone turns away loads worth fetching for. A
/// load that walks on one access in twenty walks too rarely for the walk to be
/// what it waits on, whatever else it does. And a load that walks often but
/// misses cache more often is waiting on the data first, so the walk must also
/// be the larger half.
///
/// False where no sample's level was determined. The share the walk would have
/// to outweigh is then unmeasured rather than zero, and an absent measurement
/// is not evidence that the data was near -- the same reading isStreamingLoad
/// gives it.
static bool isTranslationBound(const LoadProfileEntry &P) {
  if (!P.attributedCount())
    return false;
  float Walks = P.tlbWalkShare();
  return Walks > PrefetchMaxTlbWalkShare && Walks > cacheSlowShare(P);
}

static bool isDelinquentLoad(const LoadProfileEntry &P) {
  if (!P.Count)
    return false;
  // Below the floor the entry is one or two accesses, and the questions asked
  // of it next -- was it slow, how slow, was it the walk -- are each a share of
  // that. A single DRAM sample answers all of them at 1.000, which is not the
  // load's behaviour but the only value the arithmetic can return.
  if (P.Count < PrefetchMinProfileCount)
    return false;
  if (isTranslationBound(P))
    return false;
  float SL = effectiveSlowLatency(P, L1LatencyCycles);
  if (SL < (float)PrefetchMinLatency)
    return false;
  float ES = effectiveExposedStall(P, L1LatencyCycles);
  return ES >= PrefetchMinExposedStall;
}

/// Whether \p P accounts for too little of the program to be worth an
/// instruction in every iteration of its loop, \p Total being every load
/// sample the profile holds.
///
/// Kept out of isDelinquentLoad on purpose. That runs before cache lines are
/// merged, so removing an entry there changes which candidates are folded into
/// which and what merged count and latency the survivors end up with -- the
/// existing absolute floor sits there and was measured adding a placement it
/// was only meant to be able to remove. This is asked after the merge instead,
/// where it can only subtract.
///
/// A zero \p Total means no annotator recorded one, which is not the same as a
/// profile with no samples in it. An unknown denominator leaves every candidate
/// alone; read as zero it would refuse every one of them.
static bool isBelowProfileCountShare(const LoadProfileEntry &P,
                                     uint64_t Total) {
  if (PrefetchMinProfileCountShare <= 0.0f || Total == 0)
    return false;
  // In double: a long profiling run reaches counts a float cannot tell from
  // their neighbours, and the shares being compared run down to 10^-6.
  double Share = (double)P.Count / (double)Total;
  return Share < (double)PrefetchMinProfileCountShare;
}

// ============================================================================
// Statistics
// ============================================================================

STATISTIC(NumCandidatesTotal, "Total prefetch candidates identified");
STATISTIC(NumCandidatesLayer1, "Candidates from Layer 1 (loop-local)");
STATISTIC(NumCandidatesLayer2, "Candidates from Layer 2 (cross-function)");
STATISTIC(NumCandidatesLayer3, "Candidates from Layer 3 (call-chain)");
STATISTIC(NumPrefetchesDirB, "Prefetches inserted (Direction B, loop-based)");
STATISTIC(NumPrefetchesDirBIndirect,
          "Prefetches inserted (Direction B indirect)");
STATISTIC(NumPrefetchesDirA, "Prefetches inserted (Direction A, call-chain)");
STATISTIC(NumPartialInlined, "Partial inlining performed");
STATISTIC(NumRingBuffersUsed, "Ring buffers used for two-level indirect");
STATISTIC(NumChainPipelines, "Chain-slot prefetches inserted (one-step copy)");
STATISTIC(NumGuardedLoadBranches,
          "Slice load read inside a copy of the source's own null test");
STATISTIC(NumSkippedChainCover,
          "Chain candidates whose step a single iteration cannot cover");
STATISTIC(NumSkippedChainRead,
          "Chain candidates whose copy cannot be read safely");
STATISTIC(NumSkippedProfit, "Candidates skipped by profitability check");
STATISTIC(NumSkippedBudget, "Candidates skipped by budget limit");
STATISTIC(NumSkippedSafety, "Candidates skipped by safety check");
STATISTIC(NumSkippedDistance, "Candidates skipped by distance check");
STATISTIC(NumSkippedIndirect,
          "Candidates skipped because the address did not decompose");
STATISTIC(NumSkippedSlice,
          "Candidates skipped because the callee's address slice could not be "
          "extracted");
STATISTIC(
    NumSkippedInline,
    "Candidates skipped because the callee could not be partially inlined");
STATISTIC(NumSkippedMissDensity,
          "Loops skipped as memory-throughput saturated");
STATISTIC(NumSkippedColdPath, "Candidates skipped as sitting on a cold path");
STATISTIC(NumSkippedColdSite,
          "Candidates skipped as sitting on a site the program rarely runs");
STATISTIC(NumSkippedColdShare,
          "Candidates skipped as too small a share of the program's samples");
STATISTIC(NumSkippedTlbWalk,
          "Loads skipped as waiting on translation rather than on data");
STATISTIC(NumPreLoopPrefetches, "Prefetches inserted in a loop preheader");
STATISTIC(NumPromotedPrefetches,
          "Prefetches for a short inner loop issued from the enclosing loop");
STATISTIC(NumSkippedSameCacheLine,
          "Candidates already covered by another's line");
STATISTIC(NumSkippedByteDistance,
          "Cloned-slice candidates prefetching inside the line being read");
STATISTIC(NumSkippedRingNonConstStep,
          "Ring-buffer candidates whose step is not a compile-time constant");
STATISTIC(NumStreamingPrefetches,
          "Prefetches asking the hardware to drop the line");
STATISTIC(NumBatchPipelines,
          "Batch-pipeline prefetches inserted at producing stores");
STATISTIC(NumSkippedBatchShape,
          "Candidates not shaped like a produced-then-consumed pointer array");
STATISTIC(NumSkippedBatchAlias,
          "Batch-pipeline candidates whose array or target field may be "
          "rewritten between the loops");
STATISTIC(NumSkippedBatchLead,
          "Batch-pipeline candidates whose structural lead is below the floor");
STATISTIC(NumChasePipelines,
          "Chase-slot prefetches inserted behind the source's null test");
STATISTIC(NumChasePayloadPrefetches,
          "Chase payload prefetches the node: the distance spelled "
          "or deriver from the profiled average latency, the side the slot "
          "stride walks");
STATISTIC(NumSkippedChaseCarrier,
          "Candidates whose address is carried by a pointer chase, not an "
          "induction variable");
STATISTIC(NumSkippedConditionalRead,
          "Loads skipped as the loop runs them only conditionally");

/// Which gate last refused a candidate, for `-prefetch-verbose-dump` to name.
///
/// The counters above already hold this, and in the build this pass is measured
/// in they hold it nowhere: Release with `LLVM_FORCE_ENABLE_STATS` off makes
/// `STATISTIC` a class whose `operator++` does nothing and which `-stats` never
/// prints, and takes `LLVM_DEBUG` with it. So every refusal was recorded into
/// storage that is compiled out, and the one output that survives -- `errs()`
/// under the verbose dump -- was written only where a prefetch was placed. A
/// census could say a candidate was reported and never placed; it could not say
/// what stopped it.
///
/// The line number is the load-bearing half. There are seven counters and some
/// sixty refusal sites, so the counter names a category -- `Safety` covers both
/// "the callee is indirect" and "the index load is not clamped" -- while
/// `__LINE__` names exactly one `if`, and names it without anyone having to
/// invent and then keep correct sixty descriptive strings.
///
/// `thread_local` because an LTO link compiles one module per backend thread;
/// a slot shared across them would report one thread's refusal against
/// another thread's candidate.
static thread_local const char *LastSkipCounter = nullptr;
static thread_local unsigned LastSkipLine = 0;

/// Bump a skip counter and remember which one it was and where.
///
/// Every `++NumSkipped*` in this file goes through here. The counter behaves
/// exactly as before in a build that has counters; the slots are what a build
/// without them reads.
#define PREFETCH_SKIP(Counter)                                                 \
  do {                                                                         \
    ++(Counter);                                                               \
    LastSkipCounter = #Counter;                                                \
    LastSkipLine = __LINE__;                                                   \
  } while (0)

// ============================================================================
// Data structures
// ============================================================================

namespace {

/// Describes which layer a prefetch candidate comes from.
enum class CandidateLayer { LoopLocal, CrossFunction, CallChain };

/// Describes the prefetch placement direction.
enum class PrefetchDirection {
  Skip,
  DirectionA,
  DirectionB,
  DirectionBIndirect,
  // Issued from the loop the load is in, but a distance counted in the
  // iterations of the loop enclosing it, because the inner one is too short to
  // supply that distance itself.
  DirectionBPromoted,
  // A load whose own value is the index of its next access -- a hash-chain
  // slot, a probe sequence, a linked walk -- prefetched by copying the load
  // to the top of the loop and prefetching the slot the copy names. The
  // distance is not a choice: one step of the chain is all that can be known
  // without walking the chain, so it is always 1, and what the copy's own
  // miss is covered by is the prefetch the previous iteration issued.
  DirectionBChain,
  // A load in loop B that reads a fixed offset through a pointer loaded
  // from an array, where a loop A that has already finished stored those
  // pointers. The prefetch is issued in A, right after each store, so the
  // lead is the boundary between the loops rather than a distance in
  // either, and the address is the store's own value operand -- the first
  // direction that speculates nothing.
  DirectionBBatch,
  // A load read through a pointer the loop is chasing -- the next node's
  // key in a skiplist walk, where the tower read's result is both the
  // chase's next value and the candidate's base. The distance is the one
  // hop the chase itself defines, as the chain direction's is its one
  // step; what the chain direction cannot do here is name the slot, its
  // projection running through a GEP whose index the loop varies, and
  // what no distance can do is say where the walk stands n iterations
  // out -- that is data. The hop is read inside the source's own null
  // test, where the node the chase just named is already validated, so
  // the test stands in for the clamp the other clone-load directions
  // build, and the prefetches are guarded by the hop's own null test in
  // a diamond the rest of the arm runs around.
  DirectionBChase
};

/// A delinquent load identified as a prefetch candidate.
struct PrefetchCandidate {
  CandidateLayer Layer;
  LoadInst *Load;
  Function *CallerFunc;
  CallBase *CallSite = nullptr; // For Layer 2 and 3
  Loop *L = nullptr;            // For Layer 1 and 2
  LoadProfileEntry Profile;
};

/// Information about an indirect memory access pattern (e.g. b[a[i]]).
/// Stores the use-def chain from the loop induction variable to the
/// target load, enabling two-level prefetch generation.
struct IndirectAccessInfo {
  /// The loop induction variable PHI node.
  PHINode *IV = nullptr;
  /// The step of \p IV's recurrence, **signed**, in whatever units \p IV counts
  /// in -- the loop's own units for an integer, bytes for a pointer. It is
  /// loop-invariant but not necessarily a constant: under
  /// `-prefetch-nonconstant-indirect-step` it can be any loop-invariant SCEV
  /// safe to expand, and then its sign is not known until the loop runs. Every
  /// consumer of it is written so that only clampAdvancedIV() cares about the
  /// sign, and that one settles it at run time.
  const SCEV *Step = nullptr;

  /// \p Step split into the magnitude-and-sign pair the pass used to store,
  /// when it is a compile-time constant; nullopt when it is not.
  ///
  /// Every path that existed before a run-time step was allowed goes through
  /// this, so a constant-step loop keeps producing exactly the instructions it
  /// always did -- including the choice between an `sle` and an `sge` clamp,
  /// which the run-time form expresses differently and equivalently.
  std::optional<std::pair<int64_t, bool>> constStep() const {
    const auto *C = dyn_cast_or_null<SCEVConstant>(Step);
    if (!C)
      return std::nullopt;
    int64_t S = C->getAPInt().getSExtValue();
    return std::make_pair(S < 0 ? -S : S, S > 0);
  }

  /// The intermediate index loads (e.g. a[i] in b[a[i]]). There is more than
  /// one when the address needs several at the same level, as
  /// m[r[i]*ncols + c[i]] does. They are siblings rather than a chain: each
  /// one's own address is affine in the IV, so none is reached through another.
  SmallVector<LoadInst *, 2> IndexLoads;

  /// Slice instructions no index load's value reaches, in topological order
  /// (definitions before uses). E.g. [gep a, iv]
  SmallVector<Instruction *, 8> PreIndexInsts;

  /// Slice instructions reached from some index load, in topological order.
  /// E.g. [mul idx 16, gep b, ...]
  SmallVector<Instruction *, 8> PostIndexInsts;

  /// The loads among those, i.e. the ones addressed by another load's value
  /// rather than by the induction variable. They are what makes the chain
  /// deeper than b[a[i]]. There is no address to advance for one of these, so
  /// prefetching it means cloning the slice up to it a second time, further
  /// ahead than the clone that computes the target's address.
  SmallVector<LoadInst *, 2> DeepLoads;

  /// The whole slice in topological order: what feeds the index loads, the
  /// index loads, then what they feed.
  SmallVector<Instruction *, 16> orderedSlice() const {
    SmallVector<Instruction *, 16> All(PreIndexInsts.begin(),
                                       PreIndexInsts.end());
    All.append(IndexLoads.begin(), IndexLoads.end());
    All.append(PostIndexInsts.begin(), PostIndexInsts.end());
    return All;
  }

  /// A PHI in the address slice that merges the arms of the branch or switch
  /// deciding between them, and the selects that reproduce it in the single
  /// block the slice is cloned into.
  struct SelectRecipe {
    /// What that terminator tests: a branch's i1 condition, or a switch's
    /// operand.
    Value *Cond;
    struct Arm {
      /// The value of \p Cond this arm is taken on. The last arm is what the
      /// chain of selects falls through to, so its own is never read.
      Constant *Case;
      Value *Val;
    };
    SmallVector<Arm, 4> Arms;
  };
  DenseMap<const PHINode *, SelectRecipe> PhiSelects;

  /// Header PHIs in the address slice that carry a value across the back edge,
  /// mapped to the value they carry. What such a PHI holds on one iteration is
  /// what the loop computed on the one before, so the clone does not rebuild
  /// the PHI: it is the clone of the carried value, which is the same slice
  /// advanced by the same amount. The address that comes out is then the one
  /// the loop reads a further iteration on -- an address it does read, one
  /// iteration later than the distance asked for, which is the direction to err
  /// in and is why the carried value can stand in for the PHI unshifted.
  ///
  /// Only a value the PHI does not itself reach is admitted. A PHI reached from
  /// its own carried value is a recurrence, and a recurrence has no iteration
  /// the loop has not reached yet to be advanced to: getting there means
  /// walking it, which is the work the prefetch was meant to get ahead of.
  DenseMap<const PHINode *, Value *> CarriedPhis;

  /// The header PHI of a self-referential chain: the load's value, fed back
  /// through the back edge, is the index of the load's next access. The
  /// recurrence matchCarriedPhi refuses is here exactly the shape wanted --
  /// reaching iteration i+1 means walking one dependent step, and the walk is
  /// what DirectionBChain turns into the copy at the top of the loop. Set
  /// only when that one step is the whole distance: the projection from the
  /// PHI to the load's address (a mask, a zext, a GEP on an invariant base)
  /// is everything between them, and no other memory access than the target
  /// load itself is on the path.
  PHINode *ChainPhi = nullptr;

  /// The load the chain walks, kept beside ChainPhi for the cost and the
  /// codegen, which copy it and need to know which read they are copying.
  LoadInst *ChainLoad = nullptr;

  /// Slice divisions whose divisor the clone has to force off the values that
  /// trap before running them.
  SmallPtrSet<const Instruction *, 2> SanitizeDivisor;

  /// Slice loads whose address is not bounded by the induction variable, and
  /// the object the clone has to hold that address inside of. The object's
  /// extent is what makes the load safe to run early; without one the load is
  /// rejected instead.
  struct PointerBound {
    Value *Base;
    uint64_t MaxOffset;
  };
  DenseMap<const Instruction *, PointerBound> SanitizePointer;

  /// Slice loads with no such object, which the clone reads with SVE's
  /// non-faulting load instead. It answers zero where an ordinary load would
  /// fault, which is what the clamp above buys with three instructions and an
  /// object to point at; this needs neither.
  SmallPtrSet<const Instruction *, 2> NonFaultingLoads;

  /// Slice loads the source itself null-tests before reading, mapped to the
  /// value the test compares against null. The clone re-runs a copy of that
  /// test on its own iteration of the tested value and reads the load as an
  /// ordinary load inside the region the copy admits, which needs no object
  /// and no non-faulting instruction. One guard per slice: a second would
  /// need a nested region or a conjunction.
  DenseMap<const Instruction *, Value *> GuardedLoads;

  /// Whether the analysis succeeded.
  bool Valid = false;
};

/// Placement decision for a candidate.
struct PlacementDecision {
  PrefetchDirection Dir = PrefetchDirection::Skip;
  Loop *TargetLoop = nullptr;
  unsigned Distance = 0; // Iterations ahead (Direction B) or 0 (Direction A)

  // For DirectionBIndirect: multi-level prefetch distances. One entry per
  // Indirect.IndexLoads entry, zero where that index load needs no prefetch of
  // its own.
  SmallVector<unsigned, 2> IndexDistances;
  unsigned DataDistance = 0; // n: data prefetch distance
  bool CanBoundCheck = true; // Whether boundary check is possible
  IndirectAccessInfo Indirect;

  // Cycles one iteration of TargetLoop takes, as estimated when the distances
  // above were picked. Kept so they can be picked again if the schedule has to
  // change after the fact.
  unsigned IterTime = 0;

  // For DirectionA: instructions certain to run between the prefetch and the
  // load. Recorded whether or not the gate was asked to use it, so that a build
  // can report what the lead times of the placements it made actually are.
  unsigned CallChainLead = 0;

  // Whether a[i+n] is to be carried to the demand load in a ring buffer rather
  // than read a second time. Decided once, where the distance is picked, since
  // the ring's size and the distance are the same number.
  bool UseRingBuffer = false;

  // One entry per Indirect.DeepLoads entry, zero where that load needs no
  // prefetch of its own. A nonzero one buys a second clone of the slice up to
  // that load, at that distance.
  SmallVector<unsigned, 2> DeepDistances;

  // For DirectionBPromoted: how many prefetches it takes to cover the span the
  // inner loop reads, and how many of its iterations each one covers.
  // TargetLoop is the enclosing loop whose iterations Distance counts; the
  // candidate's own loop is the short one they are issued from.
  unsigned PromotedCount = 0;
  uint64_t PromotedItersPerLine = 1;

  // For DirectionBBatch: the stores in the producing loop that write the
  // pointer array the consuming loop reads through, the constant offset the
  // consumer dereferences them at, and the structural lead from a store to
  // the consuming load. TargetLoop is the consuming loop (the candidate's
  // own); the prefetches go after BatchStores in the producing loop, and
  // Distance is 0 by construction -- the lead is not a distance.
  struct BatchStore {
    StoreInst *Store;     // the store of the pointer into the array
    BasicBlock *Block;    // its block, in the producing loop
    unsigned BlockWeight; // BFI weight of Block, for the lead estimate
  };
  SmallVector<BatchStore, 4> BatchStores;
  APInt BatchOffset{64, 0}; // constant byte offset the consumer reads at
  unsigned BatchLead = 0;   // estimated cycles store -> consuming load

  // For DirectionBBatch where the producing loop is a callee's: the call
  // that fills the array (its pointer argument), the mask it returns --
  // the consumer's loop iterates that mask's set bits, and only those slots
  // hold pointers the callee produced; the rest are stale -- and the array
  // base with the element type its slots hold. The prefetches are emitted
  // as a generated loop right after the call, walking the mask.
  CallBase *BatchCall = nullptr;
  Value *BatchMask = nullptr;
  Value *BatchArr = nullptr;   // the array base, as passed to the callee
  Type *BatchElemTy = nullptr; // the pointer type its slots hold

  unsigned numIndexPrefetches() const {
    return count_if(IndexDistances, [](unsigned D) { return D > 0; });
  }
  unsigned numDeepPrefetches() const {
    return count_if(DeepDistances, [](unsigned D) { return D > 0; });
  }

  // For DirectionA and Layer 2 partial inlining: callee address slice info
  struct CalleeSliceData {
    SmallVector<Instruction *, 16> Slice; // topological order
    Argument *IVArg = nullptr;            // callee arg matching caller IV
    bool Safe = false;

    // A PHI in the slice merging two or more different addresses: the arms of a
    // branch, or the copies an unrolled probe loop left behind. Each arm is an
    // address the callee reads on some path, so the slice is cloned once per
    // arm and each clone gets its own prefetch.
    PHINode *MergedAddr = nullptr;
    unsigned MergedArms = 0;

    // Loads the slice reads out of the callee's own stack slots, each mapped to
    // the value the callee stored there. Neither the load nor the slot is in
    // Slice: everywhere an operand names one of these loads, the value it maps
    // to is what stands in for it.
    DenseMap<const Value *, Value *> Forwarded;

    // Loads in the slice the callee reaches only under a branch, to be emitted
    // as the non-faulting sequence rather than as loads.
    SmallPtrSet<const Instruction *, 4> NonFaultingLoads;

    Value *resolve(Value *V) const {
      for (unsigned Hops = 0; Hops != 8; ++Hops) {
        auto It = Forwarded.find(V);
        if (It == Forwarded.end())
          return V;
        V = It->second;
      }
      return V;
    }

    unsigned armCount(unsigned Cap) const {
      return MergedAddr ? std::min(MergedArms, std::max(Cap, 1u)) : 1;
    }
  };
  std::optional<CalleeSliceData> CalleeSlice;
};

/// Module-level precomputed information about delinquent loads.
struct DelinquentInfo {
  DenseSet<Function *> FuncsWithDelinquentLoads;
  DenseMap<Function *, unsigned> FuncInsns;
  /// Every load sample the profile holds, as the annotator recorded it on the
  /// module; zero where no annotator ran. Module-scoped like everything else
  /// here, and read by isBelowProfileCountShare.
  uint64_t ProfileTotalCount = 0;
  // The module the pointers above belong to. This is a function pass, so the
  // scan is cached across the functions of one module; the pointers are
  // meaningless once a different module is being compiled.
  //
  // The pointer is a guard against recomputing, not against staleness: a
  // destroyed module frees an address the next one is free to be allocated at,
  // which an LTO link does for every backend module it compiles. The cache is
  // dropped at each module boundary instead, and this only answers whether the
  // module in hand has been scanned yet.
  const Module *ForModule = nullptr;

  void clear() {
    FuncsWithDelinquentLoads.clear();
    FuncInsns.clear();
    ProfileTotalCount = 0;
    ForModule = nullptr;
  }
};

} // end anonymous namespace

// ============================================================================
// UniversalDataPrefetch implementation
// ============================================================================

namespace {

/// Defined below, next to the other slice codegen; declared here because the
/// partial-inline clone reaches it first. \p Emitted collects the FFR-touching
/// instructions this call creates, so that the guard on the register can tell
/// them from anyone else's.
static Value *
emitNonFaultingLoad(Value *Ptr, Type *ValTy, IRBuilder<> &Builder,
                    const Twine &Name,
                    SmallPtrSetImpl<const Instruction *> &Emitted);

/// The core implementation class for universal data prefetching.
class UniversalDataPrefetch {
public:
  UniversalDataPrefetch(Function &F, AliasAnalysis *AA, BlockFrequencyInfo *BFI,
                        DominatorTree *DT, LoopInfo *LI, ScalarEvolution *SE,
                        const TargetTransformInfo *TTI,
                        OptimizationRemarkEmitter *ORE, ProfileSummaryInfo *PSI,
                        std::function<TargetLibraryInfo &(Function &)> GetTLI)
      : F(F), AA(AA), BFI(BFI), DT(DT), LI(LI), SE(SE), TTI(TTI), ORE(ORE),
        PSI(PSI), GetTLI(GetTLI) {}

  bool run();

  /// Whether run() changed the CFG, rather than only adding instructions.
  bool changedCFG() const { return ChangedCFG; }

  /// Name, under -prefetch-verbose-dump, the load a prefetch was just placed
  /// for and the profile figures it was admitted on.
  ///
  /// The dump the pass had before this reported per-function counts, which
  /// answers how much the pass did but not what it did it for. Those are
  /// different questions, and taking one for the other has misled this work
  /// once already: the loads a profile ranks hottest and the loads the pass
  /// ends up fetching for are close to disjoint sets, so a heuristic tuned
  /// against the first can leave the second untouched.
  ///
  /// One line, built whole and written once, because an LTO link has a backend
  /// thread per module and interleaves anything written in pieces.
  void reportCandidateFields(raw_ostream &OS, const PrefetchCandidate &C);
  void reportCandidate(const PrefetchCandidate &C);
  void reportInsertion(const PrefetchCandidate &C, const PlacementDecision &P);

  /// Name the gate that turned a candidate away, with the same profile figures
  /// the candidate line carried so a census can be grouped by reason without
  /// joining the two back together.
  ///
  /// Refusals are the candidate lines minus the placed ones, which is how they
  /// were read until now -- a set difference that says a load was refused and
  /// nothing about by what. Which of the two questions matters depends on the
  /// benchmark: 523 places where nothing misses, and 505 refuses 29 of the 31
  /// candidates whose accesses miss a fifth of the time. The second of those
  /// cannot be worked on from placement lines at all.
  void reportRejection(const PrefetchCandidate &C);

  /// Drop what the last module's scan found. An LTO link compiles one module
  /// per backend thread and destroys it before the next, so the cache has to
  /// be given up at every module boundary rather than left for a pointer
  /// comparison to notice.
  static void invalidateDelinquentInfo() { CachedInfo.clear(); }

private:
  Function &F;
  AliasAnalysis *AA;
  BlockFrequencyInfo *BFI;
  DominatorTree *DT;
  LoopInfo *LI;
  ScalarEvolution *SE;
  const TargetTransformInfo *TTI;
  OptimizationRemarkEmitter *ORE;
  ProfileSummaryInfo *PSI;
  /// Sites of this function isColdSite turned down.
  unsigned NumColdSites = 0;
  std::function<TargetLibraryInfo &(Function &)> GetTLI;

  // DT and LI above describe the function being transformed. Deciding whether a
  // PHI in a callee's address slice is one a loop carries needs the callee's
  // own, and nothing hands those out for a function this pass is not running
  // on.
  struct CalleeAnalyses {
    DominatorTree DT;
    LoopInfo LI;
    PostDominatorTree PDT;
    bool PDTComputed = false;
    std::unique_ptr<AssumptionCache> AC;
    std::unique_ptr<BasicAAResult> BAA;
    std::unique_ptr<AAResults> AA;
  };
  DenseMap<Function *, std::unique_ptr<CalleeAnalyses>> CalleeAnalysisCache;
  LoopInfo &getCalleeLoopInfo(Function *Callee);
  PostDominatorTree &getCalleePDT(Function *Callee);
  DominatorTree &getCalleeDT(Function *Callee);
  AAResults &getCalleeAA(Function *Callee);

  // Module-level cached info. An LTO link runs one backend per thread, each
  // over a module of its own, so the scan is per thread as well.
  static thread_local DelinquentInfo CachedInfo;

  // Budget tracking
  unsigned Budget = 0;

  // The FFR-touching instructions this pass has emitted into F, which the
  // guard in canUseNonFaultingLoad must not count as a reason to refuse the
  // next candidate. One of these objects exists per function, so this is
  // per-function state and needs no resetting.
  SmallPtrSet<const Instruction *, 8> EmittedFFR;

  // Whether a guarded slice load split a block, which the new pass manager
  // must not be told preserved the CFG.
  bool ChangedCFG = false;

  // --- Phase 0: Precompute ---
  void precomputeDelinquentInfo();

  // --- Step 1: Candidate identification ---
  std::vector<PrefetchCandidate> identifyCandidates();
  void dedupCacheLines(std::vector<PrefetchCandidate> &Candidates);
  bool sharesCacheLine(Value *A, Value *B);

  // --- Step 2: Partial inlining for Layer 2 candidates ---
  bool shouldPartialInline(Function *Callee, CallBase *CB);
  bool callerArgIsLoaded(CallBase *CB, Loop *L, const Argument *IVArg);
  bool analyzeCalleeSlice(Function *Callee, LoadInst *CalleeLoad, CallBase *CB,
                          Loop *L, PlacementDecision::CalleeSliceData &Info);
  bool
  generatePartialInlinePrefetch(PrefetchCandidate &C,
                                const PlacementDecision::CalleeSliceData &Info,
                                Loop *L, unsigned Distance);

  // --- Step 3: Address slice extraction ---
  void extractAddressSlice(LoadInst *Load,
                           SmallVectorImpl<Instruction *> &Slice);

  // --- Step 4: Placement decision ---
  PlacementDecision findPlacement(PrefetchCandidate &C);
  bool tryIndirectPlacement(PrefetchCandidate &C, PlacementDecision &P);
  bool tryBatchPipelinePlacement(PrefetchCandidate &C, PlacementDecision &P);
  bool tryBatchPipelineL2(PrefetchCandidate &C, PlacementDecision &P);
  bool tryBatchPipelineStructField(PrefetchCandidate &C, PlacementDecision &P);
  bool analyzeIndirectAccess(PrefetchCandidate &C, IndirectAccessInfo &Info);
  bool buildPhiSelectRecipe(PHINode *PN, Loop *L,
                            IndirectAccessInfo::SelectRecipe &R);
  Value *cloneSliceInst(Instruction *I, const IndirectAccessInfo &Info,
                        DenseMap<Value *, Value *> &VMap, IRBuilder<> &Builder,
                        StringRef Suffix);
  bool canUseNonFaultingLoad(const LoadInst *LI,
                             bool AllowAtomic = false) const;
  bool targetHasNonFaultingLoads() const;
  bool preferBypassBranch() const;

  // --- Step 5: Profitability ---
  bool isProfitable(const PrefetchCandidate &C, const PlacementDecision &P);
  unsigned estimateHotPathCost(const PrefetchCandidate &C,
                               const PlacementDecision &P);
  unsigned countHotPathInsts(Loop *L) const;
  void chargeBudget(unsigned Insts) { Budget -= std::min(Budget, Insts); }
  unsigned computeSliceCostTTI(const SmallVectorImpl<Instruction *> &Slice);

  // --- Step 6: Code generation ---
  bool generateCode(PrefetchCandidate &C, const PlacementDecision &P);
  bool generateChainPrefetchCode(PrefetchCandidate &C,
                                 const PlacementDecision &P);
  bool generateChasePipelineCode(PrefetchCandidate &C,
                                 const PlacementDecision &P);
  bool generateBatchPrefetchCode(PrefetchCandidate &C,
                                 const PlacementDecision &P);
  bool generateMaskWalkCode(
      ArrayRef<std::pair<PrefetchCandidate *, const PlacementDecision *>>
          Group);
  bool generateIndirectPrefetchCode(PrefetchCandidate &C,
                                    const PlacementDecision &P);
  bool generateIndirectPrefetchCodeWithRingBuffer(PrefetchCandidate &C,
                                                  const PlacementDecision &P);
  bool canUseRingBuffer(const PlacementDecision &P);
  float indexReadCost(const IndirectAccessInfo &Info,
                      ArrayRef<unsigned> Covered);
  bool shouldUseRingBuffer(const PlacementDecision &P);
  void scheduleSliceDistances(PlacementDecision &P, unsigned n,
                              unsigned IterTime, unsigned MaxAhead,
                              bool WithDeepPrefetches = true);

  // --- Helper functions ---
  bool canUseLoopEndValue(Loop *L, Value *EndVal);
  Value *rebuildAtHeader(Loop *L, Value *V, IRBuilder<> *Builder,
                         Instruction *InsertPt, unsigned Depth = 0);
  Value *cloneCallerChain(PHINode *IV, Value *SafeIV, Value *V,
                          IRBuilder<> &Builder);
  bool isMissThroughputSaturated(Loop *L);
  bool isOnColdPath(const Instruction *I, Loop *L);
  bool isColdSite(const Instruction *I);
  const LoadProfileEntry *getLoadProfile(const Instruction *I);
  /// Decoded !load_prof metadata, held so the pointers getLoadProfile hands
  /// out stay good for as long as the pass runs.
  DenseMap<const Instruction *, std::unique_ptr<LoadProfileEntry>> Profiles;
  unsigned estimateIterationTime(Loop *L);
  unsigned estimateTripCount(Loop *L);
  unsigned profileTripCount(Loop *L);
  bool fitDistanceToTripCount(Loop *L, unsigned &Distance);
  bool distanceWithinReach(Loop *L, unsigned Raw);
  bool strideCoveredByHardware(int64_t StrideBytes) const;
  std::optional<uint64_t> indirectByteDistance(const PrefetchCandidate &C,
                                               const IndirectAccessInfo &Info,
                                               unsigned Distance);
  bool promoteToEnclosingLoop(const PrefetchCandidate &C,
                              const SCEVAddRecExpr *AddRec,
                              PlacementDecision &P);
  bool generatePromotedPrefetchCode(PrefetchCandidate &C,
                                    const PlacementDecision &P);
  /// Emits a prefetch of \p Addr at \p B's insertion point, taking the cache
  /// hint from what the profile says about the load the prefetch covers.
  /// \p P is null where nothing is known about that load. \p Locality, where
  /// set, takes the place of the hint: the chain-slot caller has a structure
  /// that says more than any profile does, its slot being read once and never
  /// again, and asks for the lowest keep hint outright.
  CallInst *emitPrefetch(IRBuilder<> &B, Value *Addr, const LoadProfileEntry *P,
                         std::optional<unsigned> LocalityHint = std::nullopt);
  unsigned emitPreLoopPrefetches(Loop *L, const SCEVAddRecExpr *AddRec,
                                 unsigned Distance, const LoadProfileEntry *P);
  unsigned countInsnsBefore(Instruction *I);
  unsigned countGuaranteedLeadInsns(Function *Callee, Instruction *Load);
  std::vector<LoadInst *> getDelinquentLoadsIn(Function *Callee);
};

thread_local DelinquentInfo UniversalDataPrefetch::CachedInfo;

void invalidateDelinquentInfoCache() {
  UniversalDataPrefetch::invalidateDelinquentInfo();
}

static SmallVector<Instruction *, 16>
sliceClosure(const IndirectAccessInfo &Info, Value *Upto);

static SmallVector<Instruction *, 16>
deepStageClones(const IndirectAccessInfo &Info, const PlacementDecision &P);

// ============================================================================
// Phase 0: Precompute module-level delinquent load info
// ============================================================================

void UniversalDataPrefetch::precomputeDelinquentInfo() {
  Module &M = *F.getParent();

  if (CachedInfo.ForModule == &M)
    return;

  LLVM_DEBUG(dbgs() << "[UniversalPrefetch] === Phase 0: Precompute ===\n");

  CachedInfo.FuncsWithDelinquentLoads.clear();
  CachedInfo.FuncInsns.clear();
  CachedInfo.ProfileTotalCount = getProfileTotalCount(M);

  // Pass 1: Find functions containing delinquent loads
  for (Function &Func : M) {
    if (Func.isDeclaration() || Func.empty())
      continue;
    bool HasDelinquent = false;
    for (BasicBlock &BB : Func) {
      for (Instruction &I : BB) {
        if (auto *LI = dyn_cast<LoadInst>(&I)) {
          if (const LoadProfileEntry *LPE = getLoadProfile(LI)) {
            // Counted here rather than in isDelinquentLoad, which is asked
            // about the same load from several places; this walk sees each
            // load in the module once.
            if (isTranslationBound(*LPE)) {
              PREFETCH_SKIP(NumSkippedTlbWalk);
              LLVM_DEBUG(dbgs()
                         << "  Waits on translation, not data (walks "
                         << LPE->tlbWalkShare() << " vs misses "
                         << cacheSlowShare(*LPE) << "): " << *LI << "\n");
            }
            if (isDelinquentLoad(*LPE)) {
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

  CachedInfo.ForModule = &M;

  LLVM_DEBUG(dbgs() << "  Module has "
                    << CachedInfo.FuncsWithDelinquentLoads.size()
                    << " functions with delinquent loads\n");
}

// ============================================================================
// Helper functions
// ============================================================================

const LoadProfileEntry *
UniversalDataPrefetch::getLoadProfile(const Instruction *I) {
  auto It = Profiles.find(I);
  if (It != Profiles.end())
    return It->second.get();

  std::unique_ptr<LoadProfileEntry> E;
  if (std::optional<LoadProfileEntry> Decoded = getLoadProfileMetadata(*I))
    E = std::make_unique<LoadProfileEntry>(*Decoded);
  return Profiles.insert({I, std::move(E)}).first->second.get();
}

// The loop's induction variable, asked without requiring dedicated exit blocks.
//
// Loop::getInductionVariable refuses any loop not in loop-simplify form, which
// is a preheader, a single latch, and exits reached only from inside the loop.
// The first two are what identifying an induction variable rests on -- the
// preheader carries its initial value and the latch its step -- and are also
// the only parts this pass needs, since everything it emits goes into the
// header or the preheader and it never inserts into an exit block at all.
//
// Dedicated exits are not preserved to the end of the pipeline, and the shape
// that loses them is the ordinary one: a counted loop under a guard leaves its
// exit block reachable from the guard as well as from the latch. Asking for
// them here rejected such a loop, and with it every candidate whose address
// has to be rebuilt on an advanced induction variable -- which for a call in
// the body is all of them.
//
// The rest mirrors Loop::getInductionVariable: the header PHI that SCEV reads
// as an induction and that the latch comparison tests, either directly or
// through its step.
static PHINode *findInductionVariable(Loop *L, ScalarEvolution &SE) {
  BasicBlock *Latch = L->getLoopLatch();
  if (!L->getLoopPreheader() || !Latch)
    return nullptr;
  ICmpInst *Cmp = L->getLatchCmpInst();
  if (!Cmp)
    return nullptr;

  Value *Op0 = Cmp->getOperand(0), *Op1 = Cmp->getOperand(1);
  for (PHINode &IndVar : L->getHeader()->phis()) {
    InductionDescriptor IndDesc;
    if (!InductionDescriptor::isInductionPHI(&IndVar, L, &SE, IndDesc))
      continue;
    Value *Step = IndVar.getIncomingValueForBlock(Latch);
    if (Step == Op0 || Step == Op1 || &IndVar == Op0 || &IndVar == Op1)
      return &IndVar;
  }
  return nullptr;
}

static std::optional<Loop::LoopBounds> findLoopBounds(Loop *L,
                                                      ScalarEvolution &SE) {
  if (PHINode *IV = findInductionVariable(L, SE))
    return Loop::LoopBounds::getBounds(*L, *IV, SE);
  return std::nullopt;
}

// The value \p IV stops at, i.e. what the loop's exit comparison holds it
// below.
//
// Loop::LoopBounds::getBounds, which this asks first, answers this only for
// an induction variable stepped by a binary operator. A pointer is stepped by a
// GEP, so InductionDescriptor::isInductionPHI builds its descriptor without an
// induction binary operator at all, and getBounds refuses for want of one. That
// is what left every `for (p = a; p != a + n; ++p)` without a bound, and with
// no bound there is no clamp, so the candidate was dropped before anything
// about it had been looked at.
//
// The value is in the latch's comparison either way, which is where getBounds
// reads it from once it has the step instruction it insisted on: the loop stops
// when the induction variable, or the value it hands to the next iteration,
// reaches what it is tested against. Taking the PHI's latch incoming value as
// that step instruction asks the same question of a pointer.
//
// The loop's own bound is preferred where it is available, so that nothing
// changes for the integer induction variables this used to be asked about --
// but only where it is this induction variable's. findInductionVariable answers
// with the PHI the latch tests, and a loop may step several and read through
// one its exit condition never mentions. Another PHI's bound says nothing about
// where this one stops, and the clamp built from it is not merely a worse
// prefetch: it addresses a load the clone really performs. Two i64 induction
// variables of one loop can run over entirely different ranges, so agreeing in
// type settles nothing; the question is which PHI the bound was derived for.
//
// Where the returned value stands relative to the last value the body runs at
// depends on what the exit comparison tests, and a caller that walks it back a
// step needs to know which case it has:
//
// - A comparison on the stepped value -- the latch condition of a rotated
//   loop, `icmp slt i.next, n` -- stops one past the last body value: the
//   iteration whose step produced it exits without the body using it.
//
// - A comparison on the induction variable itself -- an unrotated latch, or an
//   exit branch in a block that dominates the latch, `icmp eq %level, 0` --
//   runs on a value the body is using. The loop leaves on the first value that
//   fails the test, which is the returned value or, for a step that does not
//   land on it, a value further on; either way nothing between the start and
//   the returned value is skipped. Loads that run before that branch therefore
//   run at the returned value, and walking it back a step only loses reach.
//
// \p TestsSteppedValue and \p Cmp report the case and the comparison. A caller
// that leaves them null gets the end value alone.
static Value *findIVEndValue(Loop *L, PHINode *IV, ScalarEvolution &SE,
                             const DominatorTree &DT,
                             bool *TestsSteppedValue = nullptr,
                             ICmpInst **Cmp = nullptr) {
  auto Report = [&](bool Stepped, ICmpInst *C) {
    if (TestsSteppedValue)
      *TestsSteppedValue = Stepped;
    if (Cmp)
      *Cmp = C;
  };

  // Asking Loop::LoopBounds::getBounds here rather than findLoopBounds: the
  // latch's induction variable has just been found, and findLoopBounds would
  // only find it a second time to ask getBounds the very same question.
  if (findInductionVariable(L, SE) == IV)
    if (auto LB = Loop::LoopBounds::getBounds(*L, *IV, SE)) {
      // getBounds reads its final value off the latch comparison, from either
      // operand that is the induction variable or its step.
      if (ICmpInst *LCmp = L->getLatchCmpInst())
        Report(LCmp->getOperand(0) != IV && LCmp->getOperand(1) != IV, LCmp);
      return &LB->getFinalIVValue();
    }

  BasicBlock *Latch = L->getLoopLatch();
  ICmpInst *LatchCmp = L->getLatchCmpInst();
  if (Latch && LatchCmp && IV->getBasicBlockIndex(Latch) >= 0) {
    Value *Next = IV->getIncomingValueForBlock(Latch);
    Value *Op0 = LatchCmp->getOperand(0), *Op1 = LatchCmp->getOperand(1);
    if (Op0 == IV || Op0 == Next) {
      Report(Op0 == Next, LatchCmp);
      return Op1;
    }
    if (Op1 == IV || Op1 == Next) {
      Report(Op1 == Next, LatchCmp);
      return Op0;
    }
    return nullptr;
  }
  if (!Latch)
    return nullptr;

  // The latch has no comparison to read -- its branch is unconditional, the
  // test having been left in the body. A test the latch cannot be reached
  // without passing still bounds every iteration that goes around: an exiting
  // block that dominates the latch, branching out on `IV == End` or staying on
  // `IV != End`, with End the same at every iteration. Every such test must
  // agree on End, or there is no one place the variable stops. Tests that do
  // not dominate the latch are tail-merged arms, which
  // findIVLastValueFromExitTests reads with its own checks.
  SmallVector<BasicBlock *, 4> Exiting;
  L->getExitingBlocks(Exiting);
  Value *End = nullptr;
  ICmpInst *EndCmp = nullptr;
  for (BasicBlock *BB : Exiting) {
    auto *BI = dyn_cast<BranchInst>(BB->getTerminator());
    if (!BI || !BI->isConditional())
      continue;
    auto *ExitCmp = dyn_cast<ICmpInst>(BI->getCondition());
    if (!ExitCmp)
      continue;
    Value *Op0 = ExitCmp->getOperand(0), *Op1 = ExitCmp->getOperand(1);
    if (Op0 != IV && Op1 != IV)
      continue;
    Value *Other = Op0 == IV ? Op1 : Op0;
    bool ExitOnTrue = !L->contains(BI->getSuccessor(0));
    bool Stops = (ExitCmp->getPredicate() == ICmpInst::ICMP_EQ && ExitOnTrue) ||
                 (ExitCmp->getPredicate() == ICmpInst::ICMP_NE && !ExitOnTrue);
    if (!Stops || !L->isLoopInvariant(Other) || !DT.dominates(BB, Latch))
      continue;
    if (End && End != Other)
      return nullptr;
    End = Other;
    EndCmp = ExitCmp;
  }
  if (End)
    Report(false, EndCmp);
  return End;
}

/// The last value \p IV takes: its own recurrence evaluated at the
/// backedge-taken count.
///
/// This answers for any induction variable of \p L, whether or not the latch
/// comparison tests it, and for a pointer as for an integer -- the coefficient
/// of an affine recurrence comes back unchanged where the widths agree, and the
/// add that follows is ordinary SCEV pointer arithmetic.
///
/// What it returns is the last value taken, not the value the loop stops at.
/// The two differ by one step, and a caller that walks the result back by a
/// step the way it must walk back a latch-derived end value clamps one element
/// short.
///
/// Null where the backedge-taken count cannot be computed or expanded, where
/// \p IV is not an affine recurrence of this loop, or where the result cannot
/// be expanded.
static const SCEV *findIVLastValueSCEV(Loop *L, PHINode *IV,
                                       ScalarEvolution &SE, SCEVExpander &Exp) {
  const SCEV *BTC = SE.getBackedgeTakenCount(L);
  if (isa<SCEVCouldNotCompute>(BTC) || !Exp.isSafeToExpand(BTC))
    return nullptr;

  const auto *AR = dyn_cast<SCEVAddRecExpr>(SE.getSCEV(IV));
  if (!AR || AR->getLoop() != L || !AR->isAffine())
    return nullptr;

  const SCEV *Last = AR->evaluateAtIteration(
      SE.getTruncateOrZeroExtend(BTC, AR->getType()), SE);
  if (isa<SCEVCouldNotCompute>(Last) || !Exp.isSafeToExpand(Last))
    return nullptr;
  return Last;
}

/// The last value \p IV takes, read off the tests that guard the latch.
///
/// The two routes above each need the exit condition to sit somewhere
/// specific: on the latch's own branch, or in a shape SCEV can turn into a
/// backedge-taken count. A search loop whose level tests were tail-merged
/// into the blocks that feed the latch has neither -- the latch branch is
/// unconditional, and the exits taken when the search finds what it wanted
/// are decided by loaded data -- yet the tests still say where the level
/// stops. Every predecessor of the latch branches on a comparison of the
/// induction variable with a constant and leaves the loop on the arm that
/// answers it, so the backedge runs only while the variable is still clear
/// of that constant. Provided the variable arrives at the constant -- it
/// starts on the near side and its step lands on it, as a counter stepping
/// by one from below does -- the iteration that leaves is the one that
/// reached it, and the constant is the last value the variable takes.
///
/// That proviso is not checked here. A variable that starts past the
/// constant, or steps over it, never meets the test, and the clamp built from
/// what this returns holds it to a value it never takes.
///
/// The comparison must name the PHI itself and not the value it hands to the
/// next iteration, and the constant must be an integer, so what comes back
/// needs no hoisting and no expansion. Exits the body takes on its own, away
/// from the latch, do not disturb the claim, under the same proviso: they
/// leave with the variable wherever it stood, short of the constant.
static const SCEV *findIVLastValueFromExitTests(Loop *L, PHINode *IV,
                                                ScalarEvolution &SE) {
  BasicBlock *Latch = L->getLoopLatch();
  if (!Latch)
    return nullptr;

  const SCEV *Last = nullptr;
  for (BasicBlock *Pred : predecessors(Latch)) {
    // A predecessor outside the loop has not run the body's tests, and what
    // its branch reads says nothing about where the induction variable stops.
    if (!L->contains(Pred))
      return nullptr;
    auto *BI = dyn_cast<BranchInst>(Pred->getTerminator());
    if (!BI || BI->isUnconditional())
      return nullptr;

    // The arm that stays with the latch, and the one that leaves. A branch
    // whose other arm also stays inside says nothing about the stop.
    unsigned LatchArm = BI->getSuccessor(0) == Latch ? 0 : 1;
    if (L->contains(BI->getSuccessor(1 - LatchArm)))
      return nullptr;

    // `eq` with the latch on the false arm, or `ne` with it on the true arm:
    // either way the backedge is taken only while the variable is still
    // clear of the constant. Any other predicate, or the arms the other way
    // round, continues on an answer this cannot read a stop out of.
    auto *Cmp = dyn_cast<ICmpInst>(BI->getCondition());
    if (!Cmp)
      return nullptr;
    bool LatchOnTrue = LatchArm == 0;
    if (Cmp->getPredicate() == ICmpInst::ICMP_EQ) {
      if (LatchOnTrue)
        return nullptr;
    } else if (Cmp->getPredicate() == ICmpInst::ICMP_NE) {
      if (!LatchOnTrue)
        return nullptr;
    } else {
      return nullptr;
    }

    // The comparison must be of the induction variable itself. A test of the
    // stepped value answers for a value the header never ran with, and a
    // bound for anything but the variable the slice is built on is not this
    // variable's bound at all.
    Value *Other = nullptr;
    if (Cmp->getOperand(0) == IV)
      Other = Cmp->getOperand(1);
    else if (Cmp->getOperand(1) == IV)
      Other = Cmp->getOperand(0);
    if (!Other)
      return nullptr;

    auto *K = dyn_cast<ConstantInt>(Other);
    if (!K)
      return nullptr;
    // Every path into the latch must clear the same constant, or there is no
    // single place the variable stops.
    const SCEV *KS = SE.getSCEV(K);
    if (Last && Last != KS)
      return nullptr;
    Last = KS;
  }
  if (!Last)
    return nullptr;
  LLVM_DEBUG(dbgs() << "  [IVBound] Last value from latch-guard tests: "
                    << *Last << "\n");
  return Last;
}

/// Which route, if any, yields a bound for \p IV -- the value its advanced copy
/// is clamped against before the cloned slice dereferences it.
enum class IVBoundRoute {
  Latch, ///< The loop's own end value, in \p EndVal. Where \p IV stops.
  BTC,   ///< \p IV's recurrence at the backedge-taken count, in \p LastVal,
         ///< or where no count can be computed, the constant the latch's
         ///< guard tests keep \p IV clear of. Either way the last value \p IV
         ///< takes, which is one step nearer than where it stops.
  None,  ///< Neither. A cloned index load cannot be bounded and must not run.
};

/// Decide how \p IV can be bounded, without emitting anything.
///
/// Placement and codegen both ask, and must get the same answer: a candidate
/// accepted by one and refused by the other is work done for nothing. \p Exp is
/// borrowed for its isSafeToExpand queries only; nothing is expanded here.
///
/// The latch route is preferred where it is available. It is often a value
/// already standing in the preheader, needing no expansion at all, and it is
/// what every loop whose exit condition names its own induction variable takes.
///
/// That preference is a cost choice and not a precision one: the latch route
/// answers with where the variable stops, one past the last value it takes, so
/// its callers walk it back a step and may end up a step short of what the
/// recurrence would have said exactly. For a prefetch that costs at worst one
/// element of reach. For a caller whose clamped value is handed back into the
/// loop as data -- generateIndirectPrefetchCodeWithRingBuffer, where the
/// clamped read becomes an index a later iteration really uses -- a bound short
/// by one step is wrong data rather than a missed prefetch. Such a caller must
/// ask findIVLastValueSCEV directly and must not be routed through here.
static IVBoundRoute classifyIVBound(Loop *L, PHINode *IV, ScalarEvolution &SE,
                                    const DominatorTree &DT, SCEVExpander &Exp,
                                    Value *&EndVal, const SCEV *&LastVal,
                                    bool *TestsSteppedValue = nullptr,
                                    ICmpInst **Cmp = nullptr) {
  EndVal = nullptr;
  LastVal = nullptr;

  if ((EndVal = findIVEndValue(L, IV, SE, DT, TestsSteppedValue, Cmp)))
    return IVBoundRoute::Latch;

  if ((LastVal = findIVLastValueSCEV(L, IV, SE, Exp)))
    return IVBoundRoute::BTC;
  // Last, the tests that guard the latch. Only after both routes above have
  // failed, so nothing changes for the loops they answer for; it is the
  // last-resort witness for a loop whose exit condition they cannot reach.
  if ((LastVal = findIVLastValueFromExitTests(L, IV, SE)))
    return IVBoundRoute::BTC;

  return IVBoundRoute::None;
}

// Every clamped-IV computation reads the loop's final IV value from a point
// that the preheader dominates, so the value has to be available there. After
// unrolling it is often computed inside the body instead; hoist it when
// possible, and report failure otherwise so callers can drop the clamp or the
// whole candidate rather than emit IR that fails the verifier.
bool UniversalDataPrefetch::canUseLoopEndValue(Loop *L, Value *EndVal) {
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Preheader)
    return false;
  auto *EndInst = dyn_cast<Instruction>(EndVal);
  if (!EndInst || DT->dominates(EndInst, Preheader->getTerminator()))
    return true;
  bool Changed = false;
  return L->makeLoopInvariant(EndInst, Changed);
}

// The end value read from the latch's comparison need not be available where
// the clamp is built. It is often computed in the body -- a loop bounded by a
// container's size recomputes that size every iteration, because a call in the
// body might have reallocated -- and hoisting it then fails. What is available
// at the header is the same expression one iteration back: every value the body
// feeds across the back edge is held by a header PHI, so substituting each such
// value with its PHI rebuilds the expression there. For a bound that does not
// change that is the same number; for one that does it is the bound as of this
// iteration, which is what the loop's own accesses are checked against and so
// the right thing to clamp a read of the same array to.
//
// A null Builder means answer whether the rebuild is possible without doing it,
// so the placement decision can use the same rules the code generator will.
Value *UniversalDataPrefetch::rebuildAtHeader(Loop *L, Value *V,
                                              IRBuilder<> *Builder,
                                              Instruction *InsertPt,
                                              unsigned Depth) {
  auto *I = dyn_cast<Instruction>(V);
  if (!I || DT->dominates(I, InsertPt))
    return V;
  if (Depth > 8 || !L->contains(I))
    return nullptr;

  // A value the body computes and hands to the next iteration is already
  // present at the header under the name of the PHI that receives it.
  BasicBlock *Latch = L->getLoopLatch();
  if (Latch)
    for (PHINode &PN : L->getHeader()->phis())
      if (PN.getIncomingValueForBlock(Latch) == V)
        return &PN;

  // Rebuilding means executing the instruction one iteration early, on the
  // header's path rather than its own. Only instructions that are safe wherever
  // they run may move like that, and re-reading memory is not safe: the value
  // the body loaded is not necessarily what the same address holds now.
  if (I->mayReadOrWriteMemory() || !isSafeToSpeculativelyExecute(I) ||
      isa<PHINode>(I))
    return nullptr;

  SmallVector<Value *, 4> Ops;
  for (Value *Op : I->operands()) {
    Value *R = rebuildAtHeader(L, Op, Builder, InsertPt, Depth + 1);
    if (!R)
      return nullptr;
    Ops.push_back(R);
  }
  if (!Builder)
    return I; // Dry run: a non-null answer only means "possible".

  Instruction *Clone = I->clone();
  Clone->setName(I->getName() + ".hdr");
  // The clone stands one iteration earlier than the original, so any fact the
  // original's flags assert about its own operands need not hold for these.
  Clone->setDebugLoc(DebugLoc());
  Clone->dropUBImplyingAttrsAndMetadata();
  Clone->dropPoisonGeneratingFlags();
  for (unsigned Idx = 0; Idx < Ops.size(); ++Idx)
    Clone->setOperand(Idx, Ops[Idx]);
  Builder->Insert(Clone);
  return Clone;
}

// A loop that misses on most of the little work it does is bounded by memory
// throughput, not by the latency of any one load: the out-of-order window
// already holds enough independent misses to saturate the core's outstanding
// request resources, so a prefetch cannot start the transfer any earlier than
// the hardware already does and only competes for the same resources.
//
// Measured on a b[c[i]] loop with ~8 instructions per iteration: prefetching
// removed 91% of the cache misses and still ran 1.27x slower, because it cost
// 156% more instructions. Adding 24 FP ops per iteration to the same loop --
// dropping the density without changing the access pattern -- turned it into a
// 3.03x speedup.
//
// Density is measured per instruction rather than per iteration so that it is
// invariant under unrolling and vectorization, which scale both counts.
bool UniversalDataPrefetch::isMissThroughputSaturated(Loop *L) {
  if (PrefetchMaxMissDensity <= 0.0f)
    return false;

  SmallPtrSet<const Value *, 16> EphValues;
  CodeMetrics Metrics;
  SmallVector<Value *, 8> MissedLines;
  for (BasicBlock *BB : L->blocks()) {
    // Sub-loop blocks execute on their own trip count, so they belong to the
    // density of that loop, not this one.
    if (LI->getLoopFor(BB) != L)
      continue;
    Metrics.analyzeBasicBlock(BB, *TTI, EphValues);
    for (Instruction &I : *BB) {
      auto *Load = dyn_cast<LoadInst>(&I);
      if (!Load)
        continue;
      const LoadProfileEntry *LPE = getLoadProfile(Load);
      if (!LPE || !isDelinquentLoad(*LPE))
        continue;
      // What saturates the memory system is lines requested, and two delinquent
      // loads on one line request one between them. Counting them separately
      // inflates the density of exactly the loops -- several fields of one
      // record -- where the second miss is not a miss at all.
      Value *Addr = Load->getPointerOperand();
      if (none_of(MissedLines,
                  [&](Value *Seen) { return sharesCacheLine(Addr, Seen); }))
        MissedLines.push_back(Addr);
    }
  }

  unsigned Misses = MissedLines.size();
  if (!Misses || !Metrics.NumInsts.isValid())
    return false;
  unsigned Insns = *Metrics.NumInsts.getValue();
  if (!Insns)
    return false;

  float Density = (float)Misses / (float)Insns;
  LLVM_DEBUG(dbgs() << "  [MissDensity] Loop " << L->getHeader()->getName()
                    << ": " << Misses << " delinquent loads / " << Insns
                    << " insns = " << Density << " (max "
                    << PrefetchMaxMissDensity << ")\n");
  if (Density <= PrefetchMaxMissDensity)
    return false;

  LLVM_DEBUG(dbgs() << "  [MissDensity] Skipping loop: memory-throughput "
                       "saturated\n");
  PREFETCH_SKIP(NumSkippedMissDensity);
  return true;
}

/// What a call runs beyond the call instruction itself: the body of the callee,
/// when it is one this module can see. A call is one instruction to look at and
/// a whole function to execute, and the two figures it enters -- how long an
/// iteration takes, and what cloning the call into the loop costs -- are both
/// about what executes. Left uncharged, a loop whose work is inside a callee
/// looks cheap enough to ask for a distance of hundreds of iterations.
///
/// A callee that calls further is charged only its own body. Following the
/// whole call graph would price a leaf call and a program alike, and what is
/// wanted is a figure that is roughly right rather than one that is exact.
static unsigned calleeBodyCost(const CallBase *CB) {
  const Function *Callee = CB->getCalledFunction();
  if (!Callee || Callee->isDeclaration())
    return 0;
  unsigned Insts = 0;
  for (const BasicBlock &BB : *Callee)
    for (const Instruction &I : BB)
      if (!I.isDebugOrPseudoInst())
        ++Insts;
  // The call and the return are already the call instruction's own cost.
  return Insts > 2 ? Insts - 2 : 0;
}

/// Whether the target can be asked what the instruction costs.
///
/// Some cost questions legalize the types they touch into machine value types,
/// and an aggregate has none: MVT::getVT ends in llvm_unreachable for a struct
/// or an array rather than failing the question. Of the instructions whose cost
/// legalizes a type, IR lets only a load, a store, a select and an intrinsic
/// call touch a first-class aggregate -- arithmetic, comparisons, casts and
/// vector operations are not defined on one -- so those four are the ones
/// asked about.
///
/// Everything else is costed as it stands. An ordinary call is priced from its
/// argument count and a branch by getCFInstrCost, neither legalizing a type, so
/// a call returning a struct keeps both its own cost and its callee's body, and
/// a branch -- whose successors are operands of label type -- keeps its one.
/// Each intrinsic touching an aggregate is refused rather than proved safe: a
/// single instruction with no body behind it, which one more or less does not
/// move the distance.
static bool isCostableInstruction(const Instruction &I) {
  if (!isa<LoadInst, StoreInst, SelectInst, IntrinsicInst>(I))
    return true;
  auto IsAggregate = [](const Value *V) {
    return V->getType()->isAggregateType();
  };
  return !IsAggregate(&I) && none_of(I.operands(), IsAggregate);
}

unsigned UniversalDataPrefetch::estimateIterationTime(Loop *L) {
  // What one iteration of L costs to issue, which the distance formula divides
  // the latency by: distance = K * latency / iteration_time, with K
  // (PrefetchDistanceFactor) standing in for IPC.
  //
  // The cost is asked of the target per instruction rather than counted,
  // because instructions of different classes do not issue at the same rate: a
  // double-precision multiply and an integer add are one instruction each and
  // take different amounts of time, while an address computation folded into a
  // load's addressing mode takes none at all. Which classes are how fast is a
  // property of the target, so it is the target that is asked, in the one cost
  // kind that answers the question of throughput.
  //
  // Two further things separate this from the static contents of L->blocks(). A
  // block behind a cold branch does not run every iteration, and a block in a
  // nested loop runs once per *inner* iteration rather than once per iteration
  // of L -- L->blocks() includes the nested blocks and counting them flat
  // understates an outer loop by the inner trip count, which then asks for a
  // prefetch far further ahead than the loop can use. Both are the same
  // quantity: the block's execution frequency relative to the header's.
  const uint64_t HeaderFreq = BFI->getBlockFreq(L->getHeader()).getFrequency();

  double Weighted = 0.0;
  for (BasicBlock *BB : L->blocks()) {
    InstructionCost BlockCost = 0;
    for (Instruction &I : *BB) {
      if (I.isDebugOrPseudoInst())
        continue;
      // An aggregate the target cannot be asked about is left out of the
      // estimate: it costs something, but the something cannot be had without
      // asking. Only a load, store, select or intrinsic is ever left out, and
      // one instruction more or less does not move the distance.
      if (!isCostableInstruction(I))
        continue;
      BlockCost += TTI->getInstructionCost(&I, TTI::TCK_RecipThroughput);
      if (auto *CB = dyn_cast<CallBase>(&I))
        BlockCost += calleeBodyCost(CB);
    }
    if (!BlockCost.isValid())
      return 0;

    // A zero header frequency means the loop is unreachable and every ratio
    // would be 0/0; fall back to counting each block once.
    double Weight = HeaderFreq ? (double)BFI->getBlockFreq(BB).getFrequency() /
                                     (double)HeaderFreq
                               : 1.0;
    Weighted += Weight * (double)*BlockCost.getValue();
  }

  unsigned LoopSize = Weighted >= 1.0 ? (unsigned)Weighted : 1;

  LLVM_DEBUG(dbgs() << "    Loop " << L->getHeader()->getName()
                    << ": loop_size=" << LoopSize << " (from "
                    << L->getNumBlocks() << " blocks, header freq "
                    << HeaderFreq << ")\n");

  return LoopSize;
}

/// Whether \p S is built on a recurrence of \p L, i.e. whether it names an
/// address the loop moves across iterations. The recurrence can sit under a
/// cast or an arithmetic wrapper -- narrowing an index to i32 and scaling it
/// back up is routine -- so the whole expression is searched rather than just
/// its root.
static bool dependsOnLoopRecurrence(const SCEV *S, const Loop *L) {
  SmallVector<const SCEV *, 8> Worklist;
  Worklist.push_back(S);
  while (!Worklist.empty()) {
    const SCEV *Cur = Worklist.pop_back_val();
    if (const auto *AR = dyn_cast<SCEVAddRecExpr>(Cur))
      if (AR->getLoop() == L)
        return true;
    if (const auto *NA = dyn_cast<SCEVNAryExpr>(Cur))
      append_range(Worklist, NA->operands());
    if (const auto *Cast = dyn_cast<SCEVCastExpr>(Cur))
      Worklist.push_back(Cast->getOperand(0));
  }
  return false;
}

/// How much wider than its own mean the latency of an access answered by
/// \p Level spreads.
///
/// A hit in the last-level cache comes back from a fixed pipeline within a few
/// cycles of its mean every time; an access that reaches memory queues behind a
/// controller whose depth follows whatever else the machine is doing, and one
/// that leaves the socket adds a fabric to that. Above the last level there is
/// nothing to speak of, and an unattributed access says nothing either way.
static float spreadFactorFor(uint8_t Level) {
  switch (Level) {
  case LoadProfileEntry::DS_L3:
    return 1.15f;
  case LoadProfileEntry::DS_DRAM:
    return 1.3f;
  case LoadProfileEntry::DS_REMOTE:
    return 1.5f;
  default:
    return 1.0f;
  }
}

/// The part of a load's accesses that wait on something slower than a nearby
/// cache, and how far the latency of those spreads past their own mean.
struct SlowTail {
  float Share = 0.0f;
  float Spread = 1.0f;
};

static SlowTail slowTailOf(const LoadProfileEntry &P) {
  SlowTail Out;
  Out.Share = effectiveSlowShare(P);
  float Attributed = 0.0f, Weighted = 0.0f;
  if (PrefetchIncludeL2) {
    for (uint8_t Level :
         {LoadProfileEntry::DS_L2, LoadProfileEntry::DS_L3,
          LoadProfileEntry::DS_DRAM, LoadProfileEntry::DS_REMOTE}) {
      float Share = P.sourceShare(Level);
      Attributed += Share;
      Weighted += Share * spreadFactorFor(Level);
    }
  } else {
    for (uint8_t Level : {LoadProfileEntry::DS_L3, LoadProfileEntry::DS_DRAM,
                          LoadProfileEntry::DS_REMOTE}) {
      float Share = P.sourceShare(Level);
      Attributed += Share;
      Weighted += Share * spreadFactorFor(Level);
    }
  }
  // The spread is an average over the levels the profile names, so it is taken
  // over the share those levels account for rather than over the whole tail:
  // samples counted slow only because they walked the page tables name no level
  // at all, and what they waited on was memory.
  Out.Spread = Attributed > 0.0f ? Weighted / Attributed
                                 : spreadFactorFor(LoadProfileEntry::DS_DRAM);
  return Out;
}

/// How far ahead a fetch has to start for its result to be there when needed,
/// in iterations. At least one, since a prefetch issued in the same iteration
/// as its use hides nothing.
///
/// The wait a prefetch is there to hide belongs to the accesses that were not
/// answered nearby, so the distance is measured against theirs and not against
/// the profile's average, which is taken over the hits as well. For a load
/// answered from memory every time the two are the same figure. For one
/// answered out of L1 nine times in ten they are not: the average sits near the
/// L1 figure, and a fetch placed at it arrives long after the tenth access --
/// the only one that needed it -- has already stalled.
///
/// The slow accesses are not all alike either, and how far into them to reach
/// is what the distribution over the levels says: far enough for
/// PrefetchLatencyCoverage of all the accesses. Where the slow ones are rarer
/// than the coverage allows to be missed, their own figure stands. Past that
/// the target moves toward the longest latency the profile saw, and the factor
/// toward the spread those slow levels carry, both in proportion to how much of
/// the tail has to be taken in.
static unsigned latencyInIterations(const LoadProfileEntry &P,
                                    unsigned IterTime) {
  assert(IterTime && "caller rejects a loop with no estimated cost");
  SlowTail Tail = slowTailOf(P);
  float Slack =
      1.0f - std::clamp(PrefetchLatencyCoverage.getValue(), 0.0f, 1.0f);
  float Reach = Slack < 1.0f ? std::clamp((Tail.Share - Slack) / (1.0f - Slack),
                                          0.0f, 1.0f)
                             : 0.0f;

  // One sample set the maximum, so it is an upper bound on the tail rather than
  // a description of it; reaching it only as the tail grows to the whole
  // distribution keeps a lone outlier from setting the distance for a load that
  // is rarely slow.
  float Base = effectiveSlowLatency(P, L1LatencyCycles);
  float Longest = std::max<float>(P.MaxLatency, Base);
  float Latency = Base + Reach * (Longest - Base);
  float K = PrefetchDistanceFactor * (1.0f + Reach * (Tail.Spread - 1.0f));

  unsigned D = (unsigned)std::ceil(K * Latency / IterTime);
  return std::max(D, 1u);
}

bool UniversalDataPrefetch::isOnColdPath(const Instruction *I, Loop *L) {
  if (PrefetchMinPathFrequency <= 0.0f)
    return false;

  // A branch probability the static heuristics invented is a guess at the shape
  // of the source, not a measurement of this loop, and dropping a candidate on
  // it would lose loads that are hot in every run.
  if (!L->getHeader()->getParent()->hasProfileData())
    return false;

  uint64_t HeaderFreq = BFI->getBlockFreq(L->getHeader()).getFrequency();
  if (!HeaderFreq)
    return false;

  // The header runs once per iteration and so does the prefetch; the load runs
  // once per iteration that reaches its block. Their ratio is how many
  // prefetches the body issues per miss it hides.
  double Fraction =
      (double)BFI->getBlockFreq(I->getParent()).getFrequency() / HeaderFreq;
  if (Fraction >= PrefetchMinPathFrequency)
    return false;

  LLVM_DEBUG(dbgs() << "  [ColdPath] " << *I << " runs on " << Fraction
                    << " of the iterations of " << L->getHeader()->getName()
                    << ", skipping\n");
  PREFETCH_SKIP(NumSkippedColdPath);
  return true;
}

bool UniversalDataPrefetch::isColdSite(const Instruction *I) {
  if (!PrefetchHotSitePercentile || !PSI || !PSI->hasProfileSummary())
    return false;

  // The sample loader leaves a function it has no samples for without an
  // entry count, so no count here means the training run never saw it.
  std::optional<uint64_t> Count = BFI->getBlockProfileCount(I->getParent());
  if (Count && PSI->isHotCountNthPercentile(PrefetchHotSitePercentile, *Count))
    return false;

  LLVM_DEBUG(dbgs() << "  [ColdSite] " << *I
                    << " count=" << (Count ? std::to_string(*Count) : "none")
                    << ", skipping\n");
  PREFETCH_SKIP(NumSkippedColdSite);
  ++NumColdSites;
  return true;
}

/// How many times the loop runs per entry, read off the sample counts the
/// profile already put on the loads.
///
/// SPE samples memory accesses at a fixed rate, so a load's sample count is
/// proportional to how often that load ran. A load in the loop body ran once
/// per iteration and a load ahead of the loop once per entry, so their counts
/// stand in the ratio of the average trip count. Nothing else is needed --
/// no branch weights, no entry counts, and so nothing that would move an
/// inlining or layout decision the measurement is trying to hold still.
///
/// The load standing for the entry count has to dominate the preheader. One
/// elsewhere in the function ran some number of times bearing no fixed
/// relation to how often this loop was entered, and taking it for the entry
/// count would scale the answer by whatever that relation happened to be --
/// which is how a debug location that drifted onto the closing brace of
/// cModule::findGateDesc comes to carry five times the samples of the line
/// the loop is actually entered through.
///
/// Both sides take the largest count available rather than the first: a load
/// under a condition ran less often than the block it sits in, so the most
/// sampled load in a region is the one that best stands for the whole region.
///
/// Zero where either side has nothing, which is the absence of a measurement
/// and not a measurement of one iteration.
unsigned UniversalDataPrefetch::profileTripCount(Loop *L) {
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Preheader)
    return 0;

  uint64_t PerIteration = 0;
  for (BasicBlock *BB : L->blocks())
    for (Instruction &I : *BB)
      if (auto E = getLoadProfileMetadata(I))
        PerIteration = std::max(PerIteration, E->Count);
  if (!PerIteration)
    return 0;

  // The enclosing loop, where there is one, is the scope the trip count is
  // measured against: an inner loop runs its trip count times for each pass
  // of the outer, which is what "per entry" means for it.
  //
  // A load the preheader is reached through is the one that stands for the
  // entry count exactly, so those are preferred. But requiring it made this
  // never fire on real code: in omnetpp's cModule::findGateDesc, the only
  // load ahead of the search loops reads gatename[len-2] under a len>2 guard
  // and so dominates nothing, and that function is the whole of why this was
  // written. So a load merely in the same scope is taken when no dominating
  // one is available. It ran some number of times not fixed to the entry
  // count, which biases the estimate; the bias is toward a smaller trip count
  // and so toward refusing, which is the safe direction for a switch whose
  // purpose is to stop fetching ahead in loops that have no ahead.
  Loop *Parent = L->getParentLoop();
  uint64_t PerEntry = 0, PerEntryAnywhere = 0;
  for (BasicBlock &BB : F) {
    if (L->contains(&BB))
      continue;
    if (Parent ? !Parent->contains(&BB) : LI->getLoopFor(&BB) != nullptr)
      continue;
    bool Dominates = DT->dominates(&BB, Preheader);
    for (Instruction &I : BB)
      if (auto E = getLoadProfileMetadata(I)) {
        PerEntryAnywhere = std::max(PerEntryAnywhere, E->Count);
        if (Dominates)
          PerEntry = std::max(PerEntry, E->Count);
      }
  }
  if (!PerEntry)
    PerEntry = PerEntryAnywhere;
  LLVM_DEBUG(
      dbgs() << "  [profileTripCount] " << PerIteration << "/" << PerEntry
             << (PerEntry == PerEntryAnywhere ? " (no dominating load)" : "")
             << "\n");
  if (!PerEntry)
    return 0;

  // A loop that is entered at all runs its body once, so the ratio rounds up
  // to one rather than down to nothing.
  return (unsigned)std::max<uint64_t>(1, PerIteration / PerEntry);
}

/// SCEV's constant trip count, where there is one that says something about the
/// loop rather than about the width of its counter.
///
/// getSmallConstantMaxTripCount answers with an upper bound, and for a loop
/// counting an int up to a value it was handed the only bound to be had comes
/// from the range of that int: 2147483647. It arrives as a number like any
/// other, and everything downstream reads a number as a measurement -- so the
/// loop is taken for one that runs two billion times, no distance is ever too
/// far for it, and the profile is not asked because the question looks
/// answered. Which of the two happens turns on nothing but the width of the
/// counter: at 32 bits the bound fits in an unsigned and is returned, at 64 it
/// does not and zero comes back instead. That is not a distinction between
/// loops.
///
/// So: the exact count wherever SCEV has one, and a maximum only while it stays
/// small enough to be a statement about this loop.
static unsigned constantTripCount(ScalarEvolution &SE, Loop *L) {
  if (unsigned Exact = SE.getSmallConstantTripCount(L))
    return Exact;
  unsigned Max = SE.getSmallConstantMaxTripCount(L);
  return Max <= PrefetchMaxCredibleTripCount ? Max : 0;
}

unsigned UniversalDataPrefetch::estimateTripCount(Loop *L) {
  unsigned Known = constantTripCount(*SE, L);

  // SCEV answers only for a loop counting to a constant, which leaves out the
  // loop counting to a value it was handed -- most of them. The branch profile
  // has the number for those: the header runs once per iteration and the
  // preheader once per entry, so their frequencies stand in the ratio of the
  // average trip count. A ratio derived from static heuristics instead is a
  // fixed guess at how often a back edge is taken, the same for every loop, so
  // it is only consulted where the function carries a real profile.
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Preheader || !L->getHeader()->getParent()->hasProfileData()) {
    // Branch frequencies need a profile the build may not have -- this one is
    // read for the prefetcher alone and sets no branch weights -- and then
    // SCEV is the whole of what is known unless the load samples can say.
    // constantTripCount has already discarded a bound that only describes the
    // width of the counter, so an absent Known here means the loop really is
    // unbounded as far as anything static can tell -- which is the case the
    // samples are for.
    if (!Known && PrefetchProfileTripCount)
      if (unsigned FromProfile = profileTripCount(L)) {
        LLVM_DEBUG(dbgs() << "  Trip count " << FromProfile
                          << " from the profile's load samples\n");
        return FromProfile;
      }
    return Known;
  }

  uint64_t Entries = BFI->getBlockFreq(Preheader).getFrequency();
  uint64_t Iterations = BFI->getBlockFreq(L->getHeader()).getFrequency();
  if (!Entries || Iterations < Entries)
    return Known;

  unsigned Average =
      (unsigned)std::min<uint64_t>(Iterations / Entries, UINT_MAX);
  // Where both are available the loop cannot run past the maximum, and on
  // average does not reach it. But SCEV's constant max can be wrong after
  // aggressive transformations -- ThinLTO inlining can reshape a loop so
  // that SCEV sees a single iteration where the profile shows thousands --
  // so where the average exceeds the supposed maximum the profile is the
  // more trustworthy witness: a prefetch placed for a loop that truly runs
  // once is harmless, while dropping one for a loop that runs thousands is
  // not.
  if (!Known)
    return Average;
  if (Average > Known)
    return Average;
  return Known;
}

/// Whether a distance the profile asked for, and the cap cut back, is one this
/// loop can be believed to supply.
///
/// Reaching the cap means more lead time was asked for than the point where the
/// line fetched is expected to have been evicted again before it is read --
/// PrefetchMaxIterationsAhead is that point, and the cap keeps the prefetch
/// rather than dropping it because in a long loop some lead is better than
/// none. Where nothing says how far the loop runs, that argument is gone and
/// two unknowns are left holding the distance up: a latency that asked for more
/// than any distance can cover, which for these profiles is usually the single
/// worst sample slowLatency() clamps to when the slow share is a few percent,
/// and a trip count that may be two. The cost is not in doubt -- a slice with a
/// load in it has its address clamped to the loop bound for safety, and in a
/// loop shorter than the distance that clamp holds it at the bound, so every
/// iteration re-reads and re-fetches the same last element. omnetpp's gate-name
/// search is three such loops.
bool UniversalDataPrefetch::distanceWithinReach(Loop *L, unsigned Raw) {
  if (!PrefetchCappedDistanceNeedsTripCount ||
      Raw <= PrefetchMaxIterationsAhead)
    return true;
  if (estimateTripCount(L))
    return true;
  LLVM_DEBUG(dbgs() << "  Distance " << Raw << " is past the cap of "
                    << PrefetchMaxIterationsAhead
                    << " and nothing bounds the trip count, skipping\n");
  PREFETCH_SKIP(NumSkippedDistance);
  return false;
}

bool UniversalDataPrefetch::fitDistanceToTripCount(Loop *L,
                                                   unsigned &Distance) {
  unsigned TripCount = estimateTripCount(L);
  if (!TripCount || TripCount > Distance)
    return true;

  // Prefetching D iterations ahead leaves the first D uncovered, so a D at or
  // above the trip count hides nothing. That is an argument for a smaller D,
  // not for leaving the loop alone: the iterations covered (T - D) fall as the
  // latency hidden on each of them (D iterations' worth) rises, and the
  // product of the two peaks at D = T/2. A short loop gets partial hiding on
  // half its iterations instead of nothing at all.
  unsigned Reduced = TripCount / 2;
  if (Reduced < PrefetchMinShortLoopDistance) {
    LLVM_DEBUG(dbgs() << "  Trip count " << TripCount << " leaves only "
                      << Reduced << " iterations of lead time, skipping\n");
    PREFETCH_SKIP(NumSkippedDistance);
    return false;
  }

  LLVM_DEBUG(dbgs() << "  Trip count " << TripCount << " < distance+1 "
                    << (Distance + 1) << ", reducing distance to " << Reduced
                    << "\n");
  Distance = Reduced;
  return true;
}

/// Whether a walk of this stride is one the hardware prefetcher can be expected
/// to follow, in which case a software prefetch is a wasted instruction.
///
/// The target's own figure is set for its prefetch pass and sits well above a
/// cache line on some cores, but an access already known from the profile to
/// miss is past what a stride predictor picks up for free once it is a line or
/// more apart, so the threshold used here is the lower of the two.
bool UniversalDataPrefetch::strideCoveredByHardware(int64_t StrideBytes) const {
  unsigned Min = TTI->getMinPrefetchStride(0, 0, 0, false);
  unsigned LineSize = TTI->getCacheLineSize();
  if (LineSize > 0 && LineSize < Min)
    Min = LineSize;
  if (Min <= 1)
    return false;

  uint64_t Abs = (uint64_t)std::abs(StrideBytes);
  if (Abs >= Min)
    return false;

  LLVM_DEBUG(dbgs() << "  Stride " << Abs << " < min " << Min
                    << ", the hardware follows it, skipping\n");
  return true;
}

/// Whether \p Target is anywhere in what computes \p Root. Asked of an address
/// base and an induction variable, so the walk is over a short slice of
/// arithmetic; the visited set bounds it against a diamond and the depth limit
/// against an address expression that is not the small thing this is for.
static bool valueReachesFrom(Value *Root, Value *Target) {
  SmallPtrSet<Value *, 16> Seen;
  SmallVector<Value *, 16> Work{Root};
  unsigned Budget = 256;
  while (!Work.empty() && Budget--) {
    Value *V = Work.pop_back_val();
    if (V == Target)
      return true;
    if (!Seen.insert(V).second)
      continue;
    if (auto *I = dyn_cast<Instruction>(V))
      append_range(Work, I->operands());
  }
  // Out of budget is "cannot say", and every caller wants that read as "yes,
  // it might" -- the answer that refuses to use the number rather than one
  // that trusts a walk that did not finish.
  return !Work.empty();
}

/// How far, in bytes, the address a cloned slice prefetches lies from the
/// address this iteration reads -- where that is a fixed number at all.
///
/// The clone runs the slice with the induction variable advanced by \p Distance
/// iterations, so the two addresses differ by whatever \p Distance iterations
/// of the address's own recurrence come to. That recurrence exists only when
/// the induction variable reaches the target pointer through affine arithmetic
/// alone. For a genuine b[a[i]] the prefetched address is whatever a[i+n] turns
/// out to hold, which is not a quantity this pass can have, and the answer is
/// None.
///
/// SCEV cannot be asked for it directly: the shape this is for is one it
/// refuses to make an AddRec of, because the base is read out of memory inside
/// the loop and so is not loop-invariant. Subtracting the base back out is what
/// leaves the offset, and the offset is affine. That subtraction is only
/// meaningful if the clone computes the same base as the loop does, which is
/// why a base the induction variable reaches disqualifies the whole question:
/// there the terms would cancel on paper while differing in fact.
std::optional<uint64_t>
UniversalDataPrefetch::indirectByteDistance(const PrefetchCandidate &C,
                                            const IndirectAccessInfo &Info,
                                            unsigned Distance) {
  auto *GEP = dyn_cast<GetElementPtrInst>(C.Load->getPointerOperand());
  if (!GEP)
    return std::nullopt;

  Value *Base = GEP->getPointerOperand();
  if (!Info.IV || valueReachesFrom(Base, Info.IV))
    return std::nullopt;

  const SCEV *Offset = SE->getMinusSCEV(SE->getSCEV(GEP), SE->getSCEV(Base));
  const auto *AddRec = dyn_cast<SCEVAddRecExpr>(Offset);
  if (!AddRec || AddRec->getLoop() != C.L || !AddRec->isAffine())
    return std::nullopt;

  const auto *Step = dyn_cast<SCEVConstant>(AddRec->getStepRecurrence(*SE));
  if (!Step)
    return std::nullopt;

  return (uint64_t)std::abs(Step->getAPInt().getSExtValue()) * Distance;
}

/// A loop too short to be prefetched from the inside can still be prefetched,
/// from the loop enclosing it.
///
/// Issuing a prefetch D iterations ahead needs D iterations to exist. A loop of
/// eight cannot hide four hundred cycles however the distance is chosen, and
/// halving the distance to fit -- which is all a short loop with nothing around
/// it is left with -- hides a fraction of it on half the iterations.
///
/// What such a loop reads is a span of a fixed size, though, and where that
/// span will be some number of *outer* iterations from now is an ordinary
/// affine question in the enclosing loop's terms. So the prefetch leaves the
/// inner loop: it is issued once per outer iteration, from the inner loop's
/// preheader, and covers the whole span at the outer loop's own distance.
bool UniversalDataPrefetch::promoteToEnclosingLoop(const PrefetchCandidate &C,
                                                   const SCEVAddRecExpr *AddRec,
                                                   PlacementDecision &P) {
  Loop *Outer = C.L->getParentLoop();
  if (!Outer || !C.L->getLoopPreheader())
    return false;

  // How wide the span is has to be known, or there is no telling how many
  // prefetches it takes to cover it.
  unsigned TripCount = estimateTripCount(C.L);
  if (!TripCount)
    return false;

  const auto *InnerStep =
      dyn_cast<SCEVConstant>(AddRec->getStepRecurrence(*SE));
  if (!InnerStep || InnerStep->getAPInt() == 0)
    return false;

  // Where the span starts has to move with the outer loop; that is what makes
  // it reachable ahead of time from there.
  const auto *SpanStart = dyn_cast<SCEVAddRecExpr>(AddRec->getStart());
  if (!SpanStart || SpanStart->getLoop() != Outer || !SpanStart->isAffine()) {
    LLVM_DEBUG(dbgs() << "  [Promote] the span does not move with "
                      << Outer->getHeader()->getName() << "\n");
    return false;
  }

  // What the hardware would have to follow is the step from one span to the
  // next: the steps within a span are contiguous and short, and there are not
  // enough of them for a predictor to lock on before the span ends.
  const SCEV *OuterStep = SpanStart->getStepRecurrence(*SE);
  if (const auto *OuterConst = dyn_cast<SCEVConstant>(OuterStep))
    if (strideCoveredByHardware(OuterConst->getAPInt().getSExtValue()))
      return false;

  unsigned OuterIterTime = estimateIterationTime(Outer);
  if (!OuterIterTime)
    return false;
  unsigned Distance = latencyInIterations(C.Profile, OuterIterTime);
  if (!distanceWithinReach(Outer, Distance))
    return false;
  if (Distance > PrefetchMaxIterationsAhead)
    Distance = PrefetchMaxIterationsAhead;
  if (!fitDistanceToTripCount(Outer, Distance))
    return false;

  // One prefetch per line the span touches. They are issued back to back and so
  // are outstanding together, which is where the gain is and also what bounds
  // how many are worth issuing -- the same reason the head of a loop is covered
  // whole or not at all.
  unsigned LineSize = TTI->getCacheLineSize();
  uint64_t StepBytes = (uint64_t)std::abs(InnerStep->getAPInt().getSExtValue());
  uint64_t ItersPerLine =
      LineSize ? std::max<uint64_t>(1, LineSize / StepBytes) : 1;
  uint64_t Count = ((uint64_t)TripCount + ItersPerLine - 1) / ItersPerLine;
  if (Count > PrefetchPreLoopCount) {
    LLVM_DEBUG(dbgs() << "  [Promote] a span of " << TripCount
                      << " iterations needs " << Count
                      << " prefetches, over the " << PrefetchPreLoopCount
                      << " that stay outstanding together\n");
    return false;
  }

  const SCEV *Advanced = SE->getAddExpr(
      SpanStart, SE->getMulExpr(OuterStep, SE->getConstant(OuterStep->getType(),
                                                           Distance)));
  SCEVExpander Expander(*SE, F.getDataLayout(), "promoted_addr");
  if (!Expander.isSafeToExpand(Advanced)) {
    LLVM_DEBUG(
        dbgs() << "  [Promote] advanced span start not safe to expand\n");
    return false;
  }

  P.Dir = PrefetchDirection::DirectionBPromoted;
  P.TargetLoop = Outer;
  P.Distance = Distance;
  P.PromotedCount = Count;
  P.PromotedItersPerLine = ItersPerLine;

  LLVM_DEBUG(dbgs() << "  [Promote] " << Count << " prefetches from "
                    << C.L->getLoopPreheader()->getName() << ", " << Distance
                    << " iterations of " << Outer->getHeader()->getName()
                    << " ahead (outer iteration " << OuterIterTime
                    << " cycles)\n");
  return true;
}

/// The AArch64 cache level a dropped line should be staged in, or nothing when
/// no usable level was named.
///
/// The option is an int so that -1 can mean "unset", which leaves a range of
/// values that name no level the pass will emit. The verifier accepts 0-3 for
/// llvm.aarch64.prefetch's target argument, but 3 is pldslcstrm, which an
/// assembler only spells with FeaturePRFM_SLC, so the documented range stops at
/// 2 and anything outside it is refused here.
///
/// Refused rather than clamped: the level is the entire reason for leaving the
/// portable intrinsic, so silently substituting a different one answers a
/// question the user did not ask. Refusing falls back to llvm.prefetch, which
/// still says "drop it" -- only into L1 -- so a mistyped level costs a
/// placement rather than the hint, and never an ill-formed module. Warned once
/// because this is a build-wide flag and one line per prefetch would bury it.
static std::optional<unsigned> aarch64StreamingLevel() {
  int Level = PrefetchAArch64StreamingLevel;
  if (Level >= 0 && Level <= 2)
    return static_cast<unsigned>(Level);
  if (Level != -1) {
    // Function-local static: initialised once, and thread-safely.
    static const bool Warned =
        [Level] {
          WithColor::warning()
              << "-prefetch-aarch64-streaming-level=" << Level
              << " names no cache level (expected 0, 1 or 2); ignoring it and "
                 "letting the portable prefetch stage dropped lines in L1\n";
          return true;
        }();
    (void)Warned;
  }
  return std::nullopt;
}

/// One place builds every prefetch the pass emits. The hint is not the same for
/// every load -- a line read once should not be kept -- and on AArch64 the
/// streaming form needs a different intrinsic, so the call is built here rather
/// than at each of the nine sites that used to spell it out.
CallInst *
UniversalDataPrefetch::emitPrefetch(IRBuilder<> &B, Value *Addr,
                                    const LoadProfileEntry *P,
                                    std::optional<unsigned> LocalityHint) {
  // The two paths below do not accept the same addresses. llvm.prefetch is
  // overloaded on its pointer and would follow Addr into any address space,
  // while llvm.aarch64.prefetch takes a plain ptr and is not overloaded, so an
  // address outside AS 0 would build a call that does not match the intrinsic's
  // signature. Every caller passes a Builder.getPtrTy() address; hold them to
  // it rather than letting the hint decide which addresses are legal.
  assert(Addr->getType()->isPointerTy() &&
         cast<PointerType>(Addr->getType())->getAddressSpace() == 0 &&
         "emitPrefetch expects a generic (address space 0) pointer");

  unsigned Locality =
      PrefetchUseStreamingHint && P && isStreamingLoad(*P) ? 0 : 3;
  // A caller with structural knowledge of its own outlives any the profile
  // has; its word is taken over the hint's.
  if (LocalityHint)
    Locality = *LocalityHint;
  if (Locality == 0)
    ++NumStreamingPrefetches;

  // The portable intrinsic can say "drop it", but only into L1: it derives the
  // stream bit from a zero locality, which is also what selects the nearest
  // level. Staging a dropped line further out needs the target's own.
  if (Locality == 0 && Triple(F.getParent()->getTargetTriple()).isAArch64()) {
    if (std::optional<unsigned> Level = aarch64StreamingLevel()) {
      Function *AArch64PrefetchFunc = Intrinsic::getOrInsertDeclaration(
          F.getParent(), Intrinsic::aarch64_prefetch);
      return B.CreateCall(AArch64PrefetchFunc, {Addr, B.getInt32(0), // read
                                                B.getInt32(*Level),
                                                B.getInt32(1),   // stream
                                                B.getInt32(1)}); // data cache
    }
  }

  Function *PrefetchFunc = Intrinsic::getOrInsertDeclaration(
      F.getParent(), Intrinsic::prefetch, Addr->getType());
  return B.CreateCall(PrefetchFunc,
                      {Addr, B.getInt32(0),                   // read
                       B.getInt32(Locality), B.getInt32(1)}); // data cache
}

/// Cover the head of the loop, which the in-loop prefetch starts too late for.
///
/// A prefetch issued from the body D iterations ahead first covers iteration D.
/// Iterations 0 through D-1 are left to the hardware, which on a first pass
/// over an array has nothing to go on until its stride predictor has locked on,
/// so they miss one after another, each waiting out the full latency before the
/// next one starts. Issuing them from the preheader instead puts all of them in
/// flight at once and the loop waits out one latency rather than D of them.
///
/// That gain is in the overlap, so it is there only if the whole head is
/// covered: half the head prefetched still leaves the other half to be missed
/// one at a time, and the prefetches spent on the first half have bought
/// nothing. Either the head fits in the number of misses the machine can hold
/// open, in which case it is worth issuing, or it does not and nothing is
/// issued.
///
/// \returns the number of prefetches emitted.
unsigned UniversalDataPrefetch::emitPreLoopPrefetches(
    Loop *L, const SCEVAddRecExpr *AddRec, unsigned Distance,
    const LoadProfileEntry *P) {
  if (!PrefetchPreLoopCount || Distance < 2)
    return 0;

  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Preheader)
    return 0;

  // A non-constant step gives no way to tell which iterations land on the same
  // line, and hence no way to tell how many prefetches the head needs.
  const auto *Step = dyn_cast<SCEVConstant>(AddRec->getStepRecurrence(*SE));
  if (!Step)
    return 0;
  int64_t StepBytes = Step->getAPInt().getSExtValue();
  if (!StepBytes)
    return 0;

  // Iterations landing on one line need one prefetch between them.
  unsigned LineSize = TTI->getCacheLineSize();
  uint64_t ItersPerLine =
      LineSize ? std::max<uint64_t>(1, LineSize / (uint64_t)std::abs(StepBytes))
               : 1;
  uint64_t Needed = ((uint64_t)Distance + ItersPerLine - 1) / ItersPerLine;
  if (Needed > PrefetchPreLoopCount) {
    LLVM_DEBUG(dbgs() << "  [PreLoop] head of " << Distance
                      << " iterations needs " << Needed
                      << " prefetches, over the " << PrefetchPreLoopCount
                      << " that stay outstanding together; leaving it\n");
    return 0;
  }

  Instruction *InsertPt = Preheader->getTerminator();
  IRBuilder<> Builder(InsertPt);
  SCEVExpander Expander(*SE, F.getDataLayout(), "preloop_addr");

  const SCEV *Start = AddRec->getStart();
  unsigned Emitted = 0;
  for (uint64_t Iter = 0; Iter < Distance; Iter += ItersPerLine) {
    const SCEV *Addr = SE->getAddExpr(
        Start, SE->getMulExpr(Step, SE->getConstant(Step->getType(), Iter)));
    // The last iterations of the head run off the end of the array when the
    // loop turns out shorter than the distance. A prefetch of an address it
    // has no business reading is dropped by the hardware rather than faulting,
    // which is why the head needs no bound check where the ring buffer's
    // spin-up, which loads for real, does.
    Value *AddrVal = Expander.expandCodeFor(Addr, Builder.getPtrTy(), InsertPt);
    emitPrefetch(Builder, AddrVal, P);
    ++Emitted;
  }

  LLVM_DEBUG(dbgs() << "  [PreLoop] " << Emitted << " prefetches in "
                    << Preheader->getName() << " covering iterations 0.."
                    << (Distance - 1) << "\n");
  NumPreLoopPrefetches += Emitted;
  return Emitted;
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
          if (isDelinquentLoad(*LPE))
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

/// How many instructions are certain to run between a Direction A prefetch and
/// the load it is for.
///
/// Direction A issues the prefetch immediately before the call, so its lead
/// time is what the callee does on the way to the load, and only the part of it
/// that is certain to happen. A block that dominates the load's block has run
/// whenever the load runs; any other block may be skipped, and counting one
/// credits the prefetch with lead time it does not always get. The call and the
/// prologue add a few more instructions that are not in the IR, so this is a
/// lower bound -- which is the right side to err on for a gate that decides
/// whether there is time for the fetch to land.
unsigned UniversalDataPrefetch::countGuaranteedLeadInsns(Function *Callee,
                                                         Instruction *Load) {
  BasicBlock *LoadBB = Load->getParent();
  if (LoadBB->getParent() != Callee)
    return 0;

  unsigned Count = 0;
  for (auto It = LoadBB->begin(); &*It != Load; ++It)
    ++Count;

  DominatorTree &CalleeDT = getCalleeDT(Callee);
  DomTreeNode *N = CalleeDT.getNode(LoadBB);
  if (!N)
    return Count;
  // Each dominating block counts once even where a loop around it means it runs
  // more than that, which keeps this a lower bound.
  for (N = N->getIDom(); N; N = N->getIDom())
    Count += N->getBlock()->size();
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
  // Loop::blocks() includes the blocks of all nested sub-loops, so a load in an
  // inner loop is visited once per enclosing loop level. Attribute each load to
  // its innermost loop only: a candidate's prefetch distance is computed in
  // iterations of C.L, which is only meaningful for the loop the load actually
  // executes in.
  for (Loop *TopLoop : LI->getTopLevelLoops()) {
    for (Loop *L : depth_first(TopLoop)) {
      if (isMissThroughputSaturated(L))
        continue;
      for (BasicBlock *BB : L->blocks()) {
        if (LI->getLoopFor(BB) != L)
          continue;
        for (Instruction &I : *BB) {
          if (auto *LI = dyn_cast<LoadInst>(&I)) {
            const LoadProfileEntry *LPE = getLoadProfile(LI);
            if (LPE && isDelinquentLoad(*LPE) && !isOnColdPath(LI, L) &&
                !isColdSite(LI)) {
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
  ArrayRef<Loop *> TopLevelLoops;
  if (PrefetchEnableCrossFunction)
    TopLevelLoops = LI->getTopLevelLoops();
  for (Loop *TopLoop : TopLevelLoops) {
    for (Loop *L : depth_first(TopLoop)) {
      for (BasicBlock *BB : L->blocks()) {
        // Same as Layer 1: attribute the call to its innermost loop only.
        if (LI->getLoopFor(BB) != L)
          continue;
        for (Instruction &I : *BB) {
          if (auto *CB = dyn_cast<CallBase>(&I)) {
            Function *Callee = CB->getCalledFunction();
            if (!Callee || Callee->isDeclaration() || Callee->empty())
              continue;
            // Check if callee has delinquent loads (O(1) lookup)
            if (!CachedInfo.FuncsWithDelinquentLoads.count(Callee))
              continue;
            // The load lives in the callee, but it runs as often as the call
            // does, so the call site's block is what the prefetch is traded
            // against.
            if (isOnColdPath(CB, L))
              continue;
            if (isColdSite(CB))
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
  // A function whose candidates the hot-site gate removed still had some, so
  // that gate does not hand it this layer.
  if (PrefetchEnableCallChain && Candidates.empty() && !NumColdSites &&
      !F.hasFnAttribute(Attribute::AlwaysInline)) {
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
          if (isColdSite(CB))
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

  if (PrefetchVerboseDump && NumColdSites) {
    std::string Line;
    raw_string_ostream OS(Line);
    OS << "[Prefetch] cold sites in " << F.getName() << ": " << NumColdSites
       << " (percentile " << PrefetchHotSitePercentile << ")\n";
    errs() << Line;
  }

  // A prefetch names a line, not an address, so drop the candidates another
  // candidate's line already covers before spending the budget on them.
  dedupCacheLines(Candidates);

  // The allowance runs out partway down this list, so what the list is ordered
  // by is what decides who gets the last of it. Order it by what the misses
  // cost the function -- how often the load runs, times what it waits -- rather
  // than by where the walk over the loops happened to reach it.
  stable_sort(
      Candidates, [](const PrefetchCandidate &A, const PrefetchCandidate &B) {
        uint64_t HotA = (uint64_t)A.Profile.Count * A.Profile.AvgLatency;
        uint64_t HotB = (uint64_t)B.Profile.Count * B.Profile.AvgLatency;
        return HotA > HotB;
      });
  LLVM_DEBUG({
    dbgs() << "  Candidates by cost:\n";
    for (auto [Idx, C] : enumerate(Candidates))
      dbgs() << "    #" << Idx
             << " cost=" << (uint64_t)C.Profile.Count * C.Profile.AvgLatency
             << " " << *C.Load << "\n";
  });

  if (PrefetchTopN > 0 && Candidates.size() > PrefetchTopN) {
    LLVM_DEBUG(dbgs() << "  Keeping the first " << PrefetchTopN << " of "
                      << Candidates.size() << "\n");
    Candidates.resize(PrefetchTopN);
  }

  return Candidates;
}

// A target names its line size to tune its own prefetch pass, and one that
// names none -- the generic subtarget, which is what a compile without -mcpu
// selects -- has not said that its lines are too small to hold two things.
// Reading no answer as "no two addresses ever share a line" is not neutral: it
// makes every field of a record a line of its own, which is the case the
// question is asked about in the first place.
//
// The smallest line on any machine this runs on is 32 bytes. Two addresses
// closer than that share a line there, and on anything with longer lines they
// still do, so assuming that much is right wherever the answer is wanted and
// never joins accesses a real line would have kept apart.
static constexpr unsigned SmallestCacheLine = 32;

// A difference that is constant rather than merely small on this iteration is
// the same on every one, so the two addresses never drift apart and one line
// holds both throughout. Whether that line is the same one depends on an
// alignment nothing here knows, but the two are separated by a boundary only
// Diff/LineSize of the time.
bool UniversalDataPrefetch::sharesCacheLine(Value *A, Value *B) {
  unsigned LineSize = TTI->getCacheLineSize();
  if (!LineSize)
    LineSize = SmallestCacheLine;
  auto *Diff =
      dyn_cast<SCEVConstant>(SE->getMinusSCEV(SE->getSCEV(A), SE->getSCEV(B)));
  return Diff &&
         (uint64_t)std::abs(Diff->getValue()->getSExtValue()) < LineSize;
}

// The same question for two loads a callee reaches through one call. Their
// addresses cannot be phrased in the caller yet -- the slice that rebuilds them
// is not built until much later -- but they do not have to be. What the clones
// compute is a function of the callee's arguments, so two callee addresses that
// sit a fixed distance apart on the same base sit that same distance apart in
// whatever the clones produce, and one line holds both there too.
//
// Asking it as a constant offset from a common base rather than through SCEV
// keeps it to what is available: the pass holds no ScalarEvolution for a
// function other than the one it is running on, and building one per callee
// would be a large price for a question about two GEPs.
//
// Dropping one of the pair is right even though the surviving prefetch is
// issued at the slower access's distance rather than at both. Each iteration's
// two accesses land on one line, so covering that line once, early enough for
// the slower of the two, is what the pair asked for between them.
//
// What is returned is the load's address as that base and offset: two callee
// loads share a line when their bases and index widths are the same and their
// offsets are less than a line apart.
static std::pair<const Value *, APInt> calleeLineAnchor(const LoadInst *Load) {
  const DataLayout &DL = Load->getDataLayout();
  APInt Off(DL.getIndexTypeSizeInBits(Load->getPointerOperandType()), 0);
  const Value *Base =
      Load->getPointerOperand()->stripAndAccumulateConstantOffsets(
          DL, Off, /*AllowNonInbounds=*/true);
  return {Base, Off};
}

// Only a candidate with the same key as another can share a line with it:
// - for a loop-local address, the same loop;
// - for a callee's, the same call site and the same anchor base and index
//   width.
// So a candidate is compared only with the kept candidates under its own key.
// That list is Kept filtered, in Kept's order, so the first of them it shares a
// line with is the first in all of Kept -- the same survivor the all-pairs scan
// found -- at a cost that no longer grows with the number of call sites. Layer
// 3 makes that number large: one candidate per call site per delinquent load in
// the callee, which under CSSPGO is hundreds of thousands in one function of
// 502.gcc_r.
void UniversalDataPrefetch::dedupCacheLines(
    std::vector<PrefetchCandidate> &Candidates) {
  using LineKey = std::tuple<unsigned, const Loop *, const CallBase *,
                             const Value *, unsigned>;
  struct KeptLine {
    unsigned Index;
    APInt Offset;
  };
  DenseMap<LineKey, SmallVector<KeptLine, 2>> ByKey;
  unsigned LineSize = TTI->getCacheLineSize();
  if (!LineSize)
    LineSize = SmallestCacheLine;

  std::vector<PrefetchCandidate> Kept;
  Kept.reserve(Candidates.size());
  uint64_t Compared = 0;

  for (PrefetchCandidate &C : Candidates) {
    bool LoopLocal = C.Layer == CandidateLayer::LoopLocal;
    LineKey Key;
    APInt Off;
    if (LoopLocal) {
      Key = {unsigned(C.Layer), C.L, nullptr, nullptr, 0};
    } else {
      const Value *Base;
      std::tie(Base, Off) = calleeLineAnchor(C.Load);
      Key = {unsigned(C.Layer), nullptr, C.CallSite, Base, Off.getBitWidth()};
    }
    SmallVector<KeptLine, 2> &Lines = ByKey[Key];

    PrefetchCandidate *Covered = nullptr;
    for (const KeptLine &KL : Lines) {
      ++Compared;
      PrefetchCandidate &K = Kept[KL.Index];
      // A loop-local address is phrased against the loop it is read in; a
      // callee's is phrased against the arguments one call site passes.
      bool Shares = LoopLocal ? sharesCacheLine(C.Load->getPointerOperand(),
                                                K.Load->getPointerOperand())
                              : (Off - KL.Offset).abs().ult(LineSize);
      if (Shares) {
        Covered = &K;
        break;
      }
    }

    if (!Covered) {
      Lines.push_back({(unsigned)Kept.size(), Off});
      Kept.push_back(C);
      continue;
    }

    // The surviving prefetch now stands in for both accesses: it is reached as
    // often as the pair, and it has to be issued early enough for whichever of
    // the two waits longest. The distribution over the levels comes from that
    // same one, restated against the pair's count -- it and the latency have to
    // describe one access between them, and pooling the two would dilute the
    // slower one's tail with the faster one's hits and pull the distance back
    // in.
    const LoadProfileEntry &Slower =
        C.Profile.AvgLatency > Covered->Profile.AvgLatency ? C.Profile
                                                           : Covered->Profile;
    LoadProfileEntry Merged;
    Merged.Count = Covered->Profile.Count + C.Profile.Count;
    Merged.AvgLatency = Slower.AvgLatency;
    Merged.MaxLatency =
        std::max(Covered->Profile.MaxLatency, C.Profile.MaxLatency);
    if (Slower.Count) {
      for (unsigned I = 0; I < LoadProfileEntry::NumDataSources; ++I)
        Merged.SourceCounts[I] =
            Slower.SourceCounts[I] * Merged.Count / Slower.Count;
      Merged.TlbWalkCount = Slower.TlbWalkCount * Merged.Count / Slower.Count;
    }
    // What the surviving candidate reports from here on is the merged entry, so
    // without this the two counts that went into it are not recoverable from a
    // dump -- and how small the slower one was is the whole question about the
    // restatement above. `slower=` is the count whose distribution was kept and
    // `scale=` is what it was multiplied by; a small count with a large scale
    // is one access being spoken of as several.
    if (PrefetchVerboseDump) {
      std::string Line;
      raw_string_ostream OS(Line);
      OS << "[Prefetch] dedup in " << F.getName() << " for ";
      if (const DebugLoc &DL = C.Load->getDebugLoc())
        OS << DL->getFilename() << ":" << DL->getLine();
      else
        OS << "<no debug location>";
      OS << " into ";
      if (const DebugLoc &DL = Covered->Load->getDebugLoc())
        OS << DL->getFilename() << ":" << DL->getLine();
      else
        OS << "<no debug location>";
      OS << " counts=" << Covered->Profile.Count << "+" << C.Profile.Count
         << " avgs=" << Covered->Profile.AvgLatency << "/"
         << C.Profile.AvgLatency << " slower=" << Slower.Count << " scale="
         << format("%.2f",
                   Slower.Count ? (double)Merged.Count / Slower.Count : 0.0)
         << "\n";
      errs() << Line;
    }

    Covered->Profile = Merged;
    PREFETCH_SKIP(NumSkippedSameCacheLine);

    LLVM_DEBUG(dbgs() << "  [Dedup] " << *C.Load << " shares a cache line with "
                      << *Covered->Load << "\n");
  }

  if (Kept.size() != Candidates.size())
    LLVM_DEBUG(dbgs() << "  Cache line dedup: " << Candidates.size() << " -> "
                      << Kept.size() << " candidates\n");
  // How many pairs the scan examined. It is the cost of this function, and the
  // only place a build without -stats can see it: under CSSPGO one ThinLTO link
  // of 502.gcc_r spent 39 minutes here before anything said so.
  if (PrefetchVerboseDump && Candidates.size() >= 2)
    errs() << "[Prefetch] line-dedup scan in " << F.getName()
           << ": candidates=" << Candidates.size() << " kept=" << Kept.size()
           << " compared=" << Compared << "\n";
  Candidates = std::move(Kept);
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

    if (!Expanded) {
      // First visit: push back with Expanded=true, then push all operands.
      Visited.insert(I);
      Worklist.push_back({I, true});
      for (Use &U : I->operands()) {
        if (auto *Op = dyn_cast<Instruction>(U.get()))
          if (!Visited.count(Op))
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

LoopInfo &UniversalDataPrefetch::getCalleeLoopInfo(Function *Callee) {
  auto &Slot = CalleeAnalysisCache[Callee];
  if (!Slot) {
    Slot = std::make_unique<CalleeAnalyses>();
    Slot->DT.recalculate(*Callee);
    Slot->LI.analyze(Slot->DT);
  }
  return Slot->LI;
}

DominatorTree &UniversalDataPrefetch::getCalleeDT(Function *Callee) {
  auto &Slot = CalleeAnalysisCache[Callee];
  if (!Slot) {
    Slot = std::make_unique<CalleeAnalyses>();
    Slot->DT.recalculate(*Callee);
    Slot->LI.analyze(Slot->DT);
  }
  return Slot->DT;
}

PostDominatorTree &UniversalDataPrefetch::getCalleePDT(Function *Callee) {
  auto &Slot = CalleeAnalysisCache[Callee];
  if (!Slot) {
    Slot = std::make_unique<CalleeAnalyses>();
    Slot->DT.recalculate(*Callee);
    Slot->LI.analyze(Slot->DT);
  }
  if (!Slot->PDTComputed) {
    Slot->PDT.recalculate(*Callee);
    Slot->PDTComputed = true;
  }
  return Slot->PDT;
}

// BasicAA alone, over the analyses the cache already holds: the AA the pass
// received was built for the function being transformed, and asking it about
// the callee's instructions asserts inside BasicAA, which answers with the
// dominator tree of the function it was built for and has no node for another
// function's block. Without assertions it does not stop there: the tree looks
// the block up by its number, and a callee block's number names some caller
// block's node, or none, so dominance -- and with it the alias answer -- is
// silently wrong. An AA built for the callee answers the same question
// soundly: every analysis it rests on -- dominator tree, assumption cache,
// target library info -- describes the callee.
AAResults &UniversalDataPrefetch::getCalleeAA(Function *Callee) {
  auto &Slot = CalleeAnalysisCache[Callee];
  if (!Slot) {
    Slot = std::make_unique<CalleeAnalyses>();
    Slot->DT.recalculate(*Callee);
    Slot->LI.analyze(Slot->DT);
  }
  if (!Slot->AA) {
    Slot->AC = std::make_unique<AssumptionCache>(*Callee);
    Slot->BAA =
        std::make_unique<BasicAAResult>(Callee->getDataLayout(), *Callee,
                                        GetTLI(*Callee), *Slot->AC, &Slot->DT);
    Slot->AA = std::make_unique<AAResults>(GetTLI(*Callee));
    Slot->AA->addAAResult(*Slot->BAA);
  }
  return *Slot->AA;
}

bool UniversalDataPrefetch::shouldPartialInline(Function *Callee,
                                                CallBase *CB) {
  if (!Callee || Callee->isDeclaration() || Callee->empty()) {
    PREFETCH_SKIP(NumSkippedInline);
    return false;
  }

  // Check for vararg
  if (Callee->isVarArg()) {
    LLVM_DEBUG(dbgs() << "  [PartialInline] Callee is vararg\n");
    PREFETCH_SKIP(NumSkippedInline);
    return false;
  }

  // An invoke elsewhere in the callee is not the clone's concern. What crosses
  // into the caller is the address slice, and analyzeCalleeSlice decides what
  // may be in that -- an invoke may not, nor a landing pad, which is the part
  // of exception handling that could not be copied out of place.

  // Nor is a self-call elsewhere in the callee. One the slice reaches is
  // refused by analyzeCalleeSlice's call check, since a callee that holds a
  // delinquent load reads memory; one it does not reach has nothing to do
  // with the clone. The scan of the whole body stays only as the measured
  // baseline for the option.
  if (!PrefetchPartialInlineRecursive) {
    for (BasicBlock &BB : *Callee) {
      for (Instruction &I : BB) {
        if (auto *CB2 = dyn_cast<CallBase>(&I)) {
          if (CB2->getCalledFunction() == Callee) {
            LLVM_DEBUG(dbgs() << "  [PartialInline] Callee is recursive\n");
            PREFETCH_SKIP(NumSkippedInline);
            return false;
          }
        }
      }
    }
  }

  return true;
}

// ============================================================================
// Callee slice analysis: extract safe address computation chain from callee
// ============================================================================

/// The values \p PN merges, duplicates dropped, in the order it lists them.
static SmallVector<Value *, 4> distinctIncoming(const PHINode *PN) {
  SmallVector<Value *, 4> Vals;
  for (Value *V : PN->incoming_values())
    if (!is_contained(Vals, V))
      Vals.push_back(V);
  return Vals;
}

/// The value \p PN holds when \p L is entered, where the loop reaches its
/// later values without reading memory. Null when it cannot: when the loop has
/// to dereference something to advance, or when the PHI merges more than one
/// value from outside the loop.
///
/// Only a natural loop's header has predecessors outside the loop, so a PHI
/// anywhere else in \p L finds no entry value and is refused here.
static Value *valueEnteringProbeLoop(PHINode *PN, Loop *L) {
  Value *Entry = nullptr;
  SmallVector<Value *, 8> Advancing;
  for (unsigned Idx = 0, E = PN->getNumIncomingValues(); Idx != E; ++Idx) {
    Value *In = PN->getIncomingValue(Idx);
    if (L->contains(PN->getIncomingBlock(Idx))) {
      Advancing.push_back(In);
      continue;
    }
    if (Entry && Entry != In)
      return nullptr;
    Entry = In;
  }
  if (!Entry)
    return nullptr;

  SmallPtrSet<Value *, 16> Seen{PN};
  while (!Advancing.empty()) {
    auto *In = dyn_cast<Instruction>(Advancing.pop_back_val());
    if (!In || !L->contains(In->getParent()) || !Seen.insert(In).second)
      continue;
    if (In->mayReadFromMemory())
      return nullptr;
    append_range(Advancing, In->operand_values());
  }
  return Entry;
}

/// The value \p LI is known to read, where the callee stored it itself and a
/// backwards scan can reach the store. Null when it cannot.
///
/// The scan is the one the inliner uses, run without alias analysis: it steps
/// over stores that provably fall on other fields of the same object -- which
/// is how an aggregate built a field at a time is seen past -- and stops at
/// anything else that writes. Blocks are walked back only through a single
/// predecessor, so whatever it finds is what the load reads on every path.
static Value *findValueStoredInCallee(LoadInst *LI) {
  // Long enough for an aggregate to be filled in and read back; short enough
  // that a slice near the size threshold cannot make this quadratic.
  constexpr unsigned MaxScan = 64;

  BasicBlock *BB = LI->getParent();
  BasicBlock::iterator ScanFrom = LI->getIterator();
  unsigned Scanned = 0;
  while (Scanned < MaxScan) {
    // An earlier load of the same location is as good an answer as the store:
    // it is visited in turn and stands for whatever it reads.
    if (Value *V = FindAvailableLoadedValue(LI, BB, ScanFrom, MaxScan - Scanned,
                                            /*AA=*/nullptr,
                                            /*IsLoadCSE=*/nullptr, &Scanned))
      return V;
    // Stopping short of the top of the block means the scan hit a write it
    // could not see past.
    if (ScanFrom != BB->begin())
      return nullptr;
    BB = BB->getSinglePredecessor();
    if (!BB)
      return nullptr;
    ScanFrom = BB->end();
  }
  return nullptr;
}

/// The parameters of \p Callee that a clone of \p Info's slice takes from the
/// caller, as the numbers of the call's operands standing for them.
///
/// Those are the ones the slice reads, and also the one the prefetched address
/// itself stands for. The latter is not always among the former: where the
/// address is forwarded straight through -- a parameter stored into one of the
/// callee's stack slots and read back, which is what an escaping aggregate
/// temporary leaves behind -- neither the slot nor the load reading it is in
/// the slice, and nothing in the slice names the parameter. The clone still
/// needs it: it is the address the prefetch is issued on.
static void collectSliceArgNos(Function *Callee, LoadInst *CalleeLoad,
                               const PlacementDecision::CalleeSliceData &Info,
                               SmallSet<unsigned, 8> &ArgNos) {
  auto Note = [&](Value *V) {
    for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo)
      if (V == Callee->getArg(ArgNo))
        ArgNos.insert(ArgNo);
  };
  for (Instruction *SI : Info.Slice)
    for (const Use &U : SI->operands())
      Note(Info.resolve(U.get()));
  Note(Info.resolve(CalleeLoad->getPointerOperand()->stripPointerCasts()));
}

/// Whether calling \p G may write memory anywhere: true unless \p G, and
/// every function it calls transitively, is free of may-write instructions.
/// A declaration answers true, an indirect call answers true, and a cycle
/// answers by the path that entered it first.
///
/// This is what lets a call to a visible read-only helper stay out of a write
/// window: its effect on the callee's locations is nothing, and the blanket
/// that covers what AA cannot be asked about would otherwise refuse candidates
/// on its account. The attribute the call could have answered from
/// (doesNotAccessMemory) has not been inferred at this point in the pipeline.
static bool callMayWriteTransitively(Function *G,
                                     SmallPtrSetImpl<Function *> &Visited) {
  if (G->isDeclaration())
    return true;
  if (!Visited.insert(G).second)
    return false;
  for (BasicBlock &BB : *G)
    for (Instruction &I : BB) {
      if (auto *CB = dyn_cast<CallBase>(&I)) {
        if (Function *H = CB->getCalledFunction()) {
          if (callMayWriteTransitively(H, Visited))
            return true;
          continue;
        }
        return true; // an indirect call could land anywhere
      }
      if (I.mayWriteToMemory())
        return true;
    }
  return false;
}

/// Whether the value the Layer 2 clone will substitute for \p IVArg is one it
/// reads out of memory.
///
/// cloneCallerChain() rebuilds the caller's chain from the induction variable
/// to the actual argument on top of the advanced IV, and a load on that chain
/// is one it performs itself. This walks the same chain under the same stop
/// condition -- anything that already dominates the insertion point is taken
/// as it stands, so it is the value the loop has already validated and not a
/// speculative one -- and reports whether a load lies on it.
bool UniversalDataPrefetch::callerArgIsLoaded(CallBase *CB, Loop *L,
                                              const Argument *IVArg) {
  unsigned ArgNo = IVArg->getArgNo();
  if (ArgNo >= CB->arg_size())
    return true; // no actual argument to inspect; assume the worst
  Instruction *InsertPt = &*L->getHeader()->getFirstInsertionPt();
  SmallPtrSet<Value *, 16> Visited;
  SmallVector<Value *, 8> Worklist{CB->getArgOperand(ArgNo)};
  while (!Worklist.empty()) {
    Value *Cur = Worklist.pop_back_val();
    if (!Visited.insert(Cur).second)
      continue;
    auto *I = dyn_cast<Instruction>(Cur);
    if (!I || DT->dominates(I, InsertPt))
      continue;
    if (isa<LoadInst>(I))
      return true;
    for (Use &U : I->operands())
      Worklist.push_back(U.get());
  }
  return false;
}

bool UniversalDataPrefetch::analyzeCalleeSlice(
    Function *Callee, LoadInst *CalleeLoad, CallBase *CB, Loop *L,
    PlacementDecision::CalleeSliceData &Info) {
  if (!Callee || Callee->isDeclaration() || Callee->empty()) {
    PREFETCH_SKIP(NumSkippedSlice);
    return false;
  }

  // DFS post-order extraction with safety checks
  SmallPtrSet<Instruction *, 32> Visited;
  SmallVector<std::pair<Instruction *, bool>, 32> Worklist;

  Value *StartPtr = CalleeLoad->getPointerOperand()->stripPointerCasts();
  Instruction *StartInst = dyn_cast<Instruction>(StartPtr);
  if (!StartInst) {
    PREFETCH_SKIP(NumSkippedSlice);
    return false;
  }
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
        PREFETCH_SKIP(NumSkippedSlice);
        return false;
      }
      // Reject volatile loads
      if (auto *LI = dyn_cast<LoadInst>(I)) {
        if (LI->isVolatile()) {
          LLVM_DEBUG(dbgs()
                     << "  [CalleeSlice] Reject volatile load: " << *I << "\n");
          PREFETCH_SKIP(NumSkippedSlice);
          return false;
        }
      }
      // Reject calls with side effects, calls that need not return -- the
      // clone runs in the caller's loop and has to give it back -- and calls
      // that name the funclet they belong to, since the clone belongs to none.
      if (auto *CB2 = dyn_cast<CallBase>(I)) {
        if (CB2->mayReadOrWriteMemory() || !CB2->doesNotThrow() ||
            !CB2->willReturn() || CB2->hasOperandBundles()) {
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject side-effect call: " << *I
                            << "\n");
          PREFETCH_SKIP(NumSkippedSlice);
          return false;
        }
      }
      // Reject invoke instructions
      if (isa<InvokeInst>(I)) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject invoke: " << *I << "\n");
        PREFETCH_SKIP(NumSkippedSlice);
        return false;
      }
      // A pad names the point an unwind edge arrives at. It is not a value that
      // can be recomputed elsewhere, and a copy of one outside a landing pad is
      // not well-formed IR. An address built from a pad's value belongs to a
      // load the pad dominates, i.e. to the handler rather than to the path
      // worth prefetching, so there is nothing to lose by refusing it.
      if (I->isEHPad() || I->getParent()->isEHPad()) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject EH pad: " << *I << "\n");
        PREFETCH_SKIP(NumSkippedSlice);
        return false;
      }
      // A load out of one of the callee's own stack slots cannot be cloned:
      // the caller has no such slot, and a copy of the alloca is a fresh one
      // holding nothing. What the load returns is a value the callee stored
      // there, though, and where the store can be found the load stands for
      // that value exactly -- so take the value and leave the slot, its
      // addressing, and the load itself out of the slice.
      //
      // The allocas that reach the backend at all are the ones SROA could not
      // promote, which in C++ means aggregate temporaries whose address
      // escapes: an iterator or a small string, built on the stack and read
      // back for the pointer the delinquent load goes on to chase.
      if (auto *LI2 = dyn_cast<LoadInst>(I)) {
        if (isa<AllocaInst>(getUnderlyingObject(LI2->getPointerOperand()))) {
          Value *Fwd = findValueStoredInCallee(LI2);
          if (!Fwd) {
            LLVM_DEBUG(dbgs()
                       << "  [CalleeSlice] Reject load from a stack slot "
                          "with no reachable store: "
                       << *I << "\n");
            PREFETCH_SKIP(NumSkippedSlice);
            return false;
          }
          Info.Forwarded[LI2] = Fwd;
          if (auto *FwdInst = dyn_cast<Instruction>(Fwd))
            if (!Visited.count(FwdInst))
              Worklist.push_back({FwdInst, false});
          continue;
        }
      }
      // Any other use of a stack slot is an address into it, which is not
      // worth prefetching and cannot be rebuilt in the caller either.
      if (isa<AllocaInst>(I)) {
        LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject alloca: " << *I << "\n");
        PREFETCH_SKIP(NumSkippedSlice);
        return false;
      }
      // A PHI is not cloned: the block it would be cloned into has none of the
      // edges it merges. What stands in for it is one of the values it merges,
      // which is sound only where each of those is a value the callee reaches
      // on some path from here. A PHI a loop carries is not that -- it holds
      // what an iteration walked to, and getting there is the walk the prefetch
      // exists to get ahead of.
      //
      // Unless the loop does no walking and the load is inside it. Where the
      // value the back edge brings is arithmetic over the PHI and things the
      // loop does not change, no iteration had to read anything to get where
      // it is, and every value the PHI takes is a bounded offset from the one
      // it entered with. Where the load is in that loop, the first iteration
      // reads at exactly that value: it is not a place the callee walked to
      // but the first address it touches, and the line the prefetch wants.
      // This is the probe index of a linear-probing lookup, whose first bucket
      // is the cold one.
      //
      // A load below the loop is not that. It reads what the last iteration
      // left, and the entry value is an address the callee never asks for.
      if (auto *PN = dyn_cast<PHINode>(I)) {
        if (Loop *PL = getCalleeLoopInfo(Callee).getLoopFor(PN->getParent())) {
          Value *Entry = PL->contains(CalleeLoad->getParent())
                             ? valueEnteringProbeLoop(PN, PL)
                             : nullptr;
          if (!Entry) {
            LLVM_DEBUG(dbgs()
                       << "  [CalleeSlice] Reject PHI carried by a callee "
                          "loop: "
                       << *I << "\n");
            PREFETCH_SKIP(NumSkippedSlice);
            return false;
          }
          Info.Forwarded[PN] = Entry;
          if (auto *EntryInst = dyn_cast<Instruction>(Entry))
            if (!Visited.count(EntryInst))
              Worklist.push_back({EntryInst, false});
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Probe loop PHI stands for its "
                               "entry value: "
                            << *Entry << "\n");
          continue;
        }
        // Only one merge is spread across prefetches: the clones multiply with
        // each one that is.
        unsigned Arms = distinctIncoming(PN).size();
        if (Arms > 1 && !Info.MergedAddr) {
          Info.MergedAddr = PN;
          Info.MergedArms = Arms;
        }
      }
    }

    if (!Expanded) {
      Worklist.push_back({I, true});
      for (Use &U : I->operands()) {
        Value *Op = U.get();
        if (auto *OpInst = dyn_cast<Instruction>(Op)) {
          if (!Visited.count(OpInst))
            Worklist.push_back({OpInst, false});
        }
      }
    } else {
      Info.Slice.push_back(I);
    }
  }

  // What the caller pays for is the slice cloned into it, so that is what the
  // allowance is spent against. The callee around it is not cloned and its size
  // says nothing: an address of two instructions is worth lifting out of a
  // function of any size, which is the usual shape once a hash lookup has had
  // its probe loop unrolled into it.
  if (Info.Slice.size() > PrefetchPartialInlineThreshold) {
    LLVM_DEBUG(dbgs() << "  [CalleeSlice] Address slice too large: "
                      << Info.Slice.size() << " > "
                      << PrefetchPartialInlineThreshold << "\n");
    PREFETCH_SKIP(NumSkippedSlice);
    return false;
  }

  // Identify IV argument (only for Layer 2, when L != null)
  if (L) {
    PHINode *IV = findInductionVariable(L, *SE);
    if (IV) {
      // First pass: check if any callee argument IS the IV (directly or through
      // casts)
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
      // on IV through a computation chain in the caller (e.g., pbpos =
      // hash_values[i] & mask). This handles the pattern: callee takes a
      // computed value, not IV directly. We trace from IV through the caller's
      // instructions to find which arg it feeds. Only check arguments the clone
      // actually needs.
      if (!Info.IVArg) {
        SmallSet<unsigned, 8> UsedArgNos;
        collectSliceArgNos(Callee, CalleeLoad, Info, UsedArgNos);
        for (unsigned ArgNo : UsedArgNos) {
          Value *ActualArg = CB->getArgOperand(ArgNo);
          if (!isa<Instruction>(ActualArg))
            continue;
          // A pointer is as much a function of the index as an integer is:
          // rebuilding `gep arr, i` on the advanced index gives the element a
          // later iteration passes. What the argument is not allowed to be is
          // anything the clone cannot recompute at the header, which is what
          // cloneCallerChain decides for itself.
          if (!ActualArg->getType()->isIntegerTy() &&
              !ActualArg->getType()->isPointerTy())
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
            LLVM_DEBUG(dbgs()
                       << "  [CalleeSlice] IV-dependent arg (via def-use): "
                       << *Info.IVArg << " (arg " << ArgNo << ")\n");
            break;
          }
        }
      }
    }
  }

  // Second-level indirection inside the slice.
  //
  // One argument is advanced -- the one the caller computes from its induction
  // variable -- and every other is passed through as it stands. So what the
  // clone computes differently from the callee is exactly what it reaches from
  // that argument, and a load reached from it returns the value belonging to a
  // later iteration. That value is allowed to be the wrong one, because the
  // only thing downstream of the slice is llvm.prefetch. Feeding it into the
  // address of *another* load is a real faulting dereference, since nothing
  // bounds a value read out of memory.
  //
  // Whether the advanced argument is itself already such a value depends on
  // what the caller does with its induction variable. When it computes the
  // argument arithmetically -- gep arr, i; hash[i] & mask -- clamping i to the
  // loop bound bounds the argument, and the callee's first load off it stays
  // inside its own array. When the caller's chain from the IV to the argument
  // contains a *load*, it does not: clamping bounds which slot is read, not
  // what the slot holds. 502.gcc_r's volatile_refs_p passes XEXP(x, i), and an
  // rtunion slot holds an integer as often as it holds an rtx. So the callee's
  // opening load is second-level with respect to the code actually emitted,
  // and callerArgIsLoaded() is what tells the two cases apart: in the second
  // the argument enters the walk already speculative.
  //
  // A speculative load is not refused outright. SVE's ldnf1 answers zero where
  // an ordinary load would raise, which turns an unvalidated dereference into a
  // wrong value, and a wrong value is what the final address is permitted to
  // be. The reasoning is the one written below for the post-dominance case;
  // this is the other way a slice load can be one the callee would not have
  // performed. A load with no non-faulting form -- volatile, atomic, an odd
  // width, no SVE in the caller -- still takes the candidate down.
  //
  // A load the advanced argument does not reach is neither. Its address is the
  // one the callee itself computes and it returns the same value, so nothing
  // below it is speculative either. This is the pointer chase a hash lookup
  // opens with -- this->rep_->mask, off a parameter no iteration changes -- and
  // reading it as an indirection would take the whole candidate with it.
  //
  // With no advanced argument nothing is speculative at all, and the same holds
  // of Direction A, where the clone runs at the call site on the very arguments
  // the call is about to pass. Info.Slice is in topological order, so a single
  // forward walk suffices.
  if (Info.IVArg) {
    SmallPtrSet<const Value *, 16> Advanced{Info.IVArg};
    SmallPtrSet<const Value *, 16> Speculative;
    if (L && callerArgIsLoaded(CB, L, Info.IVArg))
      Speculative.insert(Info.IVArg);
    for (Instruction *I : Info.Slice) {
      auto ReachedBy = [&](const SmallPtrSetImpl<const Value *> &S) {
        return any_of(I->operands(), [&](const Use &U) {
          return S.contains(Info.resolve(U.get()));
        });
      };
      bool FromAdvanced = ReachedBy(Advanced);
      bool FromSpeculative = ReachedBy(Speculative);
      if (auto *LI = dyn_cast<LoadInst>(I)) {
        if (FromSpeculative) {
          if (!canUseNonFaultingLoad(LI)) {
            LLVM_DEBUG(dbgs() << "  [CalleeSlice] Reject second-level load: "
                              << *I << "\n");
            PREFETCH_SKIP(NumSkippedSlice);
            return false;
          }
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Second-level load, using "
                               "non-faulting load: "
                            << *I << "\n");
          Info.NonFaultingLoads.insert(LI);
          Speculative.insert(I);
          continue;
        }
        if (FromAdvanced)
          Speculative.insert(I);
        continue;
      }
      if (FromAdvanced)
        Advanced.insert(I);
      if (FromSpeculative)
        Speculative.insert(I);
    }
  }

  Info.Safe = true;

  // A load in the slice is cloned into the caller and executed on every
  // iteration, including those where the original callee would have skipped
  // it. The slice is a pure data-flow extraction -- it drops the control
  // flow that guarded those loads (e.g. `if (queue non-empty) { p = head;
  // ... p->next ... }`). A load the callee guards with a branch may read
  // state that is only valid under that guard: a pointer that is null until
  // the container is populated, dereferenced unconditionally by the clone,
  // faults. The hash-table lookup -- the shape this partial inline exists
  // for -- is straight-line code in the callee's entry block, so every load
  // in its slice runs on every call. The predicate that separates them is
  // post-dominance: a load is safe to clone only if its block post-dominates
  // the callee entry, i.e. every path from entry to exit runs it.
  //
  // What the guard withheld is a load, and SVE has one that cannot fault:
  // ldnf1 answers zero where an ordinary load would raise. Emitting the
  // guarded load that way keeps the candidate without reinstating the branch.
  // The zero is a wrong value, and the address built on it is a wrong address,
  // but the only thing downstream of the slice is llvm.prefetch, which does
  // not fault on one.
  //
  // Nothing else in the slice can dereference that wrong address either. A
  // load consuming the value must be dominated by the guarded block, and a
  // block that block dominates cannot post-dominate entry -- the path that
  // skips the guard reaches the exit without it. So every such load arrives
  // here too, and is either made non-faulting in turn or takes the candidate
  // down with it.
  {
    PostDominatorTree &PDT = getCalleePDT(Callee);
    BasicBlock *Entry = &Callee->getEntryBlock();
    for (Instruction *I : Info.Slice) {
      if (auto *LI = dyn_cast<LoadInst>(I)) {
        if (!PDT.dominates(LI->getParent(), Entry)) {
          if (canUseNonFaultingLoad(LI)) {
            Info.NonFaultingLoads.insert(LI);
            LLVM_DEBUG(dbgs() << "  [CalleeSlice] Load not on every path, "
                                 "using non-faulting load: "
                              << *LI << "\n");
            continue;
          }
          LLVM_DEBUG({
            dbgs() << "  [CalleeSlice] Reject load not on every call path ("
                   << LI->getParent()->getName()
                   << " does not post-dominate entry): " << *I << "\n";
          });
          PREFETCH_SKIP(NumSkippedSlice);
          return false;
        }
      }
    }
  }

  // What the clone reads has to be what the callee reads at the load's own
  // position. Post-dominance above says the load runs on every call; it says
  // nothing about the memory it reads being the same where the clone runs.
  // The callee may store to it between its entry and the load, and at Layer 2
  // the caller's loop -- the callsite included -- runs D more times before
  // the iteration the prefetch is for, so a store after the load in program
  // order is still in the window: it precedes the load of a later execution.
  // Direction A, where the clone sits immediately before the call, is
  // over-approximated by the callee's set; the refinement is recorded in the
  // spec as out of scope.
  //
  // A value read ahead of such a write is one the callee never sees, and an
  // address built on it is one the callee never computes. A plain faulting
  // load at that address is the 502.gcc_r segfault: the callee pushes onto a
  // VEC and then pops it, the push is what makes the count nonzero by the
  // time the pop reads it, and the clone at the loop header reads the count
  // as it was -- vec[-1], zero-extended to a wild offset.
  //
  // The candidate is refused rather than degraded to the non-faulting load:
  // where the write actually happens the prefetch address is garbage and
  // every instruction of the slice is pure overhead, and this branch's SPEC
  // data is damaged more by over-insertion than by missed prefetches. A load
  // whose own address is fine and whose stale value feeds only the final
  // prefetch address is not refused: llvm.prefetch does not fault on any
  // address, so that one costs a wasted prefetch and nothing more.
  SmallVector<Instruction *, 16> WindowWrites;
  SmallVector<Instruction *, 16> CallerLoopWrites;
  for (BasicBlock &BB : *Callee)
    for (Instruction &I : BB)
      if (I.mayWriteToMemory())
        WindowWrites.push_back(&I);
  if (L)
    for (BasicBlock *BB : L->blocks())
      for (Instruction &I : *BB)
        if (I.mayWriteToMemory()) {
          // The callsite, and any other call to this same callee, writes
          // exactly what the callee writes, which WindowWrites already holds
          // and answers for with in-function precision. A call asked about a
          // global answers conservatively where the callee's own stores
          // answer exactly, so keeping them out is precision, not soundness.
          // A call to a function the scan can see writes nothing stays out
          // for the plainer reason that it writes nothing.
          if (auto *CB = dyn_cast<CallBase>(&I))
            if (Function *H = CB->getCalledFunction()) {
              if (H == Callee)
                continue;
              SmallPtrSet<Function *, 8> Visited;
              if (!callMayWriteTransitively(H, Visited))
                continue;
            }
          CallerLoopWrites.push_back(&I);
        }
  // BasicAA refuses a query whose two sides belong to different functions, by
  // assertion, so a caller's write cannot be asked about a location the callee
  // names through one of its own instructions or arguments. A location named
  // through a global or a constant has no function to belong to, and those are
  // asked. The rest are left to the callee's own window: tainting them by any
  // caller write at all was tried, and it refuses the lookup this path exists
  // for whenever the caller's loop stores anything AA cannot disambiguate
  // from the callee's arguments -- which is most loops that call a lookup and
  // keep a result. What that leaves open is a caller writing state the callee
  // reads through an argument, which is recorded in the spec as out of scope.
  auto calleeNamesLocation = [&](const Value *Ptr) {
    if (auto *I = dyn_cast<Instruction>(Ptr))
      return I->getFunction() == Callee;
    if (auto *A = dyn_cast<Argument>(Ptr))
      return A->getParent() == Callee;
    return false;
  };
  if (!WindowWrites.empty() || !CallerLoopWrites.empty()) {
    AAResults &CalleeAA = getCalleeAA(Callee);
    SmallPtrSet<const Value *, 16> Tainted;
    for (Instruction *I : Info.Slice) {
      bool FromTainted = any_of(I->operands(), [&](const Use &U) {
        return Tainted.count(Info.resolve(U.get()));
      });
      if (auto *LI = dyn_cast<LoadInst>(I)) {
        if (FromTainted) {
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Load's address is computed "
                               "from a value a write may replace: "
                            << *I << "\n");
          PREFETCH_SKIP(NumSkippedSlice);
          return false;
        }
        bool Replaced = any_of(WindowWrites, [&](Instruction *W) {
          return isModSet(CalleeAA.getModRefInfo(W, MemoryLocation::get(LI)));
        });
        if (!Replaced && !CallerLoopWrites.empty() &&
            !calleeNamesLocation(LI->getPointerOperand())) {
          MemoryLocation Loc = MemoryLocation::get(LI);
          Replaced = any_of(CallerLoopWrites, [&](Instruction *W) {
            return isModSet(AA->getModRefInfo(W, Loc));
          });
        }
        if (Replaced) {
          Tainted.insert(LI);
          LLVM_DEBUG(dbgs() << "  [CalleeSlice] Load reads a location a "
                               "write may replace: "
                            << *I << "\n");
        }
        continue;
      }
      if (FromTainted)
        Tainted.insert(I);
    }
  }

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

/// Move an induction value \p IV on by \p Off, a whole number of iterations'
/// worth of its step: `IV + Off`.
///
/// An integer induction variable counts in whatever unit the loop counts in, so
/// the move is an add. A pointer one is stepped by SCEV in bytes -- the step of
/// a pointer recurrence is the byte offset between successive iterations -- so
/// the move is a byte GEP, and the offsets this pass computes from
/// IndirectAccessInfo::Step are already in those units.
///
/// The GEP is deliberately not `inbounds`. The addresses built here are held
/// inside the object by the clamp around them rather than by the GEP, and the
/// two operands the clamp compares are allowed to be outside it -- see
/// retreatIV -- which inbounds would make poison.
///
/// \p Off is a value rather than a number because a loop may step by an amount
/// it only learns at run time; it is loop-invariant in that case and the caller
/// has already materialised it outside the loop, so this emits the same one
/// instruction either way.
static Value *advanceIV(Value *IV, Value *Off, IRBuilder<> &Builder,
                        const Twine &Name) {
  if (IV->getType()->isPointerTy())
    return Builder.CreateGEP(Builder.getInt8Ty(), IV, Off, Name);
  return Builder.CreateAdd(IV, Off, Name);
}

static Value *advanceIV(Value *IV, int64_t Off, IRBuilder<> &Builder,
                        const Twine &Name) {
  Value *OffV = IV->getType()->isPointerTy()
                    ? Builder.getInt64(Off)
                    : ConstantInt::getSigned(IV->getType(), Off);
  return advanceIV(IV, OffV, Builder, Name);
}

/// The same move backwards: `V - Off`.
///
/// This is what walks a loop's end value back to the last induction value it
/// actually reaches, and the clamp's limit back from that bound by the advance,
/// so the result may well be an address before the object -- it is compared
/// against and never read. Kept beside advanceIV rather than folded into it by
/// negating the offset, so that each stays the operation it reads as.
static Value *retreatIV(Value *V, Value *Off, IRBuilder<> &Builder,
                        const Twine &Name) {
  if (V->getType()->isPointerTy())
    return Builder.CreateGEP(Builder.getInt8Ty(), V, Builder.CreateNeg(Off),
                             Name);
  return Builder.CreateSub(V, Off, Name);
}

static Value *retreatIV(Value *V, int64_t Off, IRBuilder<> &Builder,
                        const Twine &Name) {
  Value *OffV = V->getType()->isPointerTy()
                    ? Builder.getInt64(Off)
                    : ConstantInt::getSigned(V->getType(), Off);
  return retreatIV(V, OffV, Builder, Name);
}

// Rebuild, at the loop header, the caller's computation of \p V from the
// induction variable, with \p SafeIV standing in for the IV. Returns the
// rebuilt value, \p V itself when it is already available at the header, or
// null when the computation cannot be reproduced there.
//
// Instructions already dominating the insertion point are reused rather than
// cloned. Anything else is cloned, which means it runs on an IV that is ahead
// of the current iteration, so the clone must not be able to change the
// program's state or fault: calls, stores, non-simple loads and PHIs (which
// would need their predecessors rewritten) are all refused. A load in the chain
// is fine because SafeIV is clamped to the loop bound, but a load whose address
// came out of a load the advanced induction variable reached is not -- that
// address is a speculatively read value with no bound on it at all. A cloned
// load the induction variable does not reach reads where the original reads and
// returns the same value, so it starts no such chain.
/// Build `IV + Offset`, clamped to \p Bound -- the last induction value the
/// loop reaches.
///
/// The comparison is on the induction variable rather than on the advanced
/// value, because the advance can wrap: a 32-bit induction variable near its
/// maximum plus a distance of fifty. A wrapped value compares as far below the
/// bound, so a clamp that tested it would pass it through and the slice would
/// read from before the array. `Bound - Offset` cannot wrap in turn -- both are
/// within the range the loop's own exit comparison already holds them in -- and
/// is loop-invariant, so it leaves the loop body no more expensive.
///
/// A pointer induction variable is compared unsigned. Signed comparison would
/// order two addresses by the sign bit, which for a pointer is part of the
/// address rather than a sign, and an object straddling that boundary would
/// have its clamp inverted.
static Value *clampAdvancedIV(Value *IV, Value *Offset, Value *Bound,
                              bool PositiveStep, IRBuilder<> &Builder) {
  Value *Advanced = advanceIV(IV, Offset, Builder, "iv_advanced");
  Value *Limit = retreatIV(Bound, Offset, Builder, "iv_limit");
  CmpInst::Predicate Pred =
      IV->getType()->isPointerTy()
          ? (PositiveStep ? CmpInst::ICMP_ULE : CmpInst::ICMP_UGE)
          : (PositiveStep ? CmpInst::ICMP_SLE : CmpInst::ICMP_SGE);
  Value *Cmp = Builder.CreateICmp(Pred, IV, Limit, "bound_check");
  return Builder.CreateSelect(Cmp, Advanced, Bound, "safe_iv");
}

static Value *clampAdvancedIV(Value *IV, int64_t Offset, Value *Bound,
                              bool PositiveStep, IRBuilder<> &Builder) {
  Value *OffV = IV->getType()->isPointerTy()
                    ? Builder.getInt64(Offset)
                    : ConstantInt::getSigned(IV->getType(), Offset);
  return clampAdvancedIV(IV, OffV, Bound, PositiveStep, Builder);
}

/// The same clamp for a loop whose step has no sign until it runs.
///
/// \p StepIsNegative is that sign as a loop-invariant `i1`, computed once
/// wherever \p Offset was. Rather than choose between two predicates, the one
/// predicate is emitted and its result turned round when the step runs
/// backwards -- one `xor` against a value the loop does not recompute, instead
/// of a second comparison.
///
/// \p NegOffset is `-Offset`, built where \p Offset was, so that the limit is
/// one instruction here exactly as it is in the constant-step clamp: a pointer
/// walked back by a run-time offset would otherwise negate it every iteration.
/// The whole cost of this form over that one is therefore the single `xor`.
///
/// The turn is exact and not an approximation. Backwards, the clamp wants
/// `IV >= Limit`, while `!(IV <= Limit)` is `IV > Limit`; the two differ only
/// at `IV == Limit`, and there `Advanced == IV + Offset == Limit + Offset ==
/// Bound`, so the select returns the same value on either arm. The cheaper
/// form is therefore the correct one.
static Value *clampAdvancedIVRuntimeDir(Value *IV, Value *Offset,
                                        Value *NegOffset, Value *Bound,
                                        Value *StepIsNegative,
                                        IRBuilder<> &Builder) {
  Value *Advanced = advanceIV(IV, Offset, Builder, "iv_advanced");
  Value *Limit = advanceIV(Bound, NegOffset, Builder, "iv_limit");
  Value *Cmp = Builder.CreateICmp(
      IV->getType()->isPointerTy() ? CmpInst::ICMP_ULE : CmpInst::ICMP_SLE, IV,
      Limit, "bound_check");
  Value *Dir = Builder.CreateXor(Cmp, StepIsNegative, "bound_dir");
  return Builder.CreateSelect(Dir, Advanced, Bound, "safe_iv");
}

Value *UniversalDataPrefetch::cloneCallerChain(PHINode *IV, Value *SafeIV,
                                               Value *V, IRBuilder<> &Builder) {
  Instruction *InsertPt = &*Builder.GetInsertPoint();
  DenseMap<Value *, Value *> Cloned;
  SmallPtrSet<Value *, 16> Advanced{IV};
  SmallPtrSet<Value *, 16> Speculative;
  SmallVector<Instruction *, 8> Inserted;
  Cloned[IV] = SafeIV;
  bool Failed = false;

  std::function<Value *(Value *)> Rebuild = [&](Value *Cur) -> Value * {
    if (Failed)
      return nullptr;
    if (Value *Known = Cloned.lookup(Cur))
      return Known;
    auto *I = dyn_cast<Instruction>(Cur);
    if (!I || DT->dominates(I, InsertPt))
      return Cur;
    auto *LI = dyn_cast<LoadInst>(I);
    if (isa<PHINode>(I) || isa<CallBase>(I) || I->mayHaveSideEffects() ||
        I->mayWriteToMemory() || (LI && !LI->isSimple()) ||
        Inserted.size() >= PrefetchPartialInlineThreshold) {
      LLVM_DEBUG(dbgs() << "  [PartialInline] Cannot rebuild caller chain at: "
                        << *I << "\n");
      Failed = true;
      return nullptr;
    }

    Instruction *Clone = I->clone();
    // The clone runs on values from an iteration the loop has not reached, so
    // what the original could assume about its operands no longer holds.
    // Keeping UB-implying metadata (e.g. !invariant.group on vtable loads) or
    // poison-generating flags (nsw/nuw) would let a later pass fold the clone
    // to poison or wrongly equate it with the original load, causing
    // miscompilation.
    Clone->dropUBImplyingAttrsAndMetadata();
    Clone->dropPoisonGeneratingFlags();
    bool FromAdvanced = false, FromSpeculative = false;
    for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
      Value *Op = I->getOperand(OpIdx);
      Value *New = Rebuild(Op);
      if (Failed) {
        Clone->deleteValue();
        return nullptr;
      }
      FromAdvanced |= Advanced.contains(Op);
      FromSpeculative |= Speculative.contains(Op);
      Clone->setOperand(OpIdx, New);
    }
    if (LI && FromSpeculative) {
      LLVM_DEBUG(dbgs() << "  [PartialInline] Second-level load in caller "
                           "chain: "
                        << *I << "\n");
      Failed = true;
      Clone->deleteValue();
      return nullptr;
    }
    if (LI) {
      if (FromAdvanced)
        Speculative.insert(I);
    } else {
      if (FromAdvanced)
        Advanced.insert(I);
      if (FromSpeculative)
        Speculative.insert(I);
    }

    Clone->setDebugLoc(DebugLoc());
    Builder.Insert(Clone, I->getName() + ".pref");
    Inserted.push_back(Clone);
    Cloned[I] = Clone;
    LLVM_DEBUG(dbgs() << "  Cloned caller chain: " << *Clone << "\n");
    return Clone;
  };

  Value *Result = Rebuild(V);
  if (Failed) {
    for (Instruction *Clone : reverse(Inserted))
      Clone->eraseFromParent();
    return nullptr;
  }
  return Result;
}

bool UniversalDataPrefetch::generatePartialInlinePrefetch(
    PrefetchCandidate &C, const PlacementDecision::CalleeSliceData &Info,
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
  Instruction *InsertPt = C.CallSite;
  if (L) {
    // Layer 2: insert in loop header
    BasicBlock *Header = L->getHeader();
    InsertPt = &*Header->getFirstInsertionPt();
    Builder.SetInsertPoint(InsertPt);
    // Check that the call arguments the clone needs dominate the loop header.
    // Arguments computed in if-then blocks, or anywhere else in the loop body,
    // don't dominate the header. Only the arguments the clone takes as they
    // stand are checked -- not the IVArg, which is replaced by the offset IV
    // rebuilt at the header.
    SmallSet<unsigned, 8> SliceArgNos;
    collectSliceArgNos(Callee, C.Load, Info, SliceArgNos);
    for (unsigned ArgNo : SliceArgNos) {
      if (Info.IVArg && Callee->getArg(ArgNo) == Info.IVArg)
        continue;
      Value *ActualArg = C.CallSite->getArgOperand(ArgNo);
      if (auto *ArgInst = dyn_cast<Instruction>(ActualArg)) {
        if (!DT->dominates(ArgInst, InsertPt)) {
          LLVM_DEBUG(dbgs() << "  [PartialInline] Arg " << ArgNo
                            << " does not dominate header, skipping\n");
          PREFETCH_SKIP(NumSkippedSafety);
          return false;
        }
      }
    }
    // The clone runs in the header on every iteration, reading what the call
    // would read D iterations on. That is only an address the program reads
    // if the call is made on every iteration that goes around: a call behind
    // a test in the loop -- `if (p) get(p)` -- is made only where the test
    // says the argument is good, and the clone runs where it says nothing.
    // Dominating the latch is the question, and not must-execute. That one
    // asks SimpleLoopSafetyInfo, which for a call in the header requires the
    // whole header -- the call included, and whatever follows it -- to be
    // sure to return unless the call is the first instruction after the
    // PHIs, and for a call anywhere else requires it of every block in the
    // loop. A callee function-attrs could not prove `willreturn` for -- one
    // with a loop it cannot bound, or any callee in the lit suite -- was
    // refused on a loop where nothing is conditional at all.
    BasicBlock *Latch = L->getLoopLatch();
    if (!Latch || !DT->dominates(C.CallSite->getParent(), Latch)) {
      LLVM_DEBUG(dbgs() << "  [PartialInline] Call site not made on every "
                           "iteration of the loop, skipping\n");
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }
  } else {
    // Direction A: insert before call site.
    // Check that all call arguments dominate the insertion point.
    // If not (e.g., arguments computed in an if-then block), skip —
    // the cloned instructions would reference undefined values.
    for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
      Value *ActualArg = C.CallSite->getArgOperand(ArgNo);
      if (auto *ArgInst = dyn_cast<Instruction>(ActualArg)) {
        if (!DT->dominates(ArgInst, InsertPt)) {
          LLVM_DEBUG(dbgs() << "  [PartialInline] Arg " << ArgNo
                            << " does not dominate call site, skipping\n");
          PREFETCH_SKIP(NumSkippedSafety);
          return false;
        }
      }
    }
  }

  // Build VMap: callee args → caller values
  DenseMap<const Value *, Value *> VMap;

  for (unsigned ArgNo = 0; ArgNo < Callee->arg_size(); ++ArgNo) {
    Argument *Arg = Callee->getArg(ArgNo);
    Value *ActualArg = C.CallSite->getArgOperand(ArgNo);

    if (Info.IVArg && Arg == Info.IVArg && L && Distance > 0) {
      // Layer 2: the callee reads an address derived from the caller's
      // induction variable, either because the argument is the IV itself or
      // because the caller computes it from the IV (pos = a[iv] & mask). The
      // clone has to be driven from an IV advanced by the prefetch distance,
      // and whatever the caller does to turn the IV into the argument has to be
      // redone on top of the advanced value.
      //
      // Every bail-out below abandons the candidate rather than falling back to
      // passing the unmodified argument: the clone would then compute the exact
      // address the demand load is about to use, i.e. a zero-distance prefetch
      // that costs instructions and hides nothing.
      PHINode *IV = findInductionVariable(L, *SE);
      if (!IV)
        return false;

      // Get loop bounds for boundary check
      auto LoopLB = findLoopBounds(L, *SE);
      if (!LoopLB)
        return false;
      Value *EndVal = &LoopLB->getFinalIVValue();
      Value *StepVal = LoopLB->getStepValue();

      // Compute advanced IV: iv + Distance * step
      Type *IVTy = IV->getType();
      if (!IVTy->isIntegerTy())
        return false;

      // Get SCEV step
      const SCEV *StepSCEV = SE->getSCEV(StepVal);
      const auto *ConstStep = dyn_cast<SCEVConstant>(StepSCEV);
      if (!ConstStep)
        return false;
      int64_t Step = ConstStep->getAPInt().getSExtValue();
      bool PositiveStep = Step > 0;
      if (!PositiveStep)
        Step = -Step;

      int64_t OffsetVal =
          PositiveStep ? (int64_t)Distance * Step : -(int64_t)Distance * Step;
      Instruction *HeaderPt = &*Builder.GetInsertPoint();
      // The cloned code may contain loads, so the clamp is mandatory and the
      // end value has to be available where the clamp is built. Preferably it
      // is computed once before the loop; failing that it is rebuilt at the
      // header from the values the previous iteration handed over, which is the
      // only way to clamp against a bound the body recomputes -- a loop over a
      // container whose size a call in the body may have changed. This is the
      // same fallback the Direction B path takes.
      if (!canUseLoopEndValue(L, EndVal)) {
        EndVal = rebuildAtHeader(L, EndVal, &Builder, HeaderPt);
        if (!EndVal)
          return false;
      }
      if (!DT->dominates(EndVal, HeaderPt))
        return false;
      Constant *StepC = ConstantInt::getSigned(IVTy, Step);
      Value *Bound = PositiveStep
                         ? Builder.CreateSub(EndVal, StepC, "loop_bound")
                         : Builder.CreateAdd(EndVal, StepC, "loop_bound");
      Value *SafeIV =
          clampAdvancedIV(IV, OffsetVal, Bound, PositiveStep, Builder);

      Value *MappedVal = cloneCallerChain(IV, SafeIV, ActualArg, Builder);
      if (!MappedVal || MappedVal == ActualArg)
        return false;

      // If the original call argument was a truncation of the IV,
      // apply the same truncation to the offset IV
      Type *ArgTy = Arg->getType();
      if (ArgTy != MappedVal->getType() && ArgTy->isIntegerTy() &&
          MappedVal->getType()->isIntegerTy()) {
        unsigned ArgBits = ArgTy->getIntegerBitWidth();
        unsigned ValBits = MappedVal->getType()->getIntegerBitWidth();
        if (ArgBits < ValBits)
          MappedVal = Builder.CreateTrunc(MappedVal, ArgTy, "iv_trunc");
        else if (ArgBits > ValBits)
          MappedVal = Builder.CreateZExt(MappedVal, ArgTy, "iv_zext");
      }

      VMap[Arg] = MappedVal;
      LLVM_DEBUG(dbgs() << "  IV offset: " << *MappedVal << "\n");
    } else {
      VMap[Arg] = ActualArg;
    }
  }

  Value *OrigPtr =
      Info.resolve(C.Load->getPointerOperand()->stripPointerCasts());
  SmallVector<Value *, 4> Arms;
  if (Info.MergedAddr)
    Arms = distinctIncoming(Info.MergedAddr);
  unsigned NumArms = Info.armCount(PrefetchProbePositions);
  unsigned Emitted = 0;

  for (unsigned Arm = 0; Arm != NumArms; ++Arm) {
    // The argument mappings are the same for every arm -- the advanced index
    // and everything rebuilt on it is computed once -- so each arm starts from
    // them and only the slice below is cloned again.
    DenseMap<const Value *, Value *> ArmMap = VMap;
    Value *ClonedPtr = nullptr;

    // Everything this arm builds lands immediately above the insertion point,
    // so an arm that turns out not to name a prefetchable address can be taken
    // back out by erasing down to whatever stood there when it started. Later
    // clones use earlier ones, so erasing newest first leaves no live use
    // behind.
    Instruction *ArmBefore = &*Builder.GetInsertPoint();
    Instruction *ArmAnchor = ArmBefore->getPrevNode();
    auto dropArm = [&] {
      while (Instruction *Dead = ArmBefore->getPrevNode()) {
        if (Dead == ArmAnchor)
          break;
        Dead->eraseFromParent();
      }
    };

    for (auto *I : Info.Slice) {
      // See analyzeCalleeSlice: the values this merges are all addresses the
      // callee reads on some path. This clone takes one of them; the others get
      // clones of their own.
      if (auto *PN = dyn_cast<PHINode>(I)) {
        Value *Taken = Info.resolve(
            PN == Info.MergedAddr ? Arms[Arm] : PN->getIncomingValue(0));
        auto It = ArmMap.find(Taken);
        ArmMap[I] = It != ArmMap.end() ? It->second : Taken;
        if (I == OrigPtr)
          ClonedPtr = ArmMap[I];
        continue;
      }

      Instruction *Clone = I->clone();
      Clone->setDebugLoc(DebugLoc());
      // The clone runs speculatively on an advanced IV, so the original
      // instruction's UB-implying metadata (e.g. !invariant.group on vtable
      // loads, !tbaa, !noalias) and poison-generating flags (nsw/nuw/exact)
      // no longer hold. Dropping them prevents later passes from folding the
      // clone to poison or wrongly equating a cloned vtable load with the
      // original one (which reads from a different object).
      Clone->dropUBImplyingAttrsAndMetadata();
      Clone->dropPoisonGeneratingFlags();

      for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx) {
        Value *Op = Info.resolve(Clone->getOperand(OpIdx));
        auto It = ArmMap.find(Op);
        Clone->setOperand(OpIdx, It != ArmMap.end() ? It->second : Op);
      }

      // A load the callee only reaches under a branch comes out as the
      // sequence that answers zero rather than raising.
      if (Info.NonFaultingLoads.count(I)) {
        auto *LoadClone = cast<LoadInst>(Clone);
        Value *V = emitNonFaultingLoad(LoadClone->getPointerOperand(),
                                       LoadClone->getType(), Builder,
                                       I->getName() + ".nf", EmittedFFR);
        LoadClone->deleteValue();
        ArmMap[I] = V;
        if (I == OrigPtr)
          ClonedPtr = V;
        LLVM_DEBUG(dbgs() << "  Non-faulting load: " << *V << "\n");
        continue;
      }

      Builder.Insert(Clone, I->getName() + ".pref");
      ArmMap[I] = Clone;

      if (I == OrigPtr)
        ClonedPtr = Clone;

      LLVM_DEBUG(dbgs() << "  Cloned: " << *Clone << "\n");
    }

    if (!ClonedPtr) {
      auto It = ArmMap.find(OrigPtr);
      ClonedPtr = It != ArmMap.end() ? It->second : OrigPtr;
    }
    if (!ClonedPtr->getType()->isPointerTy()) {
      LLVM_DEBUG(dbgs() << "  Prefetch address is not a pointer: " << *ClonedPtr
                        << "\n");
      dropArm();
      continue;
    }

    // An arm can resolve to a constant the callee never reads. The caller may
    // pass null for the pointer this merge stands for, and the callee reaches
    // the load only where the merged pointer is non-null -- so on the path this
    // arm describes, the load does not happen at all. What the arm names is
    // then a fixed low address, asked for on every iteration and never the line
    // any load wants. A global is the one constant that does name an object.
    Value *AddrObj = getUnderlyingObject(ClonedPtr);
    if (isa<Constant>(AddrObj) && !isa<GlobalValue>(AddrObj)) {
      LLVM_DEBUG(dbgs() << "  Prefetch address names no object: " << *ClonedPtr
                        << "\n");
      PREFETCH_SKIP(NumSkippedSafety);
      dropArm();
      continue;
    }

    // The address is not always a value this clone built: an arm the slice
    // forwards straight through leaves the caller's own value standing, and
    // the loop case issues its prefetch at the header, which a value the body
    // computes above the call does not reach. The checks above cover the
    // arguments; this covers everything else that can arrive unmapped, a
    // callee value nothing stood in for included.
    auto ReachesInsertPt = [&](Value *V) {
      if (auto *I = dyn_cast<Instruction>(V))
        return I->getFunction() == &F && DT->dominates(I, InsertPt);
      if (auto *A = dyn_cast<Argument>(V))
        return A->getParent() == &F;
      return true;
    };
    if (!ReachesInsertPt(ClonedPtr)) {
      LLVM_DEBUG(dbgs() << "  Prefetch address does not reach the insertion "
                           "point: "
                        << *ClonedPtr << "\n");
      PREFETCH_SKIP(NumSkippedSafety);
      dropArm();
      continue;
    }

    Value *PrefetchAddr = Builder.CreatePointerBitCastOrAddrSpaceCast(
        ClonedPtr, Builder.getPtrTy());
    CallInst *PrefetchCI = emitPrefetch(Builder, PrefetchAddr, &C.Profile);
    ++Emitted;

    if (L)
      ++NumPrefetchesDirB;
    else
      ++NumPrefetchesDirA;

    LLVM_DEBUG(dbgs() << "  Inserted prefetch: " << *PrefetchCI << "\n");
  }

  if (Emitted == 0)
    return false;
  ++NumPartialInlined;

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "PartialInlined", C.CallSite)
            << "Partially inlined address slice from "
            << ore::NV("Callee", Callee->getName()) << " and inserted prefetch"
            << (L ? " (loop)" : " (call-chain)"));

  return true;
}

// ============================================================================
// Indirect access analysis: analyze use-def chain for b[a[i]] patterns
// ============================================================================

// The address slice is cloned into a single block, so a PHI in it has nowhere
// to put its incoming edges. That is not a reason to give up on the load: a PHI
// merging arms is a value the terminator deciding between them selects, and a
// chain of selects computes the same value in one block. SimplifyCFG leaves
// these behind whenever an arm costs more than an instruction or two, so an
// index computed under an `if` or a `switch` reaches this pass as a PHI rather
// than as the selects it is equivalent to.
//
// The rewrite is only sound where the terminator that decides which arm ran is
// the one immediately dominating the join. Anything else -- a merge of paths
// from different branches, a loop-carried PHI -- would need the paths'
// conditions reconstructed, which is a different problem.
/// Match a header PHI that carries a value across the back edge, and hand back
/// the value it carries.
///
/// This is the general form of hoisting over the back edge, of which advancing
/// an induction variable in closed form is the special case: the value on the
/// next iteration is not an expression of this one, it is whatever the loop
/// body computes, so what the clone needs is that body computation rather than
/// the PHI. The one shape that does not yield to it is a value that feeds
/// itself -- a recurrence, where reaching iteration i+D means walking D steps
/// and each step is the memory access the prefetch exists to get ahead of.
static bool matchCarriedPhi(PHINode *PN, const Loop *L, Value *&Carried) {
  if (PN->getParent() != L->getHeader() || PN->getNumIncomingValues() != 2)
    return false;
  BasicBlock *Latch = L->getLoopLatch();
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Latch || !Preheader || PN->getBasicBlockIndex(Latch) < 0 ||
      PN->getBasicBlockIndex(Preheader) < 0)
    return false;

  auto *FromLatch = dyn_cast<Instruction>(PN->getIncomingValueForBlock(Latch));
  if (!FromLatch || !L->contains(FromLatch->getParent()))
    return false;

  // A value the PHI reaches is a recurrence.
  SmallVector<Instruction *, 8> Worklist{FromLatch};
  SmallPtrSet<Instruction *, 8> Seen{FromLatch};
  while (!Worklist.empty()) {
    Instruction *I = Worklist.pop_back_val();
    if (I == PN)
      return false;
    for (Value *Op : I->operands())
      if (auto *OpInst = dyn_cast<Instruction>(Op))
        if (L->contains(OpInst->getParent()) && Seen.insert(OpInst).second)
          Worklist.push_back(OpInst);
  }

  Carried = FromLatch;
  return true;
}

/// The shape matchCarriedPhi refuses and this one takes: a header PHI whose
/// carried value is the target load's own result fed back through the back
/// edge, so that the load's value this iteration is its index the next. That
/// is a hash-chain slot, a probe sequence, a linked walk -- the loop's real
/// work is the chain, and the prefetch that helps it is not an address
/// computed further ahead but the same load run one step earlier, with the
/// prefetch it issues covering the copy's own next step.
///
/// Everything on the path from the carried value back to the PHI has to be a
/// projection of the load's result into the load's own address -- a zext or
/// trunc, an `and` whose other operand is loop-invariant (the mask is what
/// keeps the index inside the table), a GEP on a loop-invariant base whose
/// only loop-varying index is on this path. Anything else -- a second load,
/// a call, a division, another PHI -- and the step is not a projection, so
/// neither the copy nor its prefetch address can be built from it, and the
/// candidate goes.
static bool matchChainPhi(PHINode *PN, const Loop *L, LoadInst *TargetLoad) {
  if (PN->getParent() != L->getHeader() || PN->getNumIncomingValues() != 2)
    return false;
  BasicBlock *Latch = L->getLoopLatch();
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Latch || !Preheader || PN->getBasicBlockIndex(Latch) < 0 ||
      PN->getBasicBlockIndex(Preheader) < 0)
    return false;

  auto *FromLatch = dyn_cast<Instruction>(PN->getIncomingValueForBlock(Latch));
  if (!FromLatch || !L->contains(FromLatch->getParent()))
    return false;

  // Walk from the carried value back to the PHI, admitting only projections.
  // The walk is over the same operand edges matchCarriedPhi's recurrence walk
  // takes; here what it meets decides whether the recurrence is the chain
  // rather than whether there is one.
  SmallVector<Instruction *, 8> Worklist{FromLatch};
  SmallPtrSet<Instruction *, 8> Seen{FromLatch};
  bool ReachedLoad = false;
  while (!Worklist.empty()) {
    Instruction *I = Worklist.pop_back_val();
    if (I == PN)
      continue;
    if (I == TargetLoad) {
      ReachedLoad = true;
      for (Value *Op : I->operands())
        if (auto *OpInst = dyn_cast<Instruction>(Op))
          if (L->contains(OpInst->getParent()) && Seen.insert(OpInst).second)
            Worklist.push_back(OpInst);
      continue;
    }
    // A zext/sext/trunc only changes the width of what came before it, and
    // an inttoptr only reinterprets the bits of one: the RCU idiom packs a
    // pointer into an integer, the walk loads it as an integer, and the cast
    // hands the same bits to the next access as a pointer. Nothing is
    // computed on the way, so it is a projection like the width casts are.
    if (isa<ZExtInst>(I) || isa<SExtInst>(I) || isa<TruncInst>(I) ||
        isa<IntToPtrInst>(I)) {
    } else if (auto *BO = dyn_cast<BinaryOperator>(I)) {
      // The mask. The operand not on the chain has to be loop-invariant, and
      // the other one is what the walk continues along -- which the operand
      // loop below does without caring which is which, so long as exactly one
      // of them is in-loop and the other is not.
      if (BO->getOpcode() != Instruction::And) {
        return false;
      }
      unsigned InLoop = 0;
      for (Value *Op : BO->operands())
        if (auto *OpInst = dyn_cast<Instruction>(Op))
          if (L->contains(OpInst->getParent()) && !Seen.count(OpInst))
            InLoop++;
      // A mask both of whose operands are in the loop is not a projection.
      // Both outside is fine -- it is a second, invariant operand the outer
      // walk will have visited on its own terms.
      if (InLoop > 1) {
        return false;
      }
    } else if (auto *GEP = dyn_cast<GetElementPtrInst>(I)) {
      // The base has to be loop-invariant: it is the table the chain walks,
      // and an address that moves with the iteration is not a projection of
      // the chain value.
      auto *Base = dyn_cast<Instruction>(GEP->getPointerOperand());
      // The one in-loop base that is still a projection is the chain PHI
      // itself: a bare pointer walk's address is the chain value stepped by
      // a constant offset, and the copy is what produces that value.
      if (Base && Base != PN && L->contains(Base->getParent()) &&
          !Seen.count(Base)) {
        return false;
      }
    } else {
      // Anything else -- a second load, a store, a call, a division, another
      // PHI -- is work the copy would have to do, not a projection it can
      // redo on the value the copy itself loaded.
      return false;
    }
    for (Value *Op : I->operands())
      if (auto *OpInst = dyn_cast<Instruction>(Op))
        if (L->contains(OpInst->getParent()) && Seen.insert(OpInst).second)
          Worklist.push_back(OpInst);
  }

  // The PHI has to be reached -- the feedback edge is what makes the load's
  // value the next index -- and it has to be reached through the target
  // load, or the recurrence runs through some other value and this is a
  // projection of something the copy cannot produce.
  return ReachedLoad;
}

bool UniversalDataPrefetch::buildPhiSelectRecipe(
    PHINode *PN, Loop *L, IndirectAccessInfo::SelectRecipe &R) {
  if (PN->getNumIncomingValues() < 2)
    return false;
  if (L->getHeader() == PN->getParent())
    return false;

  DomTreeNode *Node = DT->getNode(PN->getParent());
  if (!Node || !Node->getIDom())
    return false;
  BasicBlock *IDom = Node->getIDom()->getBlock();
  if (!L->contains(IDom))
    return false;

  // The deciding terminator's successors, each with the value of the operand it
  // is reached on. The last is what the chain falls through to and needs none.
  SmallVector<std::pair<BasicBlock *, Constant *>, 4> Edges;
  if (auto *BI = dyn_cast<BranchInst>(IDom->getTerminator())) {
    if (!BI->isConditional())
      return false;
    R.Cond = BI->getCondition();
    Edges.push_back(
        {BI->getSuccessor(0), ConstantInt::getTrue(BI->getContext())});
    Edges.push_back({BI->getSuccessor(1), nullptr});
  } else if (auto *SI = dyn_cast<SwitchInst>(IDom->getTerminator())) {
    R.Cond = SI->getCondition();
    for (auto Case : SI->cases())
      Edges.push_back({Case.getCaseSuccessor(), Case.getCaseValue()});
    Edges.push_back({SI->getDefaultDest(), nullptr});
  } else {
    return false;
  }

  // A successor reached on more than one value would need those values or-ed
  // together to decide it, which is more code than testing one at a time.
  SmallPtrSet<BasicBlock *, 4> Seen;
  for (auto &E : Edges)
    if (!Seen.insert(E.first).second)
      return false;

  SmallVector<bool, 4> Covered(PN->getNumIncomingValues(), false);
  for (auto &E : Edges) {
    BasicBlockEdge Edge(IDom, E.first);
    Value *Val = nullptr;
    for (unsigned I = 0, N = PN->getNumIncomingValues(); I != N; ++I) {
      if (!DT->dominates(Edge, PN->getIncomingBlock(I)))
        continue;
      // Two paths off one arm carrying different values means a further branch
      // inside it whose own join was never made, so this PHI is not the merge
      // of the arms it looks like.
      if (Val && Val != PN->getIncomingValue(I))
        return false;
      Val = PN->getIncomingValue(I);
      Covered[I] = true;
    }
    // An arm that does not reach the join says nothing about the value here:
    // control arriving means it was not the arm taken, so it leaves the chain.
    if (Val)
      R.Arms.push_back({E.second, Val});
  }

  // An incoming edge under none of the arms is one reachable whichever arm ran,
  // which the chain has no way to express.
  if (R.Arms.size() < 2 || !all_of(Covered, [](bool C) { return C; }))
    return false;

  return true;
}

/// The i1 deciding \p A, given the value \p Cond the deciding terminator tests.
/// A condition compared against true is that condition, which is what keeps a
/// two-armed branch at the one select it always needed.
static Value *armPredicate(IRBuilder<> &Builder, Value *Cond,
                           const IndirectAccessInfo::SelectRecipe::Arm &A,
                           const Twine &Name) {
  if (Cond->getType()->isIntegerTy(1) && A.Case->isOneValue())
    return Cond;
  return Builder.CreateICmpEQ(Cond, A.Case, Name);
}

/// Whether \p I is a division the clone can be made to run without trapping by
/// substituting its divisor. Integer division traps on a zero divisor, and
/// signed division traps a second time on the most negative dividend over -1;
/// both are ruled out by one select. A division already known not to trap --
/// one whose divisor is a safe constant -- is left as it is.
static bool isSanitizableDivision(const Instruction *I) {
  switch (I->getOpcode()) {
  case Instruction::SDiv:
  case Instruction::UDiv:
  case Instruction::SRem:
  case Instruction::URem:
    return !isSafeToSpeculativelyExecute(I);
  default:
    return false;
  }
}

/// Whether \p LI's address is held inside \p B by what computes it. A hash
/// table's index is the hash and-ed with the table's size less one, and that
/// mask is what keeps the read inside the table however the hash comes out.
/// Where it is a constant, the clamp a bound would add is a subtract, a compare
/// and a select that can never change the address, so it is not added.
static bool maskKeepsAddressInBound(const LoadInst *LI, const DataLayout &DL,
                                    const IndirectAccessInfo::PointerBound &B) {
  const auto *GEP = dyn_cast<GEPOperator>(LI->getPointerOperand());
  if (!GEP || getUnderlyingObject(GEP->getPointerOperand()) != B.Base)
    return false;

  unsigned BitWidth = DL.getIndexTypeSizeInBits(GEP->getType());
  APInt ConstOffset(BitWidth, 0);
  SmallMapVector<Value *, APInt, 4> VarOffsets;
  if (!GEP->collectOffset(DL, BitWidth, VarOffsets, ConstOffset))
    return false;

  bool Overflow = false;
  APInt Max = ConstOffset;
  for (const auto &VO : VarOffsets) {
    const APInt *Mask;
    if (!match(VO.first, m_And(m_Value(), m_APInt(Mask))))
      return false;
    APInt Span = Mask->zextOrTrunc(BitWidth).umul_ov(VO.second, Overflow);
    if (Overflow)
      return false;
    Max = Max.uadd_ov(Span, Overflow);
    if (Overflow)
      return false;
  }
  return Max.ule(B.MaxOffset);
}

/// Find an object \p LI's address can be held inside of. A load run ahead of
/// the loop is safe if its address cannot leave an object that is mapped for
/// its whole extent whatever the loop does, which a global definition and an
/// alloca both are; a heap pointer is not, since nothing here rules out its
/// having been freed. Returns the highest offset from the base at which a load
/// of this size still fits.
static bool findPointerBound(const LoadInst *LI, const DataLayout &DL,
                             IndirectAccessInfo::PointerBound &B) {
  if (LI->isVolatile() || LI->isAtomic())
    return false;
  Value *Ptr = const_cast<Value *>(LI->getPointerOperand());
  Value *Base = getUnderlyingObject(Ptr);
  if (Base->getType()->getPointerAddressSpace() !=
      Ptr->getType()->getPointerAddressSpace())
    return false;

  uint64_t ObjSize;
  if (auto *GV = dyn_cast<GlobalVariable>(Base)) {
    if (!GV->hasDefinitiveInitializer() || GV->isThreadLocal())
      return false;
    ObjSize = DL.getTypeAllocSize(GV->getValueType());
  } else if (auto *AI = dyn_cast<AllocaInst>(Base)) {
    std::optional<TypeSize> Sz = AI->getAllocationSize(DL);
    if (!Sz || Sz->isScalable())
      return false;
    ObjSize = Sz->getFixedValue();
  } else {
    return false;
  }

  TypeSize LoadSize = DL.getTypeStoreSize(LI->getType());
  if (LoadSize.isScalable() || LoadSize.getFixedValue() > ObjSize)
    return false;

  B = {Base, ObjSize - LoadSize.getFixedValue()};
  return true;
}

/// Whether anything in \p F depends on the state of the first-fault register,
/// discounting the sequences in \p Emitted, which this pass put there itself.
/// Nothing here reads FFR, but setting it before each non-faulting load
/// destroys what a first-faulting sequence elsewhere in the function was about
/// to read out of it. That is a statement about somebody else's sequence. The
/// pass's own is a setffr and the ldnf1 immediately behind it, with no read of
/// the register anywhere between or after, so a second one of those sets the
/// register for itself and takes nothing away from the first. Counting them
/// here made the tier available to whichever candidate the ranking happened to
/// reach first and to no other in the same function -- see
/// docs/superpowers/specs/2026-09-23-ffr-self-block-design.md.
static bool
functionUsesFFR(const Function &F,
                const SmallPtrSetImpl<const Instruction *> &Emitted) {
  for (const Instruction &I : instructions(F)) {
    const auto *CB = dyn_cast<CallBase>(&I);
    if (!CB)
      continue;
    // Inline asm is opaque and may name FFR directly.
    if (CB->isInlineAsm())
      return true;
    if (Emitted.contains(CB))
      continue;
    switch (CB->getIntrinsicID()) {
    case Intrinsic::aarch64_sve_setffr:
    case Intrinsic::aarch64_sve_rdffr:
    case Intrinsic::aarch64_sve_rdffr_z:
    case Intrinsic::aarch64_sve_wrffr:
    case Intrinsic::aarch64_sve_ldnf1:
    case Intrinsic::aarch64_sve_ldff1:
      return true;
    default:
      break;
    }
  }
  return false;
}

/// The constant a source's null test compares against: the null pointer, or
/// the integer zero where the pointer is inttoptr'd from an integer and the
/// test runs on the integer.
static bool isNullTestConstant(const Value *V) {
  if (isa<ConstantPointerNull>(V))
    return true;
  if (auto *CI = dyn_cast<ConstantInt>(V))
    return CI->isZero();
  return false;
}

/// The source's own null test that \p LI runs under: a conditional branch in
/// \p L, dominating the load, that compares against null a value \p LI's
/// address is built from by GEPs and casts alone, and whose non-null arm
/// dominates the load. \p Tested is set to that value. Null where there is no
/// such test.
static BranchInst *findNullGuard(const LoadInst &LI, const DominatorTree &DT,
                                 const Loop &L, Value *&Tested) {
  // Everything the load's address is built from without reading memory.
  SmallPtrSet<const Value *, 8> Chain;
  const Value *P = LI.getPointerOperand()->stripPointerCasts();
  for (;;) {
    Chain.insert(P);
    if (auto *I2P = dyn_cast<IntToPtrInst>(P)) {
      P = I2P->getOperand(0)->stripPointerCasts();
      continue;
    }
    if (auto *GEP = dyn_cast<GetElementPtrInst>(P)) {
      P = GEP->getPointerOperand()->stripPointerCasts();
      continue;
    }
    break;
  }

  const BasicBlock *LoadBB = LI.getParent();
  for (DomTreeNode *N = DT.getNode(LoadBB)->getIDom(); N; N = N->getIDom()) {
    BasicBlock *BB = N->getBlock();
    if (!L.contains(BB))
      break;
    auto *Br = dyn_cast<BranchInst>(BB->getTerminator());
    if (!Br || !Br->isConditional())
      continue;
    auto *Cmp = dyn_cast<ICmpInst>(Br->getCondition());
    if (!Cmp)
      continue;
    bool IsEq = Cmp->getPredicate() == ICmpInst::ICMP_EQ;
    bool IsNe = Cmp->getPredicate() == ICmpInst::ICMP_NE;
    if (!IsEq && !IsNe)
      continue;
    Value *Other = nullptr;
    if (isNullTestConstant(Cmp->getOperand(0)))
      Other = Cmp->getOperand(1);
    else if (isNullTestConstant(Cmp->getOperand(1)))
      Other = Cmp->getOperand(0);
    if (!Other || !Chain.count(Other))
      continue;
    BasicBlock *NonNullArm = IsNe ? Br->getSuccessor(0) : Br->getSuccessor(1);
    // The edge, not the block: a non-null arm that the null arm also reaches
    // does not keep the load from running on null.
    if (!DT.dominates(BasicBlockEdge(BB, NonNullArm), LoadBB))
      continue;
    Tested = Other;
    return Br;
  }
  return nullptr;
}

/// The chain of GEPs \p Ptr is built from, collected leaf-first, and the
/// value at its root: the first thing that is not a GEP or a cast, which is
/// the base every offset in the chain is taken from.
static Value *gepChainRoot(Value *Ptr,
                           SmallVectorImpl<GetElementPtrInst *> &Chain) {
  Value *P = Ptr->stripPointerCasts();
  while (auto *GEP = dyn_cast<GetElementPtrInst>(P)) {
    Chain.push_back(GEP);
    P = GEP->getPointerOperand()->stripPointerCasts();
  }
  return P;
}

/// A pointer the chase reads as an integer and casts back -- the RCU idiom,
/// and the atomic tower read of a skiplist -- is the same value either way,
/// so the cast is stepped through exactly as findNullGuard steps through
/// it: the bits are the pointer, and the cast computes nothing.
static Value *stripChaseCasts(Value *V) {
  for (;;) {
    V = V->stripPointerCasts();
    if (auto *I2P = dyn_cast<IntToPtrInst>(V)) {
      V = I2P->getOperand(0);
      continue;
    }
    return V;
  }
}

/// The byte distance from the chased node to the payload line beside it.
///
/// The spelled flag wins when it names one: a layout whose pair the
/// calibration misses is corrected by a value, not by a code change. A
/// spelled zero is off, the convention every option in this pass keeps ---
/// default-off means off until asked for, and a rebuild cannot turn the
/// payload line on. With the flag absent the distance is derived from the
/// candidate's own profile:its average latency as a byte count rounded
/// down to a power of two. The mapping is a calibration, not a derivation
/// -- nothing about waiting 174 cycles causes the payload to sit 128
/// bytes from the node -- fixed by the one measured pair, leveldb's 174
/// cycles and 128 bytes, and never rounding up, which the measurement
/// independently insists on: the third line, at 192, loses to the two
/// instructions its costs. A workload whose pair sits eleswhere gets the
/// power of two below its average, which the spelled override corrects.
///
/// Shared by the codegen, the overhead charge and the budget floor, so
/// the three never disagree about whether a payload line is coming.
static uint64_t chasePayloadDistance(const PrefetchCandidate &C) {
  if (PrefetchChasePayloadOffset.getNumOccurrences())
    return (unsigned)PrefetchChasePayloadOffset;
  return bit_floor((uint64_t)C.Profile.AvgLatency);
}
/// The load a chase hop leaves the loop carrying, if that is what \p V is:
/// the load itself behind its casts, or the LCSSA phi the loop's exits
/// funnel it through -- a phi outside the loop whose every incoming edge
/// carries the same value from inside it, so the program chooses nothing
/// at it and it is the hop wearing a name tag. Anything else -- a value
/// from before the loop, a choice between different values -- is not a
/// hop this loop made.
static LoadInst *chaseHopLoad(Value *V, const Loop &L) {
  V = stripChaseCasts(V);
  if (auto *PN = dyn_cast<PHINode>(V)) {
    if (L.contains(PN->getParent()))
      return nullptr;
    Instruction *Hop = nullptr;
    for (unsigned I = 0; I < PN->getNumIncomingValues(); ++I) {
      auto *Incoming =
          dyn_cast<Instruction>(stripChaseCasts(PN->getIncomingValue(I)));
      if (!Incoming || !L.contains(Incoming->getParent()) ||
          (Hop && Hop != Incoming))
        return nullptr;
      Hop = Incoming;
    }
    return dyn_cast<LoadInst>(Hop);
  }
  auto *Carry = dyn_cast<LoadInst>(V);
  if (!Carry || !L.contains(Carry->getParent()))
    return nullptr;
  return Carry;
}

/// Whether \p R is the carried base of a pointer chase through \p L: a PHI
/// defined outside the loop, with an incoming value that is a load inside
/// it reading through \p R itself -- x, carried across the loop by
/// inttoptr(x->next[level]). The loop's own induction variable, if it has
/// one, indexes a slot of the node the chase stands on; it does not say
/// where the chase stands, and no distance picked along it says what the
/// loop will read that far ahead. Only the recurrence says that, and this
/// is it.
static bool isChaseCarrier(const Value *R, const Loop &L) {
  auto *PN = dyn_cast<PHINode>(R);
  for (unsigned I = 0; I < PN->getNumIncomingValues(); ++I) {
    auto *Carry = chaseHopLoad(PN->getIncomingValue(I), L);
    if (!Carry)
      continue;
    SmallVector<GetElementPtrInst *, 4> CarryChain;
    if (gepChainRoot(Carry->getPointerOperand(), CarryChain) == R)
      return true;
  }
  return false;
}

/// Whether \p LI can be read with SVE's non-faulting load. The instruction
/// exists in one scalar width per element size, so what it can stand in for is
/// an ordinary integer load of one of those widths.
bool UniversalDataPrefetch::canUseNonFaultingLoad(const LoadInst *LI,
                                                  bool AllowAtomic) const {
  if (!PrefetchUseNonFaultingLoads)
    return false;
  // A volatile load is the program's own refusal to have it repeated or
  // reordered, and is not repeated. An atomic load carries no such refusal
  // of its own -- but admitting one changes what the default-on callee-slice
  // and indirect paths emit, so it is admitted only where a caller asks for
  // it: the chain direction's copies, which reproduce the ordering they
  // took from the original. Everywhere else an atomic load keeps the
  // treatment it has always had.
  if (LI->isVolatile())
    return false;
  if (LI->isAtomic() && !AllowAtomic)
    return false;
  // Under a non-default address space the load may be one the instruction
  // cannot address at all.
  if (LI->getPointerAddressSpace() != 0)
    return false;
  // The instruction has integer forms only. A pointer is read as the integer
  // of its own width and cast back, which is what lets a pointer chase be
  // followed a step further than the loop has validated.
  Type *ValTy = LI->getType();
  unsigned Bits;
  if (auto *ITy = dyn_cast<IntegerType>(ValTy))
    Bits = ITy->getBitWidth();
  else if (ValTy->isPointerTy())
    Bits = F.getDataLayout().getPointerTypeSizeInBits(ValTy);
  else
    return false;
  if (Bits != 8 && Bits != 16 && Bits != 32 && Bits != 64)
    return false;
  if (!Triple(F.getParent()->getTargetTriple()).isAArch64())
    return false;
  // Whether this function was compiled with SVE, which is what carries the
  // instruction and the register it reports through.
  if (TTI->getRegisterBitWidth(TargetTransformInfo::RGK_ScalableVector)
          .getKnownMinValue() == 0)
    return false;
  return !functionUsesFFR(F, EmittedFFR);
}

/// Whether F is compiled for a target that carries SVE's non-faulting load at
/// all, whatever canUseNonFaultingLoad then says about one particular load.
bool UniversalDataPrefetch::targetHasNonFaultingLoads() const {
  if (!Triple(F.getParent()->getTargetTriple()).isAArch64())
    return false;
  return TTI->getRegisterBitWidth(TargetTransformInfo::RGK_ScalableVector)
             .getKnownMinValue() != 0;
}

/// Whether a load no object bounds is first offered to the bypass branch
/// before the non-faulting load. See -prefetch-unsafe-load-mechanism.
bool UniversalDataPrefetch::preferBypassBranch() const {
  switch (PrefetchUnsafeLoadMechanism) {
  case UnsafeLoadMechanism::NonFaulting:
    return false;
  case UnsafeLoadMechanism::Branch:
    return true;
  case UnsafeLoadMechanism::Auto:
    return !targetHasNonFaultingLoads();
  }
  llvm_unreachable("covered switch");
}

/// Read \p Ptr without faulting: set every first-fault bit, then load one
/// element under a predicate that leaves only that element active. A fault
/// clears the bit rather than raising, and the element reads as zero.
static Value *
emitNonFaultingLoad(Value *Ptr, Type *ValTy, IRBuilder<> &Builder,
                    const Twine &Name,
                    SmallPtrSetImpl<const Instruction *> &Emitted) {
  // The instruction has integer element forms only, so a pointer is read as
  // the integer of its own width and cast back.
  bool WasPtr = ValTy->isPointerTy();
  IntegerType *IntTy =
      WasPtr ? Builder.getIntNTy(Builder.GetInsertBlock()
                                     ->getDataLayout()
                                     .getPointerTypeSizeInBits(ValTy))
             : cast<IntegerType>(ValTy);
  // One element of this width per 128 bits, which is the vector's minimum size.
  unsigned MinElts = 128 / IntTy->getBitWidth();
  auto *VecTy = ScalableVectorType::get(IntTy, MinElts);
  auto *PredTy = ScalableVectorType::get(Builder.getInt1Ty(), MinElts);

  Value *SetFFR =
      Builder.CreateIntrinsic(Intrinsic::aarch64_sve_setffr, {}, {});
  // SVE predicate pattern VL1: one active element.
  Value *Pred = Builder.CreateIntrinsic(Intrinsic::aarch64_sve_ptrue, {PredTy},
                                        {Builder.getInt32(1)});
  Value *Vec = Builder.CreateIntrinsic(Intrinsic::aarch64_sve_ldnf1, {VecTy},
                                       {Pred, Ptr});
  // The two instructions functionUsesFFR would otherwise refuse the next
  // candidate in this function for. They are the pass's own, and the pass's
  // own cannot be disturbed: the setffr above sets the register for the load
  // right behind it and nothing here reads the register back.
  Emitted.insert(cast<Instruction>(SetFFR));
  Emitted.insert(cast<Instruction>(Vec));
  Value *Elt = Builder.CreateExtractElement(Vec, uint64_t(0), Name);
  if (WasPtr)
    Elt = Builder.CreateIntToPtr(Elt, ValTy, Name + ".ptr");
  return Elt;
}

/// The address a cloned slice load reads from, whether it came out as a load or
/// as the non-faulting sequence standing in for one.
static Value *clonedLoadAddress(Value *Clone) {
  if (auto *LI = dyn_cast<LoadInst>(Clone))
    return LI->getPointerOperand();
  // A pointer result is inttoptr'd on top of the extractelement.
  if (auto *I2P = dyn_cast<IntToPtrInst>(Clone))
    Clone = I2P->getOperand(0);
  auto *Vec = cast<ExtractElementInst>(Clone)->getVectorOperand();
  return cast<IntrinsicInst>(Vec)->getArgOperand(1);
}

/// Build an address that stays inside \p B: \p P where it already does, the
/// object's base where it does not.
static Value *sanitizePointer(Value *P,
                              const IndirectAccessInfo::PointerBound &B,
                              IRBuilder<> &Builder, const DataLayout &DL) {
  Type *IntPtrTy = DL.getIntPtrType(P->getType());
  Value *Off = Builder.CreateSub(Builder.CreatePtrToInt(P, IntPtrTy),
                                 Builder.CreatePtrToInt(B.Base, IntPtrTy));
  // An address below the base wraps to a large unsigned offset, so one compare
  // catches both ends.
  Value *InRange = Builder.CreateICmpULE(
      Off, ConstantInt::get(IntPtrTy, B.MaxOffset), "ptr.inrange");
  return Builder.CreateSelect(InRange, P, B.Base, "ptr.safe");
}

/// Build a divisor that cannot trap: 1 where \p D is one of the values that
/// would, \p D everywhere else.
static Value *sanitizeDivisor(Value *D, unsigned Opcode, IRBuilder<> &Builder) {
  Type *Ty = D->getType();
  Value *One = ConstantInt::get(Ty, 1);
  Value *Traps;
  if (Opcode == Instruction::SDiv || Opcode == Instruction::SRem) {
    // Signed division traps on 0 and, for the most negative dividend, on -1.
    // Adding one maps that pair onto 0 and 1, which one unsigned compare
    // covers.
    Traps = Builder.CreateICmpULT(Builder.CreateAdd(D, One),
                                  ConstantInt::get(Ty, 2), "div.trap");
  } else {
    Traps = Builder.CreateICmpEQ(D, Constant::getNullValue(Ty), "div.trap");
  }
  return Builder.CreateSelect(Traps, One, D, "div.safe");
}

// Clone one instruction of the address slice into the block the prefetch is
// being built in, substituting the values already rebuilt there. A PHI becomes
// the chain of selects its arms are equivalent to.
Value *UniversalDataPrefetch::cloneSliceInst(Instruction *I,
                                             const IndirectAccessInfo &Info,
                                             DenseMap<Value *, Value *> &VMap,
                                             IRBuilder<> &Builder,
                                             StringRef Suffix) {
  auto Remap = [&](Value *V) {
    auto It = VMap.find(V);
    return It == VMap.end() ? V : It->second;
  };

  if (auto *PN = dyn_cast<PHINode>(I)) {
    // A PHI fed across the back edge is not rebuilt: what it will hold on the
    // next iteration is what the body computes on this one, so the clone of
    // that computation stands in for it directly.
    if (auto Carried = Info.CarriedPhis.find(PN);
        Carried != Info.CarriedPhis.end()) {
      Value *Stands = Remap(Carried->second);
      // Standing in for the PHI means having been rebuilt: the carried value
      // itself is what the loop holds now, one iteration short of the PHI.
      if (Stands == Carried->second)
        return nullptr;
      VMap[I] = Stands;
      LLVM_DEBUG(dbgs() << "  Slice PHI takes the value carried into it: "
                        << *Stands << "\n");
      return Stands;
    }

    auto It = Info.PhiSelects.find(PN);
    if (It == Info.PhiSelects.end())
      return nullptr;
    const auto &R = It->second;
    // Built from the fall-through arm back to the first, so that the first arm
    // tested is the outermost select and the one the address is taken from.
    Value *Cond = Remap(R.Cond);
    Value *Sel = Remap(R.Arms.back().Val);
    for (const auto &A : reverse(ArrayRef(R.Arms).drop_back())) {
      Value *Pred =
          armPredicate(Builder, Cond, A, PN->getName() + ".case" + Suffix);
      Sel = Builder.CreateSelect(Pred, Remap(A.Val), Sel,
                                 PN->getName() + ".arm" + Suffix);
    }
    cast<Instruction>(Sel)->setName(PN->getName() + Suffix);
    VMap[I] = Sel;
    LLVM_DEBUG(dbgs() << "  Flattened slice PHI to: " << *Sel << "\n");
    return Sel;
  }

  Instruction *Clone = I->clone();
  Clone->setDebugLoc(DebugLoc());
  // The clone runs on values from an iteration the loop has not reached, so
  // what the original could assume about its operands no longer holds: a range
  // the loaded value stayed inside, an overflow that never happened. Keeping
  // either would let the address be folded to poison.
  Clone->dropUBImplyingAttrsAndMetadata();
  Clone->dropPoisonGeneratingFlags();
  for (unsigned OpIdx = 0; OpIdx < Clone->getNumOperands(); ++OpIdx)
    Clone->setOperand(OpIdx, Remap(Clone->getOperand(OpIdx)));

  // The guards have to be built before the clone is inserted, so that they land
  // ahead of the instruction that reads them.
  if (Info.SanitizeDivisor.count(I))
    Clone->setOperand(
        1, sanitizeDivisor(Clone->getOperand(1), Clone->getOpcode(), Builder));

  if (auto It = Info.SanitizePointer.find(I);
      It != Info.SanitizePointer.end()) {
    auto *LoadClone = cast<LoadInst>(Clone);
    const DataLayout &DL = Builder.GetInsertBlock()->getDataLayout();
    LoadClone->setOperand(LoadInst::getPointerOperandIndex(),
                          sanitizePointer(LoadClone->getPointerOperand(),
                                          It->second, Builder, DL));
    // Holding the address inside the object says nothing about where in it the
    // address lands, so the clone cannot keep the original's alignment.
    LoadClone->setAlignment(Align(1));
  }

  if (Info.NonFaultingLoads.count(I)) {
    auto *LoadClone = cast<LoadInst>(Clone);
    Value *V = emitNonFaultingLoad(LoadClone->getPointerOperand(),
                                   LoadClone->getType(), Builder,
                                   I->getName() + Suffix, EmittedFFR);
    LoadClone->deleteValue();
    VMap[I] = V;
    return V;
  }

  Builder.Insert(Clone, I->getName() + Suffix);
  VMap[I] = Clone;
  return Clone;
}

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
  if (!L || !TargetLoad) {
    PREFETCH_SKIP(NumSkippedIndirect);
    return false;
  }

  // Borrowed for its isSafeToExpand query on the induction variable's step;
  // nothing is expanded here. The step has to be rebuildable in the preheader
  // for a run-time-step loop to be usable at all, and the answer must be the
  // same one codegen will get, so it is asked before the candidate is
  // accepted rather than after work has been done on it.
  SCEVExpander StepProbe(*SE, TargetLoad->getModule()->getDataLayout(),
                         "prefetch_step");

  // Only process loads in the main loop body, not in epilogue/exit blocks
  // that are created by loop unrolling. The load's block must be dominated
  // by the loop header and must be part of the loop.
  if (!L->contains(TargetLoad->getParent())) {
    PREFETCH_SKIP(NumSkippedIndirect);
    return false;
  }

  // Unrolling leaves epilogue blocks inside the loop that the header does not
  // dominate; the cloned address computation has to be reachable from
  // wherever the prefetch is placed, so those are out.
  if (!DT->dominates(L->getHeader(), TargetLoad->getParent())) {
    PREFETCH_SKIP(NumSkippedIndirect);
    return false;
  }

  // Collect the loop's memory writers. The unvarying walk below asks all of
  // them: a call that writes the chased pointer out from under the clone is
  // the fault that walk exists to refuse, and it is not a StoreInst. The
  // index-load check further down keeps asking the stores alone -- its
  // question is about a wrong prefetch, which only a store to the exact
  // element can cause.
  SmallVector<Instruction *, 4> LoopWriters;
  SmallVector<StoreInst *, 4> LoopStores;
  for (BasicBlock *BB : L->blocks())
    for (Instruction &I : *BB)
      if (I.mayWriteToMemory()) {
        LoopWriters.push_back(&I);
        if (auto *SI = dyn_cast<StoreInst>(&I))
          LoopStores.push_back(SI);
      }

  // The step an induction variable is accepted for. A constant step is always
  // taken. A step the loop only learns at run time is taken when the option
  // allows it and the value can be rebuilt where the clamp needs it -- the
  // step of an affine recurrence is loop-invariant by construction, but
  // "loop-invariant" is not the same as "safe to materialise": a udiv in it
  // would be a division hoisted out of whatever guarded it.
  //
  // Two places below decide what the induction variable is -- the DFS, which
  // stops there, and the PostOrder scan, which records it -- and they have to
  // decide it the same way. A PHI the DFS declines to recognise is walked
  // through as an ordinary value, and the scan then refuses the whole slice
  // for having found no induction variable at all.
  auto stepUsable = [&](const SCEV *StepSCEV) {
    return isa<SCEVConstant>(StepSCEV) || (PrefetchNonConstantIndirectStep &&
                                           StepProbe.isSafeToExpand(StepSCEV));
  };

  auto isLoopIV = [&](PHINode *PN) {
    if (!SE->isSCEVable(PN->getType()))
      return false;
    const auto *AddRec = dyn_cast<SCEVAddRecExpr>(SE->getSCEV(PN));
    return AddRec && AddRec->getLoop() == L &&
           stepUsable(AddRec->getStepRecurrence(*SE));
  };

  // DFS post-order worklist: (instruction, expanded)
  SmallVector<std::pair<Instruction *, bool>, 32> Worklist;
  SmallPtrSet<Instruction *, 32> Visited;

  // Start from the pointer operand of the target load
  Value *StartPtr = TargetLoad->getPointerOperand()->stripPointerCasts();
  Instruction *StartInst = dyn_cast<Instruction>(StartPtr);
  if (!StartInst) {
    PREFETCH_SKIP(NumSkippedIndirect);
    return false;
  }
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

    // An instruction outside the loop is not cloned: the clone uses the
    // value itself, which is the same value on every iteration. That works
    // only where the value is already computed by the time the clone runs,
    // and an instruction outside this loop need not be -- a sibling loop's,
    // or one in a block reached only on the way out. Cloning cannot rescue
    // it either, since what it is built from is outside the slice, so the
    // candidate goes.
    if (!Expanded && !L->contains(I->getParent())) {
      if (!DT->dominates(I, &*L->getHeader()->getFirstInsertionPt())) {
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Slice operand from outside "
                             "the loop is not available at the header: "
                          << *I << "\n");
        PREFETCH_SKIP(NumSkippedIndirect);
        return false;
      }
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Skip non-loop instruction: "
                        << *I << "\n");
      continue;
    }

    if (!Expanded) {
      // First visit: push back with Expanded=true, then push operands
      Worklist.push_back({I, true});

      if (auto *PN = dyn_cast<PHINode>(I)) {
        // The induction variable is substituted wholesale, so its
        // incoming values -- the increment, and through it the IV again
        // -- are no part of the address computation and would only be
        // cloned dead.
        if (isLoopIV(PN))
          continue;
        // A header PHI that is not the induction variable may still be
        // one the loop body feeds across the back edge. The clone takes
        // the carried value in its place, so that value is what the
        // slice needs.
        Value *Carried = nullptr;
        if (matchCarriedPhi(PN, L, Carried)) {
          Info.CarriedPhis[PN] = Carried;
          if (auto *CarriedInst = dyn_cast<Instruction>(Carried))
            if (!Visited.count(CarriedInst))
              Worklist.push_back({CarriedInst, false});
          continue;
        }
        // The carried value feeding back into the PHI is the one
        // recurrence worth having: the load's own result as its own
        // next index. The address slice below is a projection of it,
        // and the prefetch runs the load one step early rather than
        // computing an address further ahead. Recognised only when the
        // option is on; nothing downstream looks at ChainPhi otherwise.
        if (PrefetchChainPipeline && matchChainPhi(PN, L, TargetLoad)) {
          Info.ChainPhi = PN;
          Info.ChainLoad = TargetLoad;
          LLVM_DEBUG(dbgs() << "  [IndirectAccess] Chain PHI: " << *PN << "\n");
          continue;
        }
        // Any other PHI merges the arms of a branch or a switch. What
        // that terminator tests is not one of the PHI's operands but is
        // needed to rebuild it as selects, so pull it into the slice
        // too.
        IndirectAccessInfo::SelectRecipe R;
        if (!buildPhiSelectRecipe(PN, L, R)) {
          LLVM_DEBUG(dbgs() << "  [IndirectAccess] PHI is not an arm merge: "
                            << *PN << "\n");
          PREFETCH_SKIP(NumSkippedIndirect);
          return false;
        }
        Info.PhiSelects[PN] = R;
        if (auto *CondInst = dyn_cast<Instruction>(R.Cond))
          if (!Visited.count(CondInst))
            Worklist.push_back({CondInst, false});
      }

      for (Use &U : I->operands()) {
        Value *Op = U.get();
        if (auto *OpInst = dyn_cast<Instruction>(Op)) {
          if (!Visited.count(OpInst))
            Worklist.push_back({OpInst, false});
        }
      }
    } else {
      // Second visit: all children processed
      PostOrder.push_back(I);
    }
  }

  // Which values the clone computes the same as the loop does, because
  // nothing they are built from varies with the iteration. A load addressed
  // by such a value is read from exactly where the loop reads it, so it is
  // neither ahead of the loop nor in need of bounding.
  //
  // SCEV answers this for an address built out of pointers the loop does not
  // recompute, and not for one read out of memory: a field holding a pointer
  // that no iteration writes is at a fixed address, but SCEV cannot see
  // through the load of it. A hash table reached as this->rep->table is the
  // ordinary shape of that, and reading the whole chase as an indirection to
  // be bounded rejects it for want of an object to bound it in.
  //
  // Chasing through a load means dereferencing what it returns, so it is
  // allowed only where the loop cannot have written that pointer out from
  // under it: the clone runs at the header, before the body's stores, and a
  // pointer the body would have replaced is a fault rather than a wrong
  // prefetch.
  //
  // PostOrder is topological, so one forward walk settles it.
  DenseSet<const Instruction *> Unvarying;
  auto unvarying = [&](const Value *V) {
    const auto *I = dyn_cast<Instruction>(V);
    return !I || !L->contains(I) || Unvarying.count(I);
  };
  for (Instruction *I : PostOrder) {
    if (!L->contains(I) || isa<PHINode>(I))
      continue;
    if (!all_of(I->operands(),
                [&](const Use &U) { return unvarying(U.get()); }))
      continue;
    if (auto *LI = dyn_cast<LoadInst>(I)) {
      if (LI == TargetLoad || !LI->isSimple())
        continue;
      MemoryLocation Loc = MemoryLocation::get(LI);
      if (any_of(LoopWriters, [&](Instruction *W) {
            return isModSet(AA->getModRefInfo(W, Loc));
          }))
        continue;
    }
    Unvarying.insert(I);
  }

  // Which values in the slice were computed from a load the clone reads ahead
  // of where the loop has got to. Such a value is not one the loop ever
  // holds: the load it came from was read at an address the loop has not
  // reached, and the clone keeps it in bounds only well enough not to fault,
  // not well enough to be right. Anything that would misbehave on a value the
  // loop never produces may not be run on one. A load whose address is
  // loop-invariant is read from the same place by the clone as by the loop
  // and taints nothing.
  //
  // PostOrder is topological, so one forward walk settles it.
  DenseSet<const Instruction *> FromSpeculativeLoad;
  for (Instruction *I : PostOrder) {
    bool Tainted = any_of(I->operands(), [&](const Use &U) {
      auto *OpInst = dyn_cast<Instruction>(U.get());
      return OpInst && FromSpeculativeLoad.count(OpInst);
    });
    if (auto *LI = dyn_cast<LoadInst>(I))
      Tainted |= LI != TargetLoad && !Unvarying.count(LI) &&
                 !SE->isLoopInvariant(SE->getSCEV(LI->getPointerOperand()), L);
    if (Tainted)
      FromSpeculativeLoad.insert(I);
  }

  // Now scan PostOrder to find IV, IndexLoad, and classify instructions
  bool FoundIV = false;

  // Whether the loop is guaranteed to run an instruction at least once
  // after entry, which -- through the block-escape argument underneath
  // allLoopPathLeadsToBlock, that any path avoiding the block leaves the
  // loop before the iteration completes -- means every completed
  // iteration runs it. A clone at the header therefore reads a load the
  // predicate covers only at address completed iterations have already
  // validated, plus once on the final partial iteration where the loop
  // exits first; for a load whose address does not move that adddress is
  // the same one the first iteration validated, and for one on the
  // induction variable the clamp below holds it where the loop itself
  // reads.
  SimpleLoopSafetyInfo SafetyInfo;
  SafetyInfo.computeLoopSafetyInfo(L);

  // The instructions whose clones produce a value the source itself
  // computes on the iterations it runs them, and the ones whose clone
  // run inside the region a copied null test opens. Both are filled by
  // the scan below, load by load and instruction by instruction; the
  // induction variable is settled here instead, because its increment
  // can sit ahead of the phi in PostOrder -- the walk that made the
  // order breaks the recurrence at the phi -- and everything built on
  // the variable is as true as the arithmetic that builds it: the clone
  // advances it to the iteration it is prefetching for, whichis the
  // schedule itself.
  DenseSet<const Instruction *> InSlice(PostOrder.begin(), PostOrder.end());
  DenseSet<const Instruction *> TrueValue;
  DenseSet<const Instruction *> InGuardedRegion;
  auto usableIV = [&](PHINode *PN) -> const SCEVAddRecExpr * {
    if (!SE->isSCEVable(PN->getType()))
      return nullptr;
    const auto *AddRec = dyn_cast<SCEVAddRecExpr>(SE->getSCEV(PN));
    if (AddRec && AddRec->getLoop() == L && AddRec->isAffine() &&
        stepUsable(AddRec->getStepRecurrence(*SE)))
      return AddRec;
    return nullptr;
  };
  for (Instruction *I : PostOrder)
    if (auto *PN = dyn_cast<PHINode>(I))
      if (usableIV(PN))
        TrueValue.insert(PN);

  for (Instruction *I : PostOrder) {
    // What this instruction's clone is built from. An operand from
    // outside the slice is a value the loop holds as it is: outside the
    // loop it does not vary, and inside the loop the slice would have
    // pulled it in. One inside the slice is the clone of anothe slice
    // instruction, and that is a value the loop holds only where the
    // scan below has named the instruction true. A load admitted as an
    // ordinary read -- run where the loop runs it, on inputs like that
    // -- is named true, as is everything non-load built only from true
    // values; a protected load, or one under no protection at all, is
    // not, and an address built from what it answers is not an address
    // the loop ever computes.
    bool OpsTrue = all_of(I->operands(), [&](const Use &U) {
      auto *OpInst = dyn_cast<Instruction>(U.get());
      return !OpInst || !InSlice.count(OpInst) || TrueValue.count(OpInst);
    });
    // Whether the clone of this instruction runs inside the region a
    // copied null test opens: the only place a value a guarded load
    // reads may be consumed, as that is the only place the source runs
    // what consumes it. A consumer of a guarded value is emitted after
    // the guarded load, which is inside the region, and so are its
    // consumers in turn; PostOrder is topological, so one look at the
    // operands settles it.
    bool InRegion = any_of(I->operands(), [&](const Use &U) {
      auto *OpInst = dyn_cast<Instruction>(U.get());
      return OpInst && InGuardedRegion.count(OpInst);
    });

    if (auto *PN = dyn_cast<PHINode>(I)) {
      // Check if this is a loop induction variable using SCEV
      // (more robust than InductionDescriptor for unrolled loops). A PHI
      // of a type SCEV does not model -- an iterator carried by value as
      // [2 x i64] -- is not one, and SCEV may not be asked about it.
      if (const auto *AddRec = usableIV(PN)) {
        Info.IV = PN;
        Info.Step = AddRec->getStepRecurrence(*SE);
        FoundIV = true;
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Found IV: " << *PN
                          << " step=" << *Info.Step << "\n");
        continue;
      }

      // A merge the clone rebuilds as selects reads the branch
      // condition as well as the arms, and takes the arm the rebuilt
      // select says to, so the condition is as much an operand of the
      // copy as the values the arms hold are.
      auto SelectIt = Info.PhiSelects.find(PN);
      if (SelectIt != Info.PhiSelects.end())
        if (auto *CondInst = dyn_cast<Instruction>(SelectIt->second.Cond)) {
          OpsTrue = OpsTrue &&
                    (!InSlice.count(CondInst) || TrueValue.count(CondInst));
          InRegion = InRegion || InGuardedRegion.count(CondInst);
        }
      // Not an induction variable. It stays in the slice only if the DFS
      // recognised it as an arm merge or as carrying a value across the
      // back edge, and recorded what to rebuild it from -- or as the
      // chain the load walks, whose recurrence is the schedule rather
      // than something to rebuild. What either of the first two rebuilds
      // is a value the loop itself computes -- the arm the condition
      // picks, or the carried value one iteration on -- when everthing
      // it is built from is true. The chain's phi is not true at any
      // price: its value is the pointer being chased, which the clone
      // holds only through whatever protection the hops were given, and
      // the chase would be wrong to trust further than that.
      if (Info.PhiSelects.count(PN) || Info.CarriedPhis.count(PN)) {
        if (OpsTrue)
          TrueValue.insert(PN);
        continue;
      }
      if (PN == Info.ChainPhi)
        continue;
      LLVM_DEBUG({
        dbgs() << "  [IndirectAccess] Non-induction PHI: " << *I;
        if (SE->isSCEVable(PN->getType()))
          dbgs() << " SCEV: " << *SE->getSCEV(PN);
        dbgs() << "\n";
      });
      PREFETCH_SKIP(NumSkippedIndirect);
      return false;
    }

    // Everything in the slice that is neither a phi nor a load is
    // arithemetic, a cast , a select or a call: a function of its inputs
    // and, for a call, of the memory it reads where its argument point.
    // With its inputs true its computes a value the source itself
    // computes on the iterarions it runs it, which is what makes it true
    // in turn.
    if (OpsTrue && !isa<LoadInst>(I))
      TrueValue.insert(I);

    if (auto *LI = dyn_cast<LoadInst>(I)) {
      // Found a load in the dependency chain
      if (LI == TargetLoad)
        continue; // Skip the target load itself

      const SCEV *PtrSCEV = SE->getSCEV(LI->getPointerOperand());
      bool AddressIsInvariant =
          SE->isLoopInvariant(PtrSCEV, L) || Unvarying.count(LI);
      bool OnIV = !AddressIsInvariant && dependsOnLoopRecurrence(PtrSCEV, L);

      // Whether the clone may read the load as an ordinary load. The
      // clone runs at the header, before every branch the body holds, So
      // the loop must run the load on every completed iteration -- or on
      // every iteration that reaches it at all, which is what dominating
      // the target's block settles: the source reaches the target only
      // through the load, so every iteration that runs the target runs
      // the load first, whatever other arms the body holds. That is the
      // invariant-pointer-chase shape, where the whole hash-table walk
      // lives under the same guard as the lookup it feeds. Or a copied
      // null test must open the very region the source runs it in. In all
      // three cases the address must also be built from values the loop
      // itself holds or from the induction variable the clone advances:
      // a value out of a load the clone reads speculatively is not one
      // the loop holds, and an address built from it is not one the loop
      // ever visits.
      bool MustRun = SafetyInfo.isGuaranteedToExecute(*LI, DT, L) ||
                     DT->dominates(LI->getParent(), TargetLoad->getParent());
      bool ReadsAsTheLoopDoes = (MustRun || InRegion) && OpsTrue;

      // The source's own null test, where it holds: the loop runs this
      // load only where the test says the address's base is not null, and
      // that is not something the loop does every iteration -- a phi the
      // arms of the body hand the header can be null on any one of them,
      // and the iterations it is null on are ones the source never reads
      // the load on. MustRun is not the same question: isGuaranteedToExecute
      // stops at the first iteration, which any entry to the loop runs,
      // and the dominancw arm counts only the iterations that reach the
      // target, not the ones that reach the load's guard and refuse it.
      // Both would admit a load whose clone faults on the first iteration
      // the source declines to run it, so the test is asked first and the
      // load is routed past every ordinary-read admission, to the copied
      // test below that runs it exactly where the source does.
      Value *NullTested = nullptr;
      BranchInst *NullBr = findNullGuard(*LI, *DT, *L, NullTested);

      // A load whose address does not move -- a loop-invariant base such
      // as prob_table or hash_values.data(), or a chase through fields no
      // iteration writes -- is read from the same place by the clone as
      // by the loop. It is neither an index load nor a hazard, and read
      // as the loop reads it its value is theloop's own.
      if (AddressIsInvariant && ReadsAsTheLoopDoes && !NullBr) {
        TrueValue.insert(LI);
        continue;
      }

      if (OnIV) {
        // An address that is a function of the clamped induction
        // variable is an address this loop does visit, which is what
        // makes reading the load ahead of where the loop has got to
        // safe -- and only the iterations the loop runs the load on are
        // ones it visits that address on, which is what
        // ReadAsTheLoopDoes above has to settle first.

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
            LLVM_DEBUG(dbgs()
                       << "  [IndirectAccess] Index load must-alias with "
                          "store, skipping\n");
            PREFETCH_SKIP(NumSkippedIndirect);
            return false;
          }
        }

        if (ReadsAsTheLoopDoes && !NullBr) {
          Info.IndexLoads.push_back(LI);
          TrueValue.insert(LI);
          LLVM_DEBUG(dbgs()
                     << " [IndirectAccess] Found index load:" << *LI << "\n");
          continue;
        }
      }

      // The load is read off the path the loop takes, or at an address
      // built from values it does not hold. What makes reading it anyway
      // safe is its address being held inside an object that is mapped
      // whatever the loop does, which costs a subtract, a compare and a
      // select and yields a wrong index rather than a fault; failing an
      // object to point at, the source's own null test, re-run by the
      // clone on its own iteration's value, opens the region the load is
      // read in; or the load itself can be made not to fault, which is
      // what SVE's non-faulting load is for. Such a load gets no
      // prefetch of its own; it is cloned on the index loads' values
      // like the rest of the post-index slice, and its value is one the
      // loop holds only where the loop runs it, which is what the taint
      // above makes the rest of the slice answer to.
      IndirectAccessInfo::PointerBound B;
      if (findPointerBound(LI, LI->getModule()->getDataLayout(), B)) {
        if (maskKeepsAddressInBound(LI, LI->getModule()->getDataLayout(), B)) {
          LLVM_DEBUG(dbgs() << "  [IndirectAccess] Mask already holds the "
                               "address inside "
                            << B.Base->getName() << ": " << *LI << "\n");
          // The mask holds the address inside the object on any input
          // at all, so the clone reads the same element the source
          // does whenever the values the address is built from are
          // true.
          if (OpsTrue)
            TrueValue.insert(LI);
          continue;
        }
        Info.SanitizePointer[LI] = B;
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Will hold address inside "
                          << B.Base->getName() << " for: " << *LI << "\n");
        // The Clamped address is the source's own wherever the loop runs
        // the load, which is the extent the loop keeps it inside of.
        if (MustRun && OpsTrue)
          TrueValue.insert(LI);
        continue;
      }
      // The source's own null test, re-run by the clone on its own
      // iteration's value. The copy decides from what it computes, so
      // what it computes must be what the source would see at that
      // iteration: every load the tested value is built from must be
      // true, and must read memory no iteration writes. for one that a
      // store in the loop may change answers for the wrong iteration,
      // and a test on a wrong value admits a load the source would
      // never run. And the copy says only that the tested value is not
      // null; every other input of the address must be a value the loop
      // holds, which is what OpsTrue has settled, for the address the
      // copy then reads to be one the source somputes.
      Value *Tested = nullptr;
      bool GuardSound = preferBypassBranch() && OpsTrue && NullBr;
      if (NullBr && !preferBypassBranch())
        LLVM_DEBUG(dbgs() << " [IndirectAccess] Null test found and the "
                             "mechanisms not the bypass branch: "
                          << *LI << "\n");
      if (GuardSound) {
        Tested = NullTested;
        SmallVector<Value *, 8> Stack = {Tested};
        SmallPtrSet<Value *, 16> Seen;
        while (GuardSound && !Stack.empty()) {
          Value *V = Stack.pop_back_val();
          if (!Seen.insert(V).second)
            continue;
          // Arguments, constants and instructions outside the
          // loop are the same at every iteration.
          auto *VI = dyn_cast<Instruction>(V);
          if (!VI || !L->contains(VI))
            continue;
          if (auto *PL = dyn_cast<LoadInst>(VI)) {
            bool Stable =
                PL != TargetLoad && TrueValue.count(PL) && Unvarying.count(PL);
            if (!Stable && PL != TargetLoad && TrueValue.count(PL) &&
                is_contained(Info.IndexLoads, PL)) {
              MemoryLocation Loc = MemoryLocation::get(PL);
              Stable = !PrefetchGuardStableIndexLoads ||
                       none_of(LoopWriters, [&](Instruction *W) {
                         return isModSet(AA->getModRefInfo(W, Loc));
                       });
            }
            GuardSound = Stable;
            continue;
          }
          for (Value *Op : VI->operands())
            Stack.push_back(Op);
        }
        if (!GuardSound)
          LLVM_DEBUG(dbgs() << "  [IndirectAccess] Null test on a value the "
                               "clone does not compute as the loop does, "
                               "not copying it for: "
                            << *LI << "\n");
      }
      if (GuardSound) {
        if (!Info.GuardedLoads.empty()) {
          LLVM_DEBUG(dbgs() << "  [IndirectAccess] Second guarded load "
                               "in one slice: "
                            << *LI << "\n");
          PREFETCH_SKIP(NumSkippedIndirect);
          return false;
        }
        Info.GuardedLoads[LI] = Tested;
        TrueValue.insert(LI);
        InGuardedRegion.insert(LI);
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Will read inside a copy "
                             "of the source's null test (tested "
                          << *Tested << "): " << *LI << "\n");
        continue;
      }
      // A load the scan routed here past the ordinary-read admissions
      // -- the null test above found no guard for, or the mechanism is
      // not the bypass branch -- falls through to the same protections
      // as any other, and the reason it needed them is what the
      // diagnostics below report.
      if (canUseNonFaultingLoad(LI)) {
        Info.NonFaultingLoads.insert(LI);
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Will read without faulting: "
                          << *LI << "\n");
        // The non-faulting read answers the genuine content wherever
        // the address does not fault, which is every iteration of a
        // load the loop always runs.
        if (MustRun && OpsTrue)
          TrueValue.insert(LI);
        continue;
      }
      if (AddressIsInvariant || OnIV)
        LLVM_DEBUG(dbgs() << " [IndirectAccess] Load the loop does not run"
                             "every iteration, and no bound, test or "
                             "non-faulting read to read it with:"
                          << *LI << "\n");
      else
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Load addressed by another "
                             "load, and no object to hold its address in: "
                          << *LI << "\n");
      PREFETCH_SKIP((AddressIsInvariant || OnIV) ? NumSkippedConditionalRead
                                                 : NumSkippedIndirect);
      return false;
    }

    if (auto *CB = dyn_cast<CallBase>(I)) {
      // A call in the address slice is cloned whole rather than opened
      // up: the whole callee is the part of it the address is computed
      // by, so slicing it would extract the same instructions and the
      // call already says them in one. What it costs is charged as the
      // callee's own body, not as one instruction, so the distance and
      // the budget see what is really there.
      //
      // Running it a second time has to change nothing that the loop can
      // observe, which is what rules out a call that writes memory or
      // throws, and it has to finish, which is what rules out one that
      // need not return.
      if (CB->mayWriteToMemory() || !CB->doesNotThrow() || !CB->willReturn()) {
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Call with side effects: " << *I
                          << "\n");
        PREFETCH_SKIP(NumSkippedIndirect);
        return false;
      }
      // Reading memory is allowed, but only of a call the loop itself
      // makes. A callee that reads is one that can fault, and nothing
      // here can reach inside it to bound where it reads; what keeps it
      // in bounds is that its arguments -- and, for an indirect call, the
      // function it lands on -- are the ones some iteration of this loop
      // passes it. That holds while every operand comes from the clamped
      // induction variable or from a value the loop is holding now, and
      // stops holding the moment one comes from a load read ahead of the
      // loop or from one read only where a copied test says to, whose
      // value is not one the loop ever passes. OpsTrue above has settled
      // exactly that, and FromSpeculativeLoad keeps the older, stricter
      // word on arguments read ahead of the loop.
      if ((CB->mayReadFromMemory() && FromSpeculativeLoad.count(CB)) ||
          !OpsTrue) {
        LLVM_DEBUG(dbgs() << "  [IndirectAccess] Call reads memory on an "
                             "argument read ahead of the loop: "
                          << *I << "\n");
        PREFETCH_SKIP(NumSkippedIndirect);
        return false;
      }
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Call allowed: " << *I << "\n");
    }
  }

  // A division in the slice runs on values from an iteration the loop has not
  // reached, and on the near side of any store the loop would have made
  // before getting there, so a divisor the original only ever saw as nonzero
  // can arrive here as zero. Forcing it off the values that trap costs one
  // compare and one select and no branch; on the iterations where the
  // original would have faulted the clone computes a wrong address, which is
  // a wasted prefetch and nothing more.
  for (Instruction *I : PostOrder)
    if (isSanitizableDivision(I)) {
      Info.SanitizeDivisor.insert(I);
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Will sanitize divisor of: " << *I
                        << "\n");
    }

  // Flattening a merge runs every arm. The slice is speculative to begin
  // with, but its safety rests on every address in it being an affine
  // function of the clamped induction variable -- an address the loop itself
  // visits. An arm's instructions carry no such guarantee: the branch is
  // there precisely because one arm is not always valid, so a load under it
  // may fault when another arm was taken, and no clamp here can bound where
  // it reads. Only arms that cannot fault may be flattened. Everything on the
  // path to the load dominates its block; the arms are exactly what does not.
  //
  // A value carried across the back edge is the other thing that does not: it
  // is computed after the load, in the latch or under a branch reaching it,
  // so running it before the load is speculation of the same kind and answers
  // to the same requirement.
  if (!Info.PhiSelects.empty() || !Info.CarriedPhis.empty()) {
    for (Instruction *I : PostOrder) {
      if (DT->dominates(I->getParent(), TargetLoad->getParent()))
        continue;
      if (isSafeToSpeculativelyExecute(I) || Info.SanitizeDivisor.count(I) ||
          Info.SanitizePointer.count(I) || Info.NonFaultingLoads.count(I))
        continue;
      if (auto *AL = dyn_cast<LoadInst>(I)) {
        IndirectAccessInfo::PointerBound B;
        if (findPointerBound(AL, AL->getModule()->getDataLayout(), B)) {
          Info.SanitizePointer[AL] = B;
          continue;
        }
        if (canUseNonFaultingLoad(AL)) {
          Info.NonFaultingLoads.insert(AL);
          continue;
        }
      }
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] Diamond arm may fault: " << *I
                        << "\n");
      PREFETCH_SKIP(NumSkippedIndirect);
      return false;
    }
  }

  if (!FoundIV) {
    // A chain needs no induction variable: the distance is not a number of
    // iterations to advance one to but the single step of the chain itself,
    // and the address the prefetch is issued on is a projection of the
    // load's own value. The analysis is valid on that footing alone; the
    // placement that follows decides whether one step is worth an
    // instruction a iteration.
    if (Info.ChainPhi) {
      LLVM_DEBUG(dbgs() << "  [IndirectAccess] No IV, but a chain: the "
                           "recurrence is the schedule\n");
    } else {
      LLVM_DEBUG({
        dbgs() << "  [IndirectAccess] No IV found. PostOrder ("
               << PostOrder.size() << "):\n";
        for (Instruction *I : PostOrder)
          dbgs() << "    " << *I << "\n";
      });
      PREFETCH_SKIP(NumSkippedIndirect);
      return false;
    }
  }

  // Split the slice around the index loads. Codegen clones the pre-index
  // instructions on an advanced induction variable, then the index loads,
  // then the post-index instructions on the values they returned; the last of
  // those is the prefetch address, which is why the target load's own pointer
  // computation belongs in the slice rather than outside it.
  //
  // Position in the topological order does not make the split: a second index
  // load's address computation can be ordered after the first load and still
  // has to be cloned before both. What separates the two halves is
  // reachability -- an instruction is a post-index instruction exactly when
  // some index load's value reaches it. With no index load at all (an inlined
  // b[f(i)]) everything lands in the first half, which is what that case
  // wants.
  DenseSet<const Instruction *> AfterIndex(Info.IndexLoads.begin(),
                                           Info.IndexLoads.end());
  for (Instruction *I : PostOrder) {
    if (I == Info.IV || I == TargetLoad || AfterIndex.count(I))
      continue;

    bool Reached = any_of(I->operands(), [&](const Use &U) {
      return AfterIndex.count(dyn_cast<Instruction>(U.get()));
    });
    // A rebuilt merge also reads what the terminator tested, which is not
    // an operand of the PHI it replaces.
    if (!Reached)
      if (auto *PN = dyn_cast<PHINode>(I)) {
        auto It = Info.PhiSelects.find(PN);
        if (It != Info.PhiSelects.end())
          Reached = AfterIndex.count(dyn_cast<Instruction>(It->second.Cond));
      }

    if (Reached) {
      AfterIndex.insert(I);
      Info.PostIndexInsts.push_back(I);
      if (auto *LI = dyn_cast<LoadInst>(I))
        Info.DeepLoads.push_back(LI);
    } else {
      Info.PreIndexInsts.push_back(I);
    }
  }

  Info.Valid = true;

  LLVM_DEBUG({
    dbgs() << "  [IndirectAccess] Analysis succeeded!\n";
    if (Info.ChainPhi)
      dbgs() << "    Chain: " << *Info.ChainPhi << "\n";
    else
      dbgs() << "    IV: " << *Info.IV << " step=" << *Info.Step << "\n";
    dbgs() << "    IndexLoads (" << Info.IndexLoads.size() << "):\n";
    for (auto *I : Info.IndexLoads)
      dbgs() << "      " << *I << "\n";
    dbgs() << "    PreIndexInsts (" << Info.PreIndexInsts.size() << "):\n";
    for (auto *I : Info.PreIndexInsts)
      dbgs() << "      " << *I << "\n";
    dbgs() << "    PostIndexInsts (" << Info.PostIndexInsts.size() << "):\n";
    for (auto *I : Info.PostIndexInsts)
      dbgs() << "      " << *I << "\n";
  });

  return true;
}

/// Settle a candidate as a cloned-slice prefetch: analyse the address as an
/// indirection, pick the distances the clone and its reads run at, and fill in
/// \p P. Returns false with \p P untouched where the address does not decompose
/// or the schedule does not come out.
bool UniversalDataPrefetch::tryIndirectPlacement(PrefetchCandidate &C,
                                                 PlacementDecision &P) {
  if (!analyzeIndirectAccess(C, P.Indirect)) {
    LLVM_DEBUG(dbgs() << "  Indirect access analysis failed, skipping\n");
    // No PREFETCH_SKIP here on purpose. The analysis has thirteen ways to give
    // up and each one records its own line; stamping this line over them would
    // put every one of them back into a single bucket, which is what this
    // function used to do and what made 4678 of 502.gcc_r's refusals mute.
    return false;
  }

  const LoadProfileEntry *TargetProfile = getLoadProfile(C.Load);
  if (!TargetProfile || !isDelinquentLoad(*TargetProfile)) {
    LLVM_DEBUG(dbgs() << "  Target load not delinquent, skipping indirect\n");
    PREFETCH_SKIP(NumSkippedDistance);
    return false;
  }

  unsigned IterTime = estimateIterationTime(C.L);
  if (IterTime == 0) {
    PREFETCH_SKIP(NumSkippedDistance);
    return false;
  }

  // A chain recognised by the analysis and not accompanied by an induction
  // variable the slice could advance instead: the schedule is not a distance
  // picked from the latency but the one step of the chain itself. The lead a
  // step buys is bounded -- one to two iterations plus whatever the
  // out-of-order core overlaps on its own -- and a step whose stall is
  // longer than that is not covered, only shortened. Partial cover is still
  // worth having: zlib's hash-chain loop keeps a third of its miss behind a
  // fifteen-instruction body, and the measured win of the same arrangement
  // written by hand was three percent. What is not worth having is a bare
  // chain -- load, test, branch and nothing else -- where the copy's own
  // miss lands on the critical path it was meant to remove. The body has to
  // carry some work for the prefetch to land behind, and its instruction
  // count is asked for that directly rather than a cycles-of-cover equality
  // the profile's worst-case latency would ask for and no loop could give.
  if (P.Indirect.ChainPhi && !P.Indirect.IV) {
    if (IterTime < PrefetchChainMinIteration) {
      LLVM_DEBUG(dbgs() << "  Chain step needs a body to land behind, "
                        << IterTime << " is too little, skipping\n");
      PREFETCH_SKIP(NumSkippedChainCover);
      return false;
    }
    P.Dir = PrefetchDirection::DirectionBChain;
    P.TargetLoop = C.L;
    P.DataDistance = 1;
    P.IterTime = IterTime;
    LLVM_DEBUG(dbgs() << "  [DirectionBChain] one-step copy, iteration "
                      << IterTime << " cycles of body to land behind\n");
    return true;
  }
  if (PrefetchChasePipeLine && P.Indirect.IndexLoads.size() == 1) {
    LoadInst *A = P.Indirect.IndexLoads.front();
    SmallVector<GetElementPtrInst *, 4> ChaseChain;
    Value *Carrier = gepChainRoot(A->getPointerOperand(), ChaseChain);
    if (isChaseCarrier(Carrier, *C.L)) {
      if (IterTime < PrefetchChainMinIteration) {
        LLVM_DEBUG(dbgs() << "  Chase hop needs a body to land behind, "
                          << IterTime << " is too little, skipping\n");
        PREFETCH_SKIP(NumSkippedChainCover);
        return false;
      }
      Value *Tested = nullptr;
      BranchInst *NullBr = findNullGuard(*C.Load, *DT, *C.L, Tested);
      if (!NullBr || Tested->stripPointerCasts() != A) {
        LLVM_DEBUG(dbgs() << "  The source's null test on the chased value "
                          << "does not guard the candidate, skipping\n");
        PREFETCH_SKIP(NumSkippedSafety);
        return false;
      }
      auto *Cmp = cast<ICmpInst>(NullBr->getCondition());
      BasicBlock *NonNullArm = Cmp->getPredicate() == ICmpInst::ICMP_EQ
                                   ? NullBr->getSuccessor(1)
                                   : NullBr->getSuccessor(0);
      auto AvailableAtArm = [&](const Value *V) -> bool {
        auto *I = dyn_cast<Instruction>(V);
        if (!I)
          return true;
        if (I->getParent() == NonNullArm)
          return isa<PHINode>(I);
        return DT->dominates(I->getParent(), NonNullArm);
      };
      bool IndicesAvailable = true;
      for (const GetElementPtrInst *GEP : ChaseChain) {
        for (unsigned K = 1; K < GEP->getNumOperands(); ++K) {
          if (!AvailableAtArm(GEP->getOperand(K))) {
            IndicesAvailable = false;
            break;
          }
        }
        if (!IndicesAvailable)
          break;
      }
      if (!IndicesAvailable) {
        LLVM_DEBUG(dbgs() << "  A slot index is not available at the null "
                             "test's arm, skipping\n");
        PREFETCH_SKIP(NumSkippedSafety);
        return false;
      }
      P.Dir = PrefetchDirection::DirectionBChase;
      P.TargetLoop = C.L;
      P.DataDistance = 1;
      P.IterTime = IterTime;
      LLVM_DEBUG(dbgs() << "  [DirectionBChase] next hop through "
                        << A->getNameOrAsOperand() << ", carried by "
                        << Carrier->getNameOrAsOperand() << ", " << IterTime
                        << " cycles of compare body to land behind\n");
      return true;
    }
  }
  // The data prefetch is always worth issuing: reaching &b[...] means
  // reading a[iv+n], which both codegen paths do ahead of time. What
  // covers the reads the clone itself makes is scheduled below, once the
  // distance it runs at is settled.
  unsigned n = latencyInIterations(*TargetProfile, IterTime);

  unsigned MaxAhead = PrefetchMaxIterationsAhead;
  if (!distanceWithinReach(C.L, n))
    return false;
  if (n > MaxAhead) {
    if (!estimateTripCount(C.L)) {
      LLVM_DEBUG(dbgs() << "  Data distance " << n
                        << " past the cap with no trip count to reach it, "
                           "running the copy one iteration ahead\n");
      n = 1;
    } else {
      LLVM_DEBUG(dbgs() << "  Data distance " << n << " capped at " << MaxAhead
                        << "\n");
      n = MaxAhead;
    }
  }

  // Fit the distance to the trip count before the ring is sized, so that
  // the power-of-two rounding below applies to the result rather than
  // being undone by it.
  if (!fitDistanceToTripCount(C.L, n))
    return false;

  // The ring buffer is indexed once per iteration by the iteration number
  // modulo its size. A size that is not a power of two makes that a real
  // udiv/msub pair, which on Neoverse costs about as much as the miss the
  // prefetch is meant to hide; a power of two makes it an AND.
  //
  // Size and distance cannot be picked independently: slot i%n is read and
  // then rewritten in the same iteration, so the value it yields was
  // stored exactly n iterations earlier. Rounding the ring means rounding
  // the distance.
  {
    PlacementDecision RingProbe = P;
    RingProbe.TargetLoop = C.L;
    RingProbe.DataDistance = n;
    P.UseRingBuffer = shouldUseRingBuffer(RingProbe);
    if (P.UseRingBuffer) {
      unsigned Up = (unsigned)PowerOf2Ceil(n);
      // Growing must not push the candidate past the distance limit, nor
      // past what the trip count leaves covered. Shrinking instead only
      // costs coverage, which isProfitable rechecks.
      unsigned TripCount = estimateTripCount(C.L);
      // Rounding up can very nearly double the lead time -- 140 becomes 256 --
      // and that is only worth having if the loop runs long enough to reach
      // it. An unknown trip count is no evidence that it does, so under
      // PrefetchRingRoundUpNeedsTripCount it rounds down instead. Either way
      // the ring stays a power of two, and shrinking costs only coverage,
      // which isProfitable rechecks.
      bool GrowthFits = Up <= MaxAhead && (!TripCount || Up < TripCount) &&
                        (TripCount || !PrefetchRingRoundUpNeedsTripCount);
      unsigned Before = n;
      n = GrowthFits ? Up : (1u << Log2_32(n));
      LLVM_DEBUG(dbgs() << "  Ring buffer: distance " << Before
                        << " rounded to " << n << "\n");
    }
  }

  // The distance is final here and not before: the trip-count fit and the
  // ring's rounding both move it, and it is the number the clone actually
  // advances by that decides which line the prefetch names. A prefetch inside
  // the line this iteration is reading is not early or late, it is nothing --
  // the demand load brings that line in either way -- and on this path it costs
  // eight instructions an iteration to ask for it.
  if (PrefetchIndirectLineGate) {
    unsigned LineSize = TTI->getCacheLineSize();
    std::optional<uint64_t> Bytes = indirectByteDistance(C, P.Indirect, n);
    if (LineSize && Bytes && *Bytes < LineSize) {
      LLVM_DEBUG(dbgs() << "  Prefetching " << *Bytes << " bytes ahead of a "
                        << LineSize << "-byte line, skipping\n");
      PREFETCH_SKIP(NumSkippedByteDistance);
      return false;
    }
  }

  P.IterTime = IterTime;
  scheduleSliceDistances(P, n, IterTime, MaxAhead);

  BasicBlock *Preheader = C.L->getLoopPreheader();
  if (!Preheader) {
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // Check that loop bounds values dominate the preheader.
  // After unrolling/optimization, EndVal might be computed inside
  // the loop body. Try to hoist it to the preheader, and failing that
  // to rebuild it at the header from the previous iteration's values.
  // If neither works, we skip the boundary check — llvm.prefetch
  // is non-faulting, so out-of-bounds prefetches are harmless.
  // The bound is what the clone's advanced induction variable is clamped to, so
  // it is the end value of the induction variable the slice is actually built
  // on -- P.Indirect.IV -- that is wanted, and not merely some end value of the
  // loop. Where the latch does not name that variable there is still its own
  // recurrence to evaluate, which is what classifyIVBound falls back to; what
  // codegen will do has to be decided here too, or a candidate is accepted now
  // and refused later.
  SCEVExpander BoundProbe(*SE, C.L->getHeader()->getDataLayout(), "prefetch");
  Value *EndVal = nullptr;
  const SCEV *LastVal = nullptr;
  IVBoundRoute Route = classifyIVBound(C.L, P.Indirect.IV, *SE, *DT, BoundProbe,
                                       EndVal, LastVal);
  if (Route == IVBoundRoute::None) {
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }
  bool CanBoundCheck =
      Route == IVBoundRoute::BTC || canUseLoopEndValue(C.L, EndVal) ||
      rebuildAtHeader(C.L, EndVal, /*Builder=*/nullptr,
                      &*C.L->getHeader()->getFirstInsertionPt());

  // Running the slice unclamped is harmless for the prefetch itself,
  // which does not fault, but not for a cloned index load: that is a
  // real dereference, at an address built from an induction variable
  // the loop may never reach.
  if (!CanBoundCheck && !P.Indirect.IndexLoads.empty()) {
    LLVM_DEBUG(dbgs() << "  No loop bound to clamp the index load's "
                         "address to, skipping\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  P.Dir = PrefetchDirection::DirectionBIndirect;
  P.TargetLoop = C.L;
  P.DataDistance = n;
  P.CanBoundCheck = CanBoundCheck;

  LLVM_DEBUG({
    dbgs() << "  [DirectionBIndirect] n=" << n << " IterTime=" << IterTime
           << " DataLat=" << TargetProfile->AvgLatency << "\n";
    for (auto [Idx, IndexLoad] : enumerate(P.Indirect.IndexLoads)) {
      const LoadProfileEntry *IP = getLoadProfile(IndexLoad);
      dbgs() << "    index k=" << P.IndexDistances[Idx]
             << " lat=" << (IP ? IP->AvgLatency : 0) << " " << *IndexLoad
             << "\n";
    }
  });

  return true;
}

/// How many elements a pointer-array object holds, where the object is one
/// of known extent. An alloca's or global's allocated size divided by the
/// element type the consumer loads out of it; zero where the extent is not
/// static. This is the program's own statement of a batch buffer's capacity
/// -- `nodes[NETDEV_MAX_BURST]` in the motivating workload -- and what the
/// batch lead estimate reads in place of a trip count the estimators cannot
/// see.
static uint64_t arrayElementCount(const Value *Base, Type *ElemTy,
                                  const DataLayout &DL) {
  uint64_t Size = 0;
  if (const auto *AI = dyn_cast<AllocaInst>(Base)) {
    if (AI->isArrayAllocation() || !AI->isStaticAlloca())
      return 0;
    Size = DL.getTypeAllocSize(AI->getAllocatedType());
  } else if (const auto *GV = dyn_cast<GlobalVariable>(Base)) {
    if (!GV->hasDefinitiveInitializer())
      return 0;
    Size = DL.getTypeAllocSize(GV->getValueType());
  } else {
    return 0;
  }
  uint64_t ElemSize = DL.getTypeAllocSize(ElemTy);
  if (!ElemSize || Size < ElemSize)
    return 0;
  return Size / ElemSize;
}

/// Settle a candidate as a batch-pipeline prefetch: the load reads a fixed
/// offset through a pointer loaded from an array, and a loop that has already
/// finished stored those pointers. The prefetch goes after each qualifying
/// store, and the lead is the boundary between the loops rather than a
/// distance in either -- which is why this is tried only where the distance
/// schedules have already refused the candidate, and why it does not consult
/// the distance gates at all.
///
/// The shape, and what is asked of it, in order:
///
/// 1. The consumer's address decomposes as `GEP(P, off)` with `off` a
///    compile-time constant, and `P` a plain load from an array whose
///    elements are pointers. `P_arr` is that array's base.
/// 2. A loop A, distinct from the consumer's loop B, stores pointers into
///    `P_arr`, and A's exit dominates B's preheader -- A has always finished
///    by the time B starts. The stores are the program's own; their value
///    operands are exactly the pointers B will dereference.
/// 3. Nothing between A's stores and B's load rewrites `P_arr` or the field
///    at `off` through those pointers. What this direction speculates is
///    nothing at all -- llvm.prefetch does not fault, and the address is a
///    value the program itself computed and stored -- but the *usefulness*
///    of the prefetch still requires the line not to be dirtied in between,
///    which is what the alias check answers.
/// 4. The structural lead from a store to the load is at least the floor.
///    The lead is estimated as B's whole body cost from its header to the
///    load, plus the producing store's block weight share of A -- a floor,
///    not a model: A's remaining iterations and the A-to-B path are the
///    parts of the lead this cannot see statically, and erring low keeps
///    the placement out of loops that follow each other immediately.
bool UniversalDataPrefetch::tryBatchPipelinePlacement(PrefetchCandidate &C,
                                                      PlacementDecision &P) {
  if (!PrefetchBatchPipeline)
    return false;
  if (!C.L)
    return false;
  Loop *B = C.L;
  const DataLayout &DL = F.getDataLayout();

  // 1. The address: a chain of constant-offset GEPs over a pointer-load,
  // summed to a single byte offset from what the array holds. The chain is
  // what a container-of produces: the consumer reads a field of the object
  // the array's element is embedded in -- cmap's nodes[] hold
  // `&rule->cmap_node` and the read is `&rule->flow.mf`, a constant
  // minus-and-plus hop from one to the other -- so the sum may come out
  // negative and that is fine: it is still one fixed offset from the pointer
  // the producer stored. Casts on either side of any link are fine; a variable
  // offset anywhere is not this shape.
  //
  // The load at the bottom may also sit behind a PHI that merges the array's
  // element with the rest of a hash-bucket chain -- CMAP_NODE_FOR_EACH walks
  // `nodes[i]` and then the node's own next pointers, and it is the merge of
  // those two that reaches the field read. The merge is admitted by finding,
  // among the PHI's incoming values, one plain load from the array; the
  // prefetch is then issued for the pointers the producing loop stored,
  // which is the array's own first link -- the typical bucket in the
  // motivating workload holds exactly one node, and the manual patch's own
  // first prefetch is that same link.
  Value *Addr = C.Load->getPointerOperand()->stripPointerCasts();
  APInt ChainOffset(DL.getPointerTypeSizeInBits(Addr->getType()), 0);
  Value *PtrBase = Addr;
  for (unsigned Hops = 0; Hops != 8; ++Hops) {
    PtrBase = PtrBase->stripPointerCasts();
    auto *G = dyn_cast<GEPOperator>(PtrBase);
    if (!G)
      break;
    APInt Step(DL.getPointerTypeSizeInBits(G->getType()), 0);
    if (G->accumulateConstantOffset(DL, Step)) {
      ChainOffset += Step.sextOrTrunc(ChainOffset.getBitWidth());
      PtrBase = G->getPointerOperand();
      continue;
    }
    // A variable index: the field-region iterator, the block loop an
    // unpacked comparison walks over the struct's own words (`mf[i]`). What
    // it addresses is not one line but a span of the object its base names,
    // and the base is what a prefetch can ask for -- the manual patch
    // prefetches exactly that line and lets the loop's own reads carry the
    // rest. One variable step is admitted; the byte sum keeps the constant
    // steps on either side of it.
    bool VarOnly =
        any_of(G->indices(), [](Value *Idx) { return !isa<ConstantInt>(Idx); });
    if (!VarOnly)
      break;
    PtrBase = G->getPointerOperand();
  }
  PtrBase = PtrBase->stripPointerCasts();
  LoadInst *PtrLoad = dyn_cast<LoadInst>(PtrBase);
  if (!PtrLoad) {
    if (auto *Merge = dyn_cast<PHINode>(PtrBase)) {
      for (Value *In : Merge->incoming_values()) {
        In = In->stripPointerCasts();
        if (auto *InLoad = dyn_cast<LoadInst>(In);
            InLoad && InLoad->isSimple()) {
          PtrLoad = InLoad;
          break;
        }
      }
    }
  }
  if (!PtrLoad || !PtrLoad->isSimple()) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  // The offset from what the array holds is the summed chain, settled above
  // and read below; a chain that stopped on a variable offset leaves the
  // load unreachable from the array's element and is refused with the rest
  // of the non-shapes.
  APInt Offset = std::move(ChainOffset).sextOrTrunc(64);

  // The array the pointers come from: the load's own pointer, which may be
  // `P_arr[i]` or `P_arr` itself through a GEP with a non-constant index.
  // What is required of it is only that it is a distinct, findable object:
  // an alloca, a global, or a function argument. The index need not be B's
  // induction variable -- the consumer may walk a derived value -- because
  // the producing loop is found by what it stores, not by how B reads.
  Value *ArrRaw = PtrLoad->getPointerOperand()->stripPointerCasts();
  Value *ArrBase = ArrRaw;
  if (auto *ArrGEP = dyn_cast<GEPOperator>(ArrRaw)) {
    // `P_arr + i`: keep the base, and require every index constant except
    // at most one -- the element selector.
    unsigned NonConst = 0;
    for (Value *Idx : ArrGEP->indices())
      if (!isa<ConstantInt>(Idx))
        ++NonConst;
    if (NonConst > 1) {
      PREFETCH_SKIP(NumSkippedBatchShape);
      return false;
    }
    ArrBase = ArrGEP->getPointerOperand()->stripPointerCasts();
  }
  if (!isa<AllocaInst>(ArrBase) && !isa<GlobalVariable>(ArrBase) &&
      !isa<Argument>(ArrBase)) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 2. Find the producing loop: a loop distinct from B whose blocks contain
  // stores of pointers into ArrBase's object, and some exit of which
  // reaches B's entry (B's preheader, or B's header where there is no
  // preheader).
  BasicBlock *BEntry = B->getLoopPreheader();
  if (!BEntry)
    BEntry = B->getHeader();
  MemoryLocation ArrLoc = MemoryLocation::get(PtrLoad);

  struct FoundStore {
    StoreInst *SI;
    BasicBlock *BB;
  };
  SmallVector<FoundStore, 4> Stores;
  SmallPtrSet<BasicBlock *, 8> ProducingBlocks;
  for (Loop *A : *LI) {
    if (A == B || A->contains(B) || B->contains(A))
      continue;
    // A and B must run in the same invocation, B after A: some exit of A
    // reaches B's entry, exactly as the struct-field form asks. "Before"
    // still cannot demand that every exit of A dominate B's entry -- the
    // cmap shape has a guard around the producing walk that skips it on an
    // empty key mask, and the path around the guard skips the consumer
    // too. A skipped producer simply never emits its prefetch -- the
    // prefetch lives after the store and cannot fault on its own -- so a
    // path around A costs coverage, never correctness. What the check
    // rejects is the real waste: A after B, or A and B as alternatives on
    // disjoint branches, where the prefetches could never serve B at all.
    SmallVector<BasicBlock *, 4> AExits;
    A->getUniqueExitBlocks(AExits);
    bool ReachesB = false;
    {
      SmallPtrSet<BasicBlock *, 32> Visited;
      SmallVector<BasicBlock *, 32> Stack;
      for (BasicBlock *EB : AExits) {
        if (EB == BEntry)
          ReachesB = true;
        if (Visited.insert(EB).second)
          Stack.push_back(EB);
      }
      while (!ReachesB && !Stack.empty()) {
        BasicBlock *BB = Stack.pop_back_val();
        for (BasicBlock *Succ : successors(BB)) {
          if (Succ == BEntry) {
            ReachesB = true;
            break;
          }
          if (Visited.insert(Succ).second)
            Stack.push_back(Succ);
        }
      }
    }
    if (!ReachesB)
      continue;
    for (BasicBlock *BB : A->blocks()) {
      for (Instruction &I : *BB) {
        auto *SI = dyn_cast<StoreInst>(&I);
        if (!SI || !SI->isSimple())
          continue;
        if (!SI->getValueOperand()->getType()->isPointerTy())
          continue;
        // A store of a pointer, into the array object. The store's own
        // pointer operand may be `P_arr + j` in any spelling; the alias
        // query answers it -- must- and may-alias are the same "the store
        // reaches the array object" question at this granularity, and
        // what is refused here is only a store somewhere else entirely.
        MemoryLocation SLoc = MemoryLocation::get(SI);
        if (AA->isNoAlias(SLoc, ArrLoc))
          continue;
        // The stored value must be a pointer of the type B loads out of the
        // array -- the same element type, or the check below would match
        // stores of a different granularity into the same object.
        if (SI->getValueOperand()->getType() != PtrLoad->getType())
          continue;
        Stores.push_back({SI, BB});
        ProducingBlocks.insert(BB);
      }
    }
  }
  if (Stores.empty()) {
    // No same-function producing loop. The array may be filled by a callee:
    // a call in this function, ahead of B, that takes the array as a pointer
    // argument, returns the mask the consumer's loop walks, and stores
    // pointers into that argument inside its own body. This is the shape the
    // motivating workload actually has -- cmap_find_batch fills `nodes[]`
    // and returns `found_map`, and the verification loop walks that mask --
    // and it is why the same-function search above found nothing under both
    // LTO and not.
    //
    // The scan walks the dominator chain from B's entry towards the
    // function entry: those blocks have certainly run before B, each once,
    // and a call found there is unconditional on every path to B.
    CallBase *FillCall = nullptr;
    for (BasicBlock *ScanBB = BEntry; ScanBB && !FillCall;
         ScanBB = DT->getNode(ScanBB) && DT->getNode(ScanBB)->getIDom()
                      ? DT->getNode(ScanBB)->getIDom()->getBlock()
                      : nullptr) {
      for (Instruction &I : *ScanBB) {
        auto *CB = dyn_cast<CallBase>(&I);
        if (!CB)
          continue;
        // The array must be one of the call's pointer arguments.
        std::optional<unsigned> ArrayArg;
        for (unsigned AI = 0; AI < CB->arg_size(); ++AI) {
          if (CB->getArgOperand(AI)->stripPointerCasts() == ArrBase) {
            ArrayArg = AI;
            break;
          }
        }
        if (!ArrayArg)
          continue;
        Function *Callee = CB->getCalledFunction();
        if (!Callee || Callee->isDeclaration())
          continue;
        // The callee must store pointers into that argument through a
        // non-constant index -- the fill of an array, not the write of one
        // fixed slot. A constant-index store is some other structure's
        // business and does not make the callee a batch producer.
        // The callee's stores go through its FORMAL argument; comparing
        // them against the callsite's actual never matches -- the two are
        // different values in different functions, and the callsite form
        // never fired until this read the formal.
        Value *ArgV = Callee->getArg(*ArrayArg);
        bool StoresInto = false;
        for (BasicBlock &CBB : *Callee) {
          for (Instruction &CI : CBB) {
            auto *CS = dyn_cast<StoreInst>(&CI);
            if (!CS || !CS->isSimple())
              continue;
            if (!CS->getValueOperand()->getType()->isPointerTy())
              continue;
            Value *SP = CS->getPointerOperand()->stripPointerCasts();
            auto *SG = dyn_cast<GEPOperator>(SP);
            if (!SG)
              continue;
            if (SG->getPointerOperand()->stripPointerCasts() != ArgV)
              continue;
            bool VarIdx = any_of(SG->indices(), [](Value *Idx) {
              return !isa<ConstantInt>(Idx);
            });
            if (VarIdx) {
              StoresInto = true;
              break;
            }
          }
          if (StoresInto)
            break;
        }
        if (!StoresInto)
          continue;
        FillCall = CB;
        break;
      }
    }
    if (!FillCall) {
      PREFETCH_SKIP(NumSkippedBatchShape);
      return false;
    }
    // The mask the prefetch loop walks is the call's return value. What the
    // consumer iterates must be derived from it -- a mask the callee did not
    // return would walk slots the callee never filled, and prefetching
    // those is prefetching stale pointers. The check is reachability from
    // the return value to the candidate's loop: any value the loop's
    // control reads that traces back to the call.
    Value *MaskV = FillCall;
    if (!MaskV->getType()->isIntegerTy()) {
      PREFETCH_SKIP(NumSkippedBatchShape);
      return false;
    }
    bool MaskReachesLoop = false;
    for (BasicBlock *BB : B->blocks()) {
      for (Instruction &I : *BB) {
        for (Value *Op : I.operand_values()) {
          if (Op == MaskV) {
            MaskReachesLoop = true;
            break;
          }
        }
        if (MaskReachesLoop)
          break;
      }
      if (MaskReachesLoop)
        break;
    }
    if (!MaskReachesLoop) {
      PREFETCH_SKIP(NumSkippedBatchShape);
      return false;
    }
    P.BatchCall = FillCall;
    P.BatchMask = MaskV;
    P.BatchArr = ArrBase;
    P.BatchElemTy = PtrLoad->getType();
  }

  // 3. Nothing between the producing stores and the consuming load rewrites
  //    the array. The window is the producing blocks themselves and B's
  //    blocks up to the load; whatever separates A from B runs between two
  //    loops of the same function and cannot be a store to a local array
  //    without showing in either -- the honest version of this check is
  //    per-block may-write against the array object, as the ring-buffer
  //    path does for its index array. A writer to the *field* at Offset is
  //    not refused: the prefetch is early, not wrong, when the program
  //    writes the field before reading it -- that store itself brings the
  //    line in.
  // The producing stores themselves are not writers in this sense --
  // writing the array is what producing means -- so every one of them is
  // skipped, and only some other may-write against the array turns the
  // candidate away.
  SmallPtrSet<const Instruction *, 8> ProducingStores;
  for (FoundStore &FS : Stores)
    ProducingStores.insert(FS.SI);
  for (BasicBlock *BB : ProducingBlocks) {
    for (Instruction &I : *BB) {
      if (ProducingStores.count(&I))
        continue;
      // An ordered atomic load answers mayWriteToMemory() with true -- LLVM
      // models its acquire/release ordering as a may-write -- and a memory
      // fence answers it with true as well because AliasAnalysis cannot
      // clear anything against one. Neither instruction rewrites the array
      // or the field behind the pointers; only an actual writer can make
      // what the prefetch brought in stale.
      if (isa<LoadInst>(I) || isa<FenceInst>(I) || !I.mayWriteToMemory())
        continue;
      if (isModSet(AA->getModRefInfo(&I, ArrLoc))) {
        LLVM_DEBUG(dbgs() << "  [Batch] Writer to the array in the producing "
                          << "loop: " << I << "\n");
        PREFETCH_SKIP(NumSkippedBatchAlias);
        return false;
      }
    }
  }
  // The blocks from B's header up to the load's block, and the load's own
  // block up to the load itself, must not rewrite the array either; the
  // field through the pointers may only be rewritten by something AA cannot
  // clear, and the prefetch is early, not wrong, when the program writes the
  // field before reading it -- that store itself brings the line. So only
  // the array is protected here; a field writer between the loops wastes a
  // prefetch but never lies to the consumer.
  //
  // The load's own block is walked only up to the load: a store below the
  // load in the same block rewrites the array after B has read it, which
  // the next batch's producer will answer for, not this placement.
  for (BasicBlock *BB : B->blocks()) {
    for (Instruction &I : *BB) {
      if (BB == C.Load->getParent() && &I == C.Load)
        break;
      // An ordered atomic load answers mayWriteToMemory() with true -- LLVM
      // models its acquire/release ordering as a may-write -- and a memory
      // fence answers it with true as well because AliasAnalysis cannot
      // clear anything against one. Neither instruction rewrites the array
      // or the field behind the pointers; only an actual writer can make
      // what the prefetch brought in stale.
      if (isa<LoadInst>(I) || isa<FenceInst>(I) || !I.mayWriteToMemory())
        continue;
      if (isModSet(AA->getModRefInfo(&I, ArrLoc))) {
        LLVM_DEBUG(dbgs() << "  [Batch] Writer to the array in the consuming "
                          << "loop: " << I << "\n");
        PREFETCH_SKIP(NumSkippedBatchAlias);
        return false;
      }
    }
  }

  // 4. The structural lead: the store sits in the producing loop, the load
  //    in the consuming one, and what separates them is the whole of the
  //    producing loop's remainder, whatever is between the loops, and B's
  //    own progress from its header to the reader -- which for a batch
  //    shape is on average half of B's entire run, the reader walking the
  //    same array the producer filled. Three floors on that, each honest
  //    in a different way:
  //      - B's iteration cost times its trip count estimate, where SCEV or
  //        the profile can give one;
  //      - half the array's declared element count times B's iteration
  //        cost, where the array is an alloca or global of known size --
  //        the program's own statement of the batch's extent (OVS's
  //        `nodes[NETDEV_MAX_BURST]` is exactly this);
  //      - the producing loop's own iteration cost.
  //    All three err low: A's remaining iterations and the A-to-B path only
  //    add to the lead.
  unsigned BIters = estimateIterationTime(B);
  unsigned BTrip = estimateTripCount(B);
  uint64_t Lead64 = 0;
  if (BTrip)
    Lead64 += (uint64_t)BIters * BTrip;
  if (uint64_t Elems = arrayElementCount(ArrBase, PtrLoad->getType(), DL))
    Lead64 += (uint64_t)BIters * (Elems / 2);
  unsigned Lead = (unsigned)std::min<uint64_t>(Lead64, 1u << 20);
  for (FoundStore &FS : Stores)
    if (Loop *AL = LI->getLoopFor(FS.BB))
      Lead = std::max(Lead, estimateIterationTime(AL));
  if (Lead < PrefetchBatchMinLead) {
    LLVM_DEBUG(dbgs() << "  [Batch] Structural lead " << Lead << " below floor "
                      << PrefetchBatchMinLead << "\n");
    PREFETCH_SKIP(NumSkippedBatchLead);
    return false;
  }

  // Settle the placement. TargetLoop is the consuming loop -- that is whose
  // misses are being hidden -- and the prefetches are issued in the
  // producing blocks, after each store, recorded in BatchStores. Everything
  // a same-loop placement would have left on the decision is cleared: this
  // placement has no schedule, and a residue from the indirect attempt that
  // preceded it would be read by the budget's retry logic as prefetches
  // that could be given up, which nothing here issued.
  P.Dir = PrefetchDirection::DirectionBBatch;
  P.TargetLoop = B;
  P.Distance = 0;
  P.IterTime = 0;
  P.IndexDistances.clear();
  P.DeepDistances.clear();
  P.DataDistance = 0;
  P.UseRingBuffer = false;
  P.Indirect = IndirectAccessInfo();
  P.CalleeSlice.reset();
  P.BatchOffset = std::move(Offset);
  P.BatchLead = Lead;
  P.BatchStores.clear();
  for (FoundStore &FS : Stores) {
    // The insertion point is the store itself: the prefetch goes right
    // after it, where the stored pointer is a live value.
    P.BatchStores.push_back({FS.SI, FS.BB, 0});
  }

  LLVM_DEBUG(dbgs() << "  [DirectionBBatch] consumer loop "
                    << B->getHeader()->getName() << ", " << P.BatchStores.size()
                    << " producing store(s), offset "
                    << P.BatchOffset.getSExtValue() << ", lead " << Lead
                    << (P.BatchCall ? ", producing callee" : "") << "\n");
  return true;
}

/// The Layer-2 form of the batch pipeline: the consuming load is in a callee,
/// reached through an argument the caller fills a batch with.
///
/// The motivating shape, in full: `lookup_impl` calls `cmap_find_batch`,
/// which fills `nodes[]` and returns `found_map`; the verification loop then
/// calls `netdev_rule_matches_key(rule, ...)` per candidate, and inside that
/// callee the delinquent load reads `rule->flow.mf[i]` -- a field of the
/// argument at a fixed offset, through a field-region iterator. The callee's
/// own view has no array, which is why the Layer-1 recognizer never fires:
/// the candidate reaches the pass as cross-function, on the caller's loop.
///
/// What the caller can see, and what this asks of it:
///   1. the callee load's address chain, stripped of casts, GEPs and one
///      variable index, lands on a callee *argument* -- the pointer the
///      field hangs off -- and the summed constant offsets are the field's
///      distance from it;
///   2. at the call site, that argument's value is the same chain-merge PHI
///      the Layer-1 recognizer admits: one incoming value a plain load from
///      an array of pointers, the rest the hash-bucket chain; the array is
///      the batch's own, an alloca, global or argument of the caller;
///   3. a call ahead of the consuming loop takes the array as an argument
///      and returns the mask the loop walks -- the fill, as in the Layer-1
///      cross-function form;
///   4. the structural lead, as ever, is a floor from the array's declared
///      extent and the consuming loop's own trip.
///
/// The prefetch is the callsite mask-walk loop of the existing batch
/// codegen, at the callee load's field offset from the array's pointers --
/// where the manual patch put it, minus the domain knowledge.
bool UniversalDataPrefetch::tryBatchPipelineL2(PrefetchCandidate &C,
                                               PlacementDecision &P) {
  if (!PrefetchBatchPipeline)
    return false;
  if (C.Layer != CandidateLayer::CrossFunction || !C.CallSite || !C.L)
    return false;
  Loop *B = C.L;
  Function *Callee = C.CallSite->getCalledFunction();
  if (!Callee || Callee->isDeclaration())
    return false;
  const DataLayout &DL = F.getDataLayout();
  LLVM_DEBUG(dbgs() << "  [BatchL2] trying callee load " << *C.Load << " in "
                    << Callee->getName() << "\n");

  // 1. The callee load's chain down to an argument, with the summed constant
  //    offset and at most one variable index step, mirroring the Layer-1
  //    chain walk. The bottom must be an Argument of the callee -- anything
  //    else is a value the callee computed or loaded, and its connection to
  //    the batch is not one this can see.
  Value *Addr = C.Load->getPointerOperand()->stripPointerCasts();
  APInt FieldOff(DL.getPointerTypeSizeInBits(Addr->getType()), 0);
  Value *Bottom = Addr;
  for (unsigned Hops = 0; Hops != 8; ++Hops) {
    Bottom = Bottom->stripPointerCasts();
    auto *G = dyn_cast<GEPOperator>(Bottom);
    if (!G)
      break;
    APInt Step(DL.getPointerTypeSizeInBits(G->getType()), 0);
    if (G->accumulateConstantOffset(DL, Step)) {
      FieldOff += Step.sextOrTrunc(FieldOff.getBitWidth());
      Bottom = G->getPointerOperand();
      continue;
    }
    if (!any_of(G->indices(),
                [](Value *Idx) { return !isa<ConstantInt>(Idx); }))
      break;
    Bottom = G->getPointerOperand();
  }
  Bottom = Bottom->stripPointerCasts();
  auto *Arg = dyn_cast<Argument>(Bottom);
  if (!Arg || Arg->getParent() != Callee) {
    LLVM_DEBUG(dbgs() << "  [BatchL2] chain bottom is not a callee arg: "
                      << *Bottom << "\n");
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 2. At the call site, the argument's value: the chain-merge PHI with an
  //    array-element load among its incoming values, or that load itself.
  //    The array base and the element type come off the load as in Layer 1.
  Value *ArgV = C.CallSite->getArgOperand(Arg->getArgNo());
  if (!ArgV)
    return false;
  ArgV = ArgV->stripPointerCasts();
  LoadInst *ElemLoad = dyn_cast<LoadInst>(ArgV);
  if (!ElemLoad) {
    if (auto *Merge = dyn_cast<PHINode>(ArgV)) {
      for (Value *In : Merge->incoming_values()) {
        In = In->stripPointerCasts();
        if (auto *InLoad = dyn_cast<LoadInst>(In);
            InLoad && InLoad->isSimple() && InLoad->getFunction() == &F) {
          ElemLoad = InLoad;
          break;
        }
      }
    }
  }
  if (!ElemLoad || ElemLoad->getFunction() != &F || !ElemLoad->isSimple()) {
    LLVM_DEBUG(dbgs() << "  [BatchL2] no array-element load at the call "
                      << "site arg: "
                      << (ArgV ? *ArgV : *C.CallSite->getArgOperand(0))
                      << "\n");
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // The array object, as in Layer 1.
  Value *ArrRaw = ElemLoad->getPointerOperand()->stripPointerCasts();
  Value *ArrBase = ArrRaw;
  if (auto *ArrGEP = dyn_cast<GEPOperator>(ArrRaw)) {
    unsigned NonConst = 0;
    for (Value *Idx : ArrGEP->indices())
      if (!isa<ConstantInt>(Idx))
        ++NonConst;
    if (NonConst > 1) {
      PREFETCH_SKIP(NumSkippedBatchShape);
      return false;
    }
    ArrBase = ArrGEP->getPointerOperand()->stripPointerCasts();
  }
  if (!isa<AllocaInst>(ArrBase) && !isa<GlobalVariable>(ArrBase) &&
      !isa<Argument>(ArrBase)) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 3. The fill call: as in the Layer-1 cross-function form, a call ahead of
  //    the consuming loop that takes the array as an argument and stores
  //    pointers into it through a non-constant index; the mask it returns is
  //    what the consuming loop reads.
  BasicBlock *BEntry = B->getLoopPreheader();
  if (!BEntry)
    BEntry = B->getHeader();
  CallBase *FillCall = nullptr;
  for (BasicBlock *ScanBB = BEntry; ScanBB && !FillCall;
       ScanBB = DT->getNode(ScanBB) && DT->getNode(ScanBB)->getIDom()
                    ? DT->getNode(ScanBB)->getIDom()->getBlock()
                    : nullptr) {
    for (Instruction &I : *ScanBB) {
      auto *CB = dyn_cast<CallBase>(&I);
      if (!CB || CB == C.CallSite)
        continue;
      std::optional<unsigned> ArrayArg;
      for (unsigned AI = 0; AI < CB->arg_size(); ++AI) {
        if (CB->getArgOperand(AI)->stripPointerCasts() == ArrBase) {
          ArrayArg = AI;
          break;
        }
      }
      if (!ArrayArg)
        continue;
      Function *FillCallee = CB->getCalledFunction();
      if (!FillCallee || FillCallee->isDeclaration())
        continue;
      // As in the Layer-1 callsite form: the callee's stores go through
      // the formal argument, not the callsite's actual.
      Value *ArgPtr = FillCallee->getArg(*ArrayArg);
      bool StoresInto = false;
      for (BasicBlock &CBB : *FillCallee) {
        for (Instruction &CI : CBB) {
          auto *CS = dyn_cast<StoreInst>(&CI);
          if (!CS || !CS->isSimple())
            continue;
          if (!CS->getValueOperand()->getType()->isPointerTy())
            continue;
          Value *SP = CS->getPointerOperand()->stripPointerCasts();
          auto *SG = dyn_cast<GEPOperator>(SP);
          if (!SG)
            continue;
          if (SG->getPointerOperand()->stripPointerCasts() != ArgPtr)
            continue;
          if (any_of(SG->indices(),
                     [](Value *Idx) { return !isa<ConstantInt>(Idx); })) {
            StoresInto = true;
            break;
          }
        }
        if (StoresInto)
          break;
      }
      if (StoresInto) {
        FillCall = CB;
        break;
      }
    }
  }
  if (!FillCall) {
    LLVM_DEBUG({
      dbgs() << "  [BatchL2] no fill call found for the array " << *ArrBase
             << "; scanned the dominator chain:";
      for (BasicBlock *ScanBB = BEntry; ScanBB;
           ScanBB = DT->getNode(ScanBB) && DT->getNode(ScanBB)->getIDom()
                        ? DT->getNode(ScanBB)->getIDom()->getBlock()
                        : nullptr)
        dbgs() << " " << ScanBB->getName();
      dbgs() << "\n";
    });
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  Value *MaskV = FillCall;
  if (!MaskV->getType()->isIntegerTy()) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  // The mask must reach the consuming loop. The candidate's own loop may be
  // nested inside the loop that walks the mask -- a chain walk inside a
  // found_map iteration, exactly the motivating shape -- so the blocks
  // asked are the candidate loop's and every enclosing one's, up to the
  // function's loops that contain the fill call.
  bool MaskReachesLoop = false;
  for (Loop *Walk = B; Walk && !MaskReachesLoop; Walk = Walk->getParentLoop())
    for (BasicBlock *BB : Walk->blocks()) {
      for (Instruction &I : *BB) {
        if (is_contained(I.operands(), MaskV)) {
          MaskReachesLoop = true;
          break;
        }
      }
      if (MaskReachesLoop)
        break;
    }
  if (!MaskReachesLoop) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 4. The lead floor, as in Layer 1.
  unsigned BIters = estimateIterationTime(B);
  unsigned BTrip = estimateTripCount(B);
  uint64_t Lead64 = 0;
  if (BTrip)
    Lead64 += (uint64_t)BIters * BTrip;
  if (uint64_t Elems = arrayElementCount(ArrBase, ElemLoad->getType(), DL))
    Lead64 += (uint64_t)BIters * (Elems / 2);
  unsigned Lead = (unsigned)std::min<uint64_t>(Lead64, 1u << 20);
  if (Lead < PrefetchBatchMinLead) {
    LLVM_DEBUG(dbgs() << "  [BatchL2] lead " << Lead << " under floor\n");
    PREFETCH_SKIP(NumSkippedBatchLead);
    return false;
  }

  P.Dir = PrefetchDirection::DirectionBBatch;
  P.TargetLoop = B;
  P.Distance = 0;
  P.IterTime = 0;
  P.IndexDistances.clear();
  P.DeepDistances.clear();
  P.DataDistance = 0;
  P.UseRingBuffer = false;
  P.Indirect = IndirectAccessInfo();
  P.CalleeSlice.reset();
  P.BatchOffset = std::move(FieldOff).sextOrTrunc(64);
  P.BatchLead = Lead;
  P.BatchStores.clear();
  P.BatchCall = FillCall;
  P.BatchMask = MaskV;
  P.BatchArr = ArrBase;
  P.BatchElemTy = ElemLoad->getType();

  LLVM_DEBUG(dbgs() << "  [DirectionBBatch-L2] callee load at +"
                    << P.BatchOffset.getSExtValue() << " off its arg; fill "
                    << *FillCall << "; lead " << Lead << "\n");
  return true;
}

/// The struct-field cross-function batch: the consuming load sits in a
/// callee, and the pointer it dereferences comes from a field of a batch
/// element of the caller's array. The callee receives the element's
/// address as an argument, loads the pointer from a fixed field offset in
/// it, and dereferences that pointer at another fixed offset; the caller's
/// producing loop stores the pointers into the same field of the same
/// array's elements.
///
/// The motivating shape is OVS dpif-netdev's execute path, the manual patch
/// 0002's own: dp_netdev_queue_batches' loop runs `batches[n].flow = flow`;
/// the consuming loop calls packet_batch_per_flow_execute(&batches[i]);
/// inside that callee `flow = batch->flow` is loaded and the flow's stats
/// fields at fixed offsets are read-modify-written. The callee's own view
/// has no array -- its argument is one element's address -- and the
/// caller's view has no load -- the dereference is inside the callee --
/// so neither the Layer-1 nor the Layer-2 recognizer can fire, and the
/// alias engine cannot be asked either, the two locations living in
/// different functions.
///
/// What is asked instead, in order:
///   1. the callee load's chain: constant-offset GEPs over a simple
///      pointer load whose own pointer is constant-offset GEPs off a
///      callee argument; the field offset and the dereference offset both
///      fall out of the two walks;
///   2. at the call site, that argument's value is a GEP over an alloca,
///      global or argument of the caller with at most one variable index
///      -- the element address into the batch array;
///   3. a loop distinct from the consuming loop, some exit of which
///      reaches its entry, stores pointers through the same field offset into
///      the same array -- matched structurally: rooted at the array base, at
///      most one variable index, constant tail equal to the field offset. The
///      structural match asks the exact question the alias engine would,
///      made answerable by pinning the spelling rather than the
///      provenance, which the two functions make incomparable;
///   4. nothing structurally visible rewrites that field between the
///      producing blocks and the call, and the structural lead clears the
///      floor, both as in the Layer-1 form.
///
/// The prefetch goes after each producing store, on the stored pointer
/// itself: that pointer is a live value right there, and `stored + off` is
/// the line the callee will want. Nothing is speculated -- the address is
/// a value the program computed, and llvm.prefetch does not fault.
bool UniversalDataPrefetch::tryBatchPipelineStructField(PrefetchCandidate &C,
                                                        PlacementDecision &P) {
  if (!PrefetchBatchPipeline)
    return false;
  if (C.Layer != CandidateLayer::CrossFunction || !C.CallSite || !C.L)
    return false;
  Loop *B = C.L;
  Function *Callee = C.CallSite->getCalledFunction();
  if (!Callee || Callee->isDeclaration())
    return false;
  const DataLayout &DL = F.getDataLayout();

  // 1. The callee chain: constant-offset GEPs down to the pointer load;
  //    the load's own pointer: constant-offset GEPs off a callee argument.
  //    A variable index anywhere is not this shape.
  Value *Addr = C.Load->getPointerOperand()->stripPointerCasts();
  APInt ChainOffset(DL.getPointerTypeSizeInBits(Addr->getType()), 0);
  Value *PtrBase = Addr;
  for (unsigned Hops = 0; Hops != 8; ++Hops) {
    PtrBase = PtrBase->stripPointerCasts();
    auto *G = dyn_cast<GEPOperator>(PtrBase);
    if (!G)
      break;
    APInt Step(DL.getPointerTypeSizeInBits(G->getType()), 0);
    if (!G->accumulateConstantOffset(DL, Step))
      break;
    ChainOffset += Step.sextOrTrunc(ChainOffset.getBitWidth());
    PtrBase = G->getPointerOperand();
  }
  PtrBase = PtrBase->stripPointerCasts();
  LoadInst *FieldLoad = dyn_cast<LoadInst>(PtrBase);
  if (!FieldLoad || !FieldLoad->isSimple()) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  APInt Offset = std::move(ChainOffset).sextOrTrunc(64);

  Value *FieldPtr = FieldLoad->getPointerOperand()->stripPointerCasts();
  APInt FieldOff(DL.getPointerTypeSizeInBits(Addr->getType()), 0);
  Value *Bottom = FieldPtr;
  for (unsigned Hops = 0; Hops != 8; ++Hops) {
    Bottom = Bottom->stripPointerCasts();
    auto *G = dyn_cast<GEPOperator>(Bottom);
    if (!G)
      break;
    APInt Step(DL.getPointerTypeSizeInBits(G->getType()), 0);
    if (!G->accumulateConstantOffset(DL, Step))
      break;
    FieldOff += Step.sextOrTrunc(FieldOff.getBitWidth());
    Bottom = G->getPointerOperand();
  }
  Bottom = Bottom->stripPointerCasts();
  auto *Arg = dyn_cast<Argument>(Bottom);
  if (!Arg || Arg->getParent() != Callee) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 2. The call site: the argument's value is the element address, a GEP
  //    over the caller's array with at most one variable index among
  //    constants.
  Value *CallArg = C.CallSite->getArgOperand(Arg->getArgNo());
  if (!CallArg) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  CallArg = CallArg->stripPointerCasts();
  auto *EG = dyn_cast<GEPOperator>(CallArg);
  if (!EG) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  unsigned ENonConst = 0;
  for (Value *Idx : EG->indices())
    if (!isa<ConstantInt>(Idx))
      ++ENonConst;
  if (ENonConst > 1) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }
  Value *ArrBase = EG->getPointerOperand()->stripPointerCasts();
  if (!isa<AllocaInst>(ArrBase) && !isa<GlobalVariable>(ArrBase) &&
      !(isa<Argument>(ArrBase) && cast<Argument>(ArrBase)->getParent() == &F)) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 3. The producing loops: as in the Layer-1 form, a loop distinct from
  //    B some exit of which reaches B's entry, storing pointers into
  //    the array
  //    -- matched structurally at the field: rooted at ArrBase, at most
  //    one variable index, constant tail equal to the field offset.
  BasicBlock *BEntry = B->getLoopPreheader();
  if (!BEntry)
    BEntry = B->getHeader();

  // Decompose a pointer as (element GEP over ArrBase, at most one
  // variable index) followed by constant-offset GEPs; the tail is the
  // summed constants. Returns whether the decomposition holds.
  auto DecomposeFieldStore = [&](Value *Ptr, APInt &Tail) -> bool {
    Tail = APInt(FieldOff.getBitWidth(), 0);
    Value *V = Ptr->stripPointerCasts();
    for (unsigned Hops = 0; Hops != 8; ++Hops) {
      auto *G = dyn_cast<GEPOperator>(V);
      if (!G)
        break;
      APInt Step(DL.getPointerTypeSizeInBits(G->getType()), 0);
      if (!G->accumulateConstantOffset(DL, Step))
        break; // a variable index: only the element selector, next
      Tail += Step.sextOrTrunc(Tail.getBitWidth());
      V = G->getPointerOperand()->stripPointerCasts();
    }
    auto *Base = dyn_cast<GEPOperator>(V);
    if (!Base)
      return false;
    if (Base->getPointerOperand()->stripPointerCasts() != ArrBase)
      return false;
    unsigned NonConst = 0;
    for (Value *Idx : Base->indices())
      if (!isa<ConstantInt>(Idx))
        ++NonConst;
    return NonConst <= 1;
  };

  struct FoundStore {
    StoreInst *SI;
    BasicBlock *BB;
  };
  SmallVector<FoundStore, 4> Stores;
  SmallPtrSet<BasicBlock *, 8> ProducingBlocks;
  for (Loop *A : *LI) {
    if (A == B || A->contains(B) || B->contains(A))
      continue;
    // A and B must run in the same invocation, B after A: some exit of
    // A reaches B's entry. The prefetch itself needs no more than that:
    // it goes after A's own stores, on the stored value, and is
    // semantically a no-op -- the ordering is asked for profit alone,
    // and the data dependence of a correct program already forces every
    // batch B consumes to have been stored first. What this check
    // rejects is the real waste: A and B as alternatives on disjoint
    // branches, where the prefetches could never serve B at all. A
    // per-path formulation ("every path to B passes through an exit of
    // A") asks more than that, and more than the CFG can answer: the
    // zero-trip guard around the producing loop leaves B uniterated on
    // exactly the paths that bypass A, but only the guard operands --
    // data, not structure -- can say so.
    SmallVector<BasicBlock *, 4> AExits;
    A->getUniqueExitBlocks(AExits);
    bool ReachesB = false;
    {
      SmallPtrSet<BasicBlock *, 32> Visited;
      SmallVector<BasicBlock *, 32> Stack;
      for (BasicBlock *EB : AExits) {
        if (EB == BEntry)
          ReachesB = true;
        if (Visited.insert(EB).second)
          Stack.push_back(EB);
      }
      while (!ReachesB && !Stack.empty()) {
        BasicBlock *BB = Stack.pop_back_val();
        for (BasicBlock *Succ : successors(BB)) {
          if (Succ == BEntry) {
            ReachesB = true;
            break;
          }
          if (Visited.insert(Succ).second)
            Stack.push_back(Succ);
        }
      }
    }
    if (!ReachesB) {
      continue;
    }
    for (BasicBlock *BB : A->blocks()) {
      for (Instruction &I : *BB) {
        auto *SI = dyn_cast<StoreInst>(&I);
        if (!SI || !SI->isSimple())
          continue;
        if (SI->getValueOperand()->getType() != FieldLoad->getType())
          continue;
        APInt Tail(FieldOff.getBitWidth(), 0);
        if (!DecomposeFieldStore(SI->getPointerOperand(), Tail))
          continue;
        if (Tail != FieldOff)
          continue;
        Stores.push_back({SI, BB});
        ProducingBlocks.insert(BB);
      }
    }
  }
  if (Stores.empty()) {
    PREFETCH_SKIP(NumSkippedBatchShape);
    return false;
  }

  // 4. Nothing structurally visible rewrites the field between the
  //    producing stores and the call. A store rewrites it when it roots
  //    at the array in the element form and its constant tail overlaps
  //    the field's extent; a call rewrites it when an argument rooted at
  //    the array names an offset below the field's end -- what the callee
  //    does through that argument starts there. A pointer not rooted at
  //    the array cannot reach the field of an alloca at all, and for a
  //    global or an argument base this is the same under-approximation
  //    the structural producer match already makes: the cost of a missed
  //    writer is a wasted prefetch, never a wrong one.
  uint64_t FieldSize = DL.getTypeStoreSize(FieldLoad->getType());
  auto WritesField = [&](Instruction &I) -> bool {
    if (auto *SI = dyn_cast<StoreInst>(&I)) {
      if (!SI->isSimple())
        return true;
      APInt Tail(FieldOff.getBitWidth(), 0);
      if (!DecomposeFieldStore(SI->getPointerOperand(), Tail))
        return false;
      uint64_t Sz = DL.getTypeStoreSize(SI->getValueOperand()->getType());
      return Tail.getSExtValue() <
                 (int64_t)(FieldOff.getSExtValue() + FieldSize) &&
             (Tail.getSExtValue() + (int64_t)Sz) > FieldOff.getSExtValue();
    }
    auto *CB = dyn_cast<CallBase>(&I);
    if (!CB)
      return false;
    for (Value *Op : CB->args()) {
      if (!Op->getType()->isPointerTy())
        continue;
      APInt Tail(FieldOff.getBitWidth(), 0);
      if (!DecomposeFieldStore(Op, Tail))
        continue;
      if (Tail.getSExtValue() < (int64_t)(FieldOff.getSExtValue() + FieldSize))
        return true;
    }
    return false;
  };
  SmallPtrSet<const Instruction *, 8> ProducingStores;
  for (FoundStore &FS : Stores)
    ProducingStores.insert(FS.SI);
  for (BasicBlock *BB : ProducingBlocks) {
    for (Instruction &I : *BB) {
      if (ProducingStores.count(&I))
        continue;
      // An ordered atomic load answers mayWriteToMemory() with true -- LLVM
      // models its acquire/release ordering as a may-write -- and a memory
      // fence answers it with true as well because AliasAnalysis cannot
      // clear anything against one. Neither instruction rewrites the array
      // or the field behind the pointers; only an actual writer can make
      // what the prefetch brought in stale.
      if (isa<LoadInst>(I) || isa<FenceInst>(I) || !I.mayWriteToMemory())
        continue;
      if (WritesField(I)) {
        PREFETCH_SKIP(NumSkippedBatchAlias);
        return false;
      }
    }
  }
  bool ReachedCall = false;
  for (BasicBlock *BB : B->blocks()) {
    for (Instruction &I : *BB) {
      if (&I == C.CallSite) {
        ReachedCall = true;
        break;
      }
      // An ordered atomic load answers mayWriteToMemory() with true -- LLVM
      // models its acquire/release ordering as a may-write -- and a memory
      // fence answers it with true as well because AliasAnalysis cannot
      // clear anything against one. Neither instruction rewrites the array
      // or the field behind the pointers; only an actual writer can make
      // what the prefetch brought in stale.
      if (isa<LoadInst>(I) || isa<FenceInst>(I) || !I.mayWriteToMemory())
        continue;
      if (WritesField(I)) {
        PREFETCH_SKIP(NumSkippedBatchAlias);
        return false;
      }
    }
    if (ReachedCall)
      break;
  }

  // 5. The structural lead: the same floors as the Layer-1 form.
  unsigned BIters = estimateIterationTime(B);
  unsigned BTrip = estimateTripCount(B);
  uint64_t Lead64 = 0;
  if (BTrip)
    Lead64 += (uint64_t)BIters * BTrip;
  if (uint64_t Elems =
          arrayElementCount(ArrBase, EG->getResultElementType(), DL))
    Lead64 += (uint64_t)BIters * (Elems / 2);
  unsigned Lead = (unsigned)std::min<uint64_t>(Lead64, 1u << 20);
  for (FoundStore &FS : Stores)
    if (Loop *AL = LI->getLoopFor(FS.BB))
      Lead = std::max(Lead, estimateIterationTime(AL));
  if (Lead < PrefetchBatchMinLead) {
    PREFETCH_SKIP(NumSkippedBatchLead);
    return false;
  }

  // 6. The decision, as the Layer-1 form: the prefetches issue after each
  //    producing store, at the dereference offset off the stored pointer.
  P.Dir = PrefetchDirection::DirectionBBatch;
  P.TargetLoop = B;
  P.Distance = 0;
  P.IterTime = 0;
  P.IndexDistances.clear();
  P.DeepDistances.clear();
  P.DataDistance = 0;
  P.UseRingBuffer = false;
  P.Indirect = IndirectAccessInfo();
  P.CalleeSlice.reset();
  P.BatchOffset = std::move(Offset);
  P.BatchLead = Lead;
  P.BatchStores.clear();
  for (FoundStore &FS : Stores)
    P.BatchStores.push_back({FS.SI, FS.BB, 0});
  return true;
}

PlacementDecision UniversalDataPrefetch::findPlacement(PrefetchCandidate &C) {
  PlacementDecision P;

  // Direction B: Loop-based prefetch
  if (C.L) {
    // Check stride via SCEV
    Value *LoadPtr = C.Load->getPointerOperand();
    const SCEV *PtrSCEV = SE->getSCEV(LoadPtr);
    LLVM_DEBUG(dbgs() << "  [findPlacement] LoadPtr SCEV: " << *PtrSCEV
                      << "\n");
    const SCEVAddRecExpr *AddRec = dyn_cast<SCEVAddRecExpr>(PtrSCEV);
    if (!AddRec || !AddRec->isAffine()) {
      // SCEV can't analyze this load - try indirect access analysis
      LLVM_DEBUG(
          dbgs() << "  Load pointer not affine, trying indirect access...\n");

      // The indirect path is asked first. The batch pipeline's store-side
      // placement is the more precise one -- its lead is the loop boundary
      // itself -- but a SUCCESS hands the candidate to the commit stage,
      // where the profitability pass can still refuse it, and at that point
      // no other direction is left to try: a candidate the batch claimed
      // and the commit dropped is placed nowhere. The indirect path's own
      // placements land on their own terms, so it goes first, and the batch
      // pipeline stays the fallback for what the indirect path cannot shape
      // -- the cmap counters and node slots, whose arm-merged indexes only
      // the batch form can place.
      if (tryIndirectPlacement(C, P))
        return P;

      // The distance schedules have refused the load inside its own loop.
      // Its lead may be a loop boundary rather than a distance: a pointer
      // an earlier loop stored into an array, read here at a fixed offset.
      if (tryBatchPipelinePlacement(C, P))
        return P;

      return P;
    }
    if (PrefetchChasePipeLine) {
      SmallVector<GetElementPtrInst *, 4> ChaseChain;
      if (isChaseCarrier(gepChainRoot(LoadPtr, ChaseChain), *C.L)) {
        LLVM_DEBUG(dbgs() << "  Address is carried by a pointer chase, not "
                          << "advanced by an induction variable, skipping\n");
        PREFETCH_SKIP(NumSkippedChaseCarrier);
        return P;
      }
    }

    unsigned IterTime = estimateIterationTime(C.L);
    LLVM_DEBUG(dbgs() << "  [findPlacement] IterTime=" << IterTime << "\n");
    if (IterTime == 0) {
      PREFETCH_SKIP(NumSkippedDistance);
      return P;
    }

    unsigned Distance = latencyInIterations(C.Profile, IterTime);
    LLVM_DEBUG(dbgs() << "  [findPlacement] Distance=" << Distance << "\n");

    if (!distanceWithinReach(C.L, Distance))
      return P;

    if (Distance > PrefetchMaxIterationsAhead) {
      LLVM_DEBUG(dbgs() << "  [findPlacement] Distance " << Distance
                        << " capped at " << PrefetchMaxIterationsAhead << "\n");
      Distance = PrefetchMaxIterationsAhead;
    }

    unsigned TripCount = estimateTripCount(C.L);
    LLVM_DEBUG(dbgs() << "  [findPlacement] TripCount=" << TripCount << "\n");

    // A loop with fewer iterations than the distance has that much less lead
    // time to give, and no arrangement of the prefetch inside it recovers the
    // rest. Where there is an enclosing loop, it has the iterations instead.
    // This is asked before the stride check below, because a promoted prefetch
    // walks the enclosing loop's stride rather than this one's.
    if (TripCount && TripCount < Distance &&
        promoteToEnclosingLoop(C, AddRec, P))
      return P;

    if (const auto *ConstStride =
            dyn_cast<SCEVConstant>(AddRec->getStepRecurrence(*SE))) {
      if (strideCoveredByHardware(ConstStride->getAPInt().getSExtValue())) {
        PREFETCH_SKIP(NumSkippedDistance);
        return P;
      }
    } else {
      // Nothing is known about a stride that is a value the function was
      // handed, and the profile says the load misses whatever it turns out to
      // be, so the question the check asks does not arise.
      LLVM_DEBUG(dbgs() << "  Non-constant stride, but load is delinquent, "
                        << "continuing without stride check\n");
    }

    if (!fitDistanceToTripCount(C.L, Distance))
      return P;

    // Check that the prefetch address is safe to expand
    const SCEV *Stride = AddRec->getStepRecurrence(*SE);
    const SCEV *DistanceSCEV = SE->getConstant(APInt(64, Distance));
    const SCEV *OffsetSCEV = SE->getMulExpr(Stride, DistanceSCEV);
    const SCEV *PrefetchAddrSCEV = SE->getAddExpr(PtrSCEV, OffsetSCEV);

    BasicBlock *Preheader = C.L->getLoopPreheader();
    if (!Preheader) {
      LLVM_DEBUG(dbgs() << "  No preheader, skipping\n");
      PREFETCH_SKIP(NumSkippedSafety);
      return P;
    }

    SCEVExpander Expander(*SE, F.getDataLayout(), "prefetch_addr");
    if (!Expander.isSafeToExpand(PrefetchAddrSCEV)) {
      LLVM_DEBUG(dbgs() << "  Prefetch address not safe to expand, skipping\n");
      PREFETCH_SKIP(NumSkippedSafety);
      return P;
    }

    // The address is rebuilt where the prefetch goes, at the top of the loop
    // body, so every value it names has to be there already. That the
    // expression is an affine recurrence does not say so: SCEV names a value by
    // the instruction that computes it and says nothing about where that
    // instruction stands, and the pass has been rewriting this loop for the
    // candidates ahead of this one. An operand the header does not dominate
    // expands into a use of a definition that comes later, which is not IR.
    //
    // That is an argument against expanding the expression, not against
    // prefetching the load. The instructions the loop computes the address with
    // are still there to be copied, and copying them onto an advanced induction
    // variable is what the indirect path does for an address SCEV cannot
    // describe at all -- so the candidate goes there rather than being dropped.
    Instruction *HeaderPt = &*C.L->getHeader()->getFirstInsertionPt();
    if (!Expander.isSafeToExpandAt(PrefetchAddrSCEV, HeaderPt)) {
      LLVM_DEBUG(dbgs() << "  Prefetch address is built from values "
                        << C.L->getHeader()->getName()
                        << " does not have, cloning the slice instead\n");
      if (tryIndirectPlacement(C, P))
        return P;
      if (tryBatchPipelinePlacement(C, P))
        return P;
      LLVM_DEBUG(dbgs() << "  ... and the address does not decompose either, "
                           "skipping\n");
      return P;
    }

    P.Dir = PrefetchDirection::DirectionB;
    P.TargetLoop = C.L;
    P.Distance = Distance;

    LLVM_DEBUG(dbgs() << "  [DirectionB] Loop=" << C.L->getHeader()->getName()
                      << " Distance=" << Distance << " IterTime=" << IterTime
                      << " Latency=" << C.Profile.AvgLatency << "\n");

    return P;
  }

  // Direction A: Call-chain delay (for Layer 3 candidates not in any loop)
  if (C.Layer == CandidateLayer::CallChain && C.CallSite) {
    Function *Callee = C.CallSite->getCalledFunction();
    if (!Callee) {
      LLVM_DEBUG(dbgs() << "  [DirectionA] No direct callee, skipping\n");
      PREFETCH_SKIP(NumSkippedSafety);
      return P;
    }

    // Analyze callee slice
    PlacementDecision::CalleeSliceData SliceInfo;
    if (!analyzeCalleeSlice(Callee, C.Load, C.CallSite, nullptr, SliceInfo)) {
      LLVM_DEBUG(dbgs() << "  [DirectionA] Callee slice unsafe, skipping\n");
      // The callee stamped its own exit; a stamp here would overwrite it.
      return P;
    }

    if (!shouldPartialInline(Callee, C.CallSite))
      return P;

    // Check instruction gap between call site and load
    unsigned MinInsns = PrefetchCallChainMinInsns;
    if (MinInsns == 0)
      MinInsns = C.Profile.AvgLatency;

    unsigned CallerInsns = countInsnsBefore(C.CallSite);
    auto It = CachedInfo.FuncInsns.find(Callee);
    unsigned CalleeInsns = (It != CachedInfo.FuncInsns.end()) ? It->second : 0;
    unsigned InsnsBetween = CallerInsns + CalleeInsns;

    // What the gate above is asking is whether the fetch has time to land
    // before the load asks for the line, and neither term of InsnsBetween
    // measures that. The prefetch goes immediately before the call, so
    // CallerInsns -- the instructions ahead of the call in its own block --
    // have already run by the time it is issued and buy no lead whatsoever. And
    // CalleeInsns is the callee's entire static size, so a callee whose
    // delinquent load sits in its entry block is credited with every
    // instruction in every arm it never enters. Reported either way so the two
    // can be compared on a real corpus; acted on only under the knob.
    unsigned HonestLead = countGuaranteedLeadInsns(Callee, C.Load);
    P.CallChainLead = HonestLead;
    if (PrefetchCallChainHonestLead)
      InsnsBetween = HonestLead;

    LLVM_DEBUG({
      dbgs() << "  [DirectionA] MinInsns=" << MinInsns
             << " CallerInsns=" << CallerInsns << " CalleeInsns=" << CalleeInsns
             << " HonestLead=" << HonestLead << " Total=" << InsnsBetween
             << (InsnsBetween >= MinInsns ? " [OK]" : " [too few]") << "\n";
    });

    if (InsnsBetween < MinInsns) {
      PREFETCH_SKIP(NumSkippedDistance);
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
    if (!isCostableInstruction(*I))
      continue;
    auto Cost = TTI->getInstructionCost(I, TTI::TCK_RecipThroughput);
    if (Cost.isValid()) {
      auto V = Cost.getValue();
      if (V && *V > 0)
        TotalCost += static_cast<unsigned>(*V);
    }
  }
  return TotalCost;
}

/// What rebuilding the slice's PHIs adds. TTI prices a PHI at nothing, which is
/// right where it stays a PHI and wrong here: it becomes a select per arm, and
/// a compare with it wherever the arm is one of a switch's rather than the one
/// side of a branch condition.
static unsigned phiSelectCost(const IndirectAccessInfo &Info) {
  unsigned Cost = 0;
  for (const auto &KV : Info.PhiSelects) {
    const auto &R = KV.second;
    unsigned Tested = R.Arms.size() - 1;
    Cost += Tested;
    bool IsBranch = R.Cond->getType()->isIntegerTy(1) && Tested == 1;
    if (!IsBranch)
      Cost += Tested;
  }
  return Cost;
}

/// What the operand guards add to the slice: for a divisor, a compare and a
/// select, plus the add that folds signed division's second trapping value onto
/// the first; for an address, a subtract, a compare and a select. Reading
/// without faulting stands in for the load it replaces, and what it adds over
/// the one instruction that load was is the setffr, the extractelement, and --
/// where a pointer is read -- the inttoptr that casts the answer back; the
/// predicate is CSE-able across a function's loads and not charged.
static unsigned sanitizeCost(const IndirectAccessInfo &Info) {
  unsigned Cost = 3 * Info.SanitizePointer.size();
  Cost += 2 * Info.GuardedLoads.size();
  for (const Instruction *I : Info.NonFaultingLoads)
    Cost += 2 + (I->getType()->isPointerTy() ? 1 : 0);
  for (const Instruction *I : Info.SanitizeDivisor)
    Cost += (I->getOpcode() == Instruction::SDiv ||
             I->getOpcode() == Instruction::SRem)
                ? 3
                : 2;
  return Cost;
}

bool UniversalDataPrefetch::isProfitable(const PrefetchCandidate &C,
                                         const PlacementDecision &P) {
  // Coverage check: if the prefetch distance cannot cover the load latency,
  // the prefetch will arrive too late to be useful. This adds overhead
  // without benefit, so skip it.
  // coverage = distance_iterations * iteration_time (cycles)
  // The PrefetchDistanceFactor already scales the distance, so we compare
  // coverage against latency * factor (not raw latency) to avoid being
  // too aggressive — the factor includes a safety margin by design.
  // What has to be covered is the wait of the accesses that missed, not the
  // average over all of them: a load slow one time in ten has an average a
  // single iteration of lead time already clears, and clearing it hides
  // nothing.
  if (P.TargetLoop && C.Profile.AvgLatency > 0 &&
      P.Dir != PrefetchDirection::DirectionBIndirect &&
      P.Dir != PrefetchDirection::DirectionBChain &&
      P.Dir != PrefetchDirection::DirectionBBatch &&
      P.Dir != PrefetchDirection::DirectionBChase) {
    unsigned IterTime = estimateIterationTime(P.TargetLoop);
    if (IterTime > 0) {
      unsigned Dist = P.Distance;
      if (P.Dir == PrefetchDirection::DirectionBIndirect)
        Dist = P.DataDistance;
      unsigned Coverage = Dist * IterTime;
      // Allow coverage >= 50% of latency (prefetch still partially useful
      // even if it doesn't fully cover the latency — it reduces miss penalty)
      unsigned NeededLatency =
          (unsigned)(C.Profile.slowLatency(L1LatencyCycles,
                                           PrefetchMinAttributedShare) *
                     0.5f);
      if (Coverage < NeededLatency) {
        LLVM_DEBUG(dbgs() << "  [Profitability] Coverage " << Coverage
                          << " < 50% latency " << NeededLatency
                          << " (dist=" << Dist << " iterTime=" << IterTime
                          << "), skipping\n");
        PREFETCH_SKIP(NumSkippedDistance);
        return false;
      }
    }
  }

  // Benefit: latency saved per occurrence * execution count
  float Benefit = (float)C.Profile.AvgLatency * C.Profile.Count;

  // Overhead computation using TTI instruction cost when available
  float Overhead;

  if (P.Dir == PrefetchDirection::DirectionBBatch) {
    // One prefetch per producing store, no address computation worth charging
    // (the offset is a constant folded into the prefetch's own addressing).
    // The prefetch runs once per producing iteration; the load it covers runs
    // once per consuming iteration; and the two loops walk the same array,
    // so the counts are the same order. The lead the prefetch needs is not
    // asked of a distance -- it is the structural lead recorded in
    // BatchLead, which the placement already gated against the floor.
    Overhead = (float)P.BatchStores.size() * C.Profile.Count;
    // The batch's own profitability question: whether the structural gap
    // between the store and the reader supplies enough lead to be worth a
    // line fetch. BatchLead is a floor estimate (the consuming loop's whole
    // iteration cost, at least), so the comparison asks only that it reach
    // half the slow-access latency -- the same half the coverage gate uses,
    // asked of a number that cannot be a distance.
    if (P.BatchLead * 2 < (unsigned)C.Profile.slowLatency(
                              L1LatencyCycles, PrefetchMinAttributedShare)) {
      LLVM_DEBUG(dbgs() << "  [Profitability] Batch lead " << P.BatchLead
                        << " covers under half of the slow latency\n");
      PREFETCH_SKIP(NumSkippedBatchLead);
      return false;
    }
  } else if (P.Dir == PrefetchDirection::DirectionBChain) {
    // One copy of the load and one projection of its result, both at the top
    // of the loop, plus the prefetch. The copy's read is covered by the
    // prefetch the previous iteration issued -- that is the arrangement, not
    // an aspiration -- so it is charged as a hit, and the projection is a
    // mask and an address on values already in registers. Where the copy is
    // read without faulting the sequence stands in for the load, which is the
    // three instructions the slice paths charge for the same stand-in.
    const IndirectAccessInfo &Info = P.Indirect;
    unsigned ComputeCost =
        computeSliceCostTTI(Info.PreIndexInsts) + phiSelectCost(Info);
    float CopyCost = canUseNonFaultingLoad(C.Load)
                         ? (float)(L1LatencyCycles + 3)
                         : L1LatencyCycles;
    // The projection runs twice -- once on the PHI for the copy's address,
    // once on the copy's result for the prefetch's -- but its inputs are
    // registers both times, so it is compute, not latency, and rides the IPC
    // multiplier with the rest.
    Overhead = ((float)ComputeCost * 2 * PrefetchIpcMultiplier + CopyCost + 1) *
               C.Profile.Count;
  } else if (P.Dir == PrefetchDirection::DirectionBChase) {
    // The next hop's slot, read inside the source's own null test: the GEP
    // chain cloned on the chased value, the read itself -- a hit, being on
    // the line the candidate's own load of the node header brings in,
    // except where the slot sits in the node's second line and the read is
    // then the prefetch for the next iteration's tower load -- the null
    // test and branch that guard the prefetches, and the calls.
    unsigned ComputeCost = computeSliceCostTTI(P.Indirect.PreIndexInsts);
    ComputeCost += 2; // the hop's null test and the branch
    unsigned PrefetchCount = 1 + (chasePayloadDistance(C) ? 1 : 0);
    Overhead = ((float)ComputeCost * PrefetchIpcMultiplier +
                (float)L1LatencyCycles + PrefetchCount) *
               C.Profile.Count;
  } else if (P.Dir == PrefetchDirection::DirectionBIndirect &&
             !P.Indirect.IndexLoads.empty()) {
    // Two-level indirect: either mechanism adds an ahead read of the index
    // array, a[iv+n], and what that costs depends on the array's cache
    // behaviour -- unless it was scheduled a prefetch of its own, which is the
    // read that prefetch was placed to cover.
    float CloneLoadCost = indexReadCost(P.Indirect, P.IndexDistances);

    // The ring moves that read rather than duplicating it: the loop reads a[]
    // once per iteration as it always did, only n iterations earlier, and the
    // demand read it used to do is gone. So the ahead read is not an addition
    // at all, and what the ring adds is the slot it reads, the slot it writes
    // and the wrap. Charging it both -- as an accounting of what is added to a
    // loop that still had its demand read -- contradicts shouldUseRingBuffer,
    // which chooses the ring precisely when those three accesses cost less
    // than the demand read they replace.
    if (P.UseRingBuffer)
      CloneLoadCost = L1LatencyCycles + RingAccessCycles;

    // Use TTI cost for the computation instructions
    unsigned ComputeCost = computeSliceCostTTI(P.Indirect.PreIndexInsts);
    ComputeCost += computeSliceCostTTI(P.Indirect.PostIndexInsts);
    ComputeCost += sanitizeCost(P.Indirect) + phiSelectCost(P.Indirect);

    // A prefetch for a load further down the chain buys a second clone of the
    // slice up to that load, which re-runs those instructions and re-reads
    // those loads -- reads that hit, being what the prefetches scheduled
    // further ahead again were placed to cover. Two of them scheduled the same
    // distance share that clone rather than each getting one.
    SmallVector<Instruction *, 16> DeepClones = deepStageClones(P.Indirect, P);
    ComputeCost += computeSliceCostTTI(DeepClones);
    CloneLoadCost += L1LatencyCycles * count_if(DeepClones, [](Instruction *I) {
                       return isa<LoadInst>(I);
                     });
    // Clone load doesn't cause IPC degradation (it's a memory op, not ALU).
    // For two-level indirect, the clone load is the main overhead.
    // Use a lower IPC multiplier (3x) for ALU instructions since the
    // clone load cost already accounts for most of the overhead.
    Overhead =
        (CloneLoadCost * C.Profile.Count) +
        ((float)ComputeCost * C.Profile.Count * (PrefetchIpcMultiplier * 0.6f));
  } else if (P.Dir == PrefetchDirection::DirectionBIndirect) {
    // Single-level indirect: only ALU overhead, no clone load.
    // Apply IPC degradation multiplier for loop body expansion.
    // TTI RecipThroughput returns 1 for most ALU ops, but real cost includes
    // pipeline stalls, instruction cache pressure, register pressure, etc.
    unsigned ComputeCost = computeSliceCostTTI(P.Indirect.PreIndexInsts);
    ComputeCost += sanitizeCost(P.Indirect) + phiSelectCost(P.Indirect);
    Overhead = (float)ComputeCost * C.Profile.Count * PrefetchIpcMultiplier;
  } else if (P.CalleeSlice && P.CalleeSlice->Safe) {
    // Partial inlining (Layer 2 or Direction A): TTI-based cost
    // Apply IPC degradation multiplier for loop body expansion.
    // A load that comes out as the non-faulting sequence costs setffr,
    // extractelement and -- where a pointer is read -- inttoptr on top of the
    // load TTI already priced; the predicate is CSE-able and not charged.
    // Each arm gets its own copy of the sequence, so the charge rides the
    // same multiplier as the slice.
    unsigned ComputeCost = computeSliceCostTTI(P.CalleeSlice->Slice);
    for (const Instruction *I : P.CalleeSlice->NonFaultingLoads)
      ComputeCost += 2 + (I->getType()->isPointerTy() ? 1 : 0);
    ComputeCost *= P.CalleeSlice->armCount(PrefetchProbePositions);
    Overhead = (float)ComputeCost * C.Profile.Count * PrefetchIpcMultiplier;
  } else if (P.Dir == PrefetchDirection::DirectionBPromoted) {
    // These run once per outer iteration, which is once per span rather than
    // once per read, so what they cost is spread over the reads in the span.
    unsigned TripCount = std::max(1u, estimateTripCount(C.L));
    Overhead = 2.0f * P.PromotedCount * C.Profile.Count / (float)TripCount;
  } else {
    // Direct SCEV-based: just prefetch instruction overhead
    Overhead = 1.0f * C.Profile.Count;
  }

  float Threshold = PrefetchIndirectThreshold;
  bool Profitable = Benefit > Overhead * Threshold;

  LLVM_DEBUG(dbgs() << "  [Profitability] Dir=" << (int)P.Dir
                    << " Benefit=" << Benefit << " Overhead=" << Overhead
                    << " Threshold=" << Threshold
                    << " Profitable=" << (Profitable ? "yes" : "no") << "\n");

  if (!Profitable) {
    PREFETCH_SKIP(NumSkippedProfit);
    return false;
  }

  unsigned Cost = estimateHotPathCost(C, P);
  if (Budget < Cost) {
    LLVM_DEBUG(dbgs() << "  [Budget] needs at least " << Cost
                      << " instructions, " << Budget << " left\n");
    PREFETCH_SKIP(NumSkippedBudget);
    return false;
  }

  return true;
}

/// The fewest instructions this candidate can add to the loop body.
///
/// The per-function budget is spent on what the transform leaves in the body,
/// and the transforms differ by more than a constant factor: a strided
/// prefetch is an address and a call, while an indirect one carries its whole
/// address computation ahead of the load -- the ahead-loads, the arithmetic on
/// what they read, and the address that arithmetic feeds.
///
/// This is a floor rather than the real figure, because how many instructions
/// an address takes to recompute is up to SCEV expansion and the clamps that
/// keep the speculative loads in bounds, neither of which is known until the
/// code is there. It is used only to turn a candidate away that plainly does
/// not fit; what a candidate is charged is what it actually added.
unsigned
UniversalDataPrefetch::estimateHotPathCost(const PrefetchCandidate &C,
                                           const PlacementDecision &P) {
  // The address and the call.
  unsigned Cost = 2;

  if (P.Dir == PrefetchDirection::DirectionBIndirect) {
    const IndirectAccessInfo &Info = P.Indirect;
    Cost += Info.PreIndexInsts.size() + Info.PostIndexInsts.size() +
            Info.IndexLoads.size();
    // A PHI in the slice is counted once above and rebuilt as more than one --
    // or, when it only carries a value, as nothing at all.
    Cost += phiSelectCost(Info) - Info.PhiSelects.size();
    Cost -= std::min<unsigned>(Cost, Info.CarriedPhis.size());
    // A call in the slice is cloned whole, so what it adds to the loop is the
    // callee's body and not the one instruction it was counted as above.
    for (Instruction *I : Info.orderedSlice())
      if (auto *CB = dyn_cast<CallBase>(I))
        Cost += calleeBodyCost(CB);
    // Each index prefetch is an address and a call of its own.
    Cost += 2 * P.numIndexPrefetches();
    // A prefetch for a load further down the chain is not one address away: it
    // is the slice up to that load built a second time, plus the call. Where
    // two of them were scheduled the same distance that second time is built
    // once.
    Cost += deepStageClones(Info, P).size() + P.numDeepPrefetches();
  } else if (P.Dir == PrefetchDirection::DirectionBChain) {
    // The copy -- a load, or the four instructions a non-faulting read of it
    // takes -- and the projection of its result. The projection of the PHI
    // that addresses the copy is the loop's own address computation moved, so
    // GVN folds it back rather than the loop carrying two.
    const IndirectAccessInfo &Info = P.Indirect;
    Cost += 2 * Info.PreIndexInsts.size();
    if (Info.ChainLoad &&
        canUseNonFaultingLoad(Info.ChainLoad, /*AllowAtomic=*/true))
      Cost += 3;
  } else if (P.Dir == PrefetchDirection::DirectionBChase) {
    // The slot chain cloned on the chased value -- the in-loop GEPs the
    // analysis collected, plus the one that leads from the carrier to the
    // tower, which sits outside the loop and is not in that list -- the
    // hop's read, the null test and branch that guard the prefetches, and
    // the calls, one per line asked for.
    Cost += P.Indirect.PreIndexInsts.size() + 1 + 2 +
            (1 + (chasePayloadDistance(C) ? 1u : 0u));
  } else if (P.Dir == PrefetchDirection::DirectionBPromoted) {
    // One address and one call per line of the span, all of them in the inner
    // preheader, which is on the enclosing loop's hot path.
    Cost = 2 * P.PromotedCount;
  } else if (P.Dir == PrefetchDirection::DirectionBBatch) {
    // The same-function form: one prefetch call per producing store; the
    // address is the store's own value operand with a constant offset
    // folded into the prefetch's own addressing, so there is no computation
    // to charge. The stores sit in the producing loop, which is not
    // TargetLoop, and what runs as often as the prefetch does is the
    // producing iteration -- its cost is charged through the
    // countHotPathInsts delta of the block the store is in.
    // The callsite form: a generated loop of its own, walking the mask the
    // fill call returned -- the cttz, the slot GEP, the element load, the
    // offset GEP, the prefetch, and the loop's own control.
    Cost = P.BatchStores.empty() ? 12 : P.BatchStores.size();
  } else if (P.CalleeSlice && P.CalleeSlice->Safe) {
    Cost += P.CalleeSlice->Slice.size();
  }

  return Cost;
}

/// How many instructions sit on the path a prefetch would be added to.
///
/// The loop body when there is a loop, since that is what runs as often as the
/// prefetch does. A preheader is deliberately not part of it: the spin-up of a
/// ring buffer and the prefetches covering the head of the loop run once
/// however long the loop turns out to be, so they are not what the budget is
/// holding back.
unsigned UniversalDataPrefetch::countHotPathInsts(Loop *L) const {
  unsigned N = 0;
  if (L) {
    for (BasicBlock *BB : L->blocks())
      N += BB->size();
  } else {
    for (const BasicBlock &BB : F)
      N += BB.size();
  }
  return N;
}

// ============================================================================
// Step 6: Code generation
// ============================================================================

// Check if the ring buffer approach is applicable for this candidate.
// The ring buffer replaces the original index load a[iv] with an L1-cached
// ring buffer read, using a single ahead-load a[iv+n] that the HW prefetcher
// can track as one stride-1 stream. This requires:
// - Exactly one index load: the ring holds one value per iteration, and a
//   second index array would need a second ring
// - Index load is not volatile
// - No may-alias stores in the loop (ring buffer value must be correct)
// - Loop bounds are available
// - Data distance n >= 1
bool UniversalDataPrefetch::canUseRingBuffer(const PlacementDecision &P) {
  const IndirectAccessInfo &Info = P.Indirect;
  Loop *L = P.TargetLoop;

  if (Info.IndexLoads.size() != 1 || !Info.Valid)
    return false;
  LoadInst *IndexLoad = Info.IndexLoads.front();

  // The ring emits its slice straight-line; a load that may only run inside a
  // copy of the source's null test has nowhere to go but the cloned path,
  // which builds that region.
  if (!Info.GuardedLoads.empty())
    return false;

  if (P.DataDistance < 1)
    return false;

  // Reject volatile or atomic index loads. The ring replaces the load with
  // an ordinary read of a stack slot: a volatile load's semantics have
  // nowhere to go, and an atomic load's ordering is not something a stack
  // read carries.
  if (IndexLoad->isVolatile() || IndexLoad->isAtomic())
    return false;

  // The warm-up reads a[] for the first n iterations from the preheader,
  // speculatively. An index load that runs only under a guard would have
  // the loop form addresses a[] never sees in the source program -- the
  // guard that bounds the index is exactly what the warm-up steps over --
  // so the load has to run on every iteration. For a simplified loop that
  // means its block dominates the latch.
  BasicBlock *Latch = L->getLoopLatch();
  if (!Latch || !DT->dominates(IndexLoad->getParent(), Latch)) {
    LLVM_DEBUG(dbgs() << "  [RingBuffer] Rejecting: index load does not "
                         "run on every iteration\n");
    return false;
  }

  // The ring's own counter is built in the induction variable's type, which a
  // pointer cannot be: it is counted from zero and masked, neither of which a
  // pointer does. Codegen refuses a pointer for exactly that reason; asking
  // here too keeps the ring from being selected for a pointer walk and then
  // abandoned, which is what the ring-vs-clone cost comparison decided
  // between two things that cannot both happen.
  if (!Info.IV || !Info.IV->getType()->isIntegerTy())
    return false;

  // Reject if anything in the loop may write to a[].
  // The ring buffer is the only transform here that changes program
  // semantics: it replaces the original index load with a value read n
  // iterations earlier. Any writer to that location makes the cached value
  // stale and the program compute a wrong result, so this has to cover calls,
  // memory intrinsics and atomics as well as plain stores.
  MemoryLocation IndexLoc = MemoryLocation::get(IndexLoad);
  for (BasicBlock *BB : L->blocks()) {
    for (Instruction &I : *BB) {
      if (!I.mayWriteToMemory())
        continue;
      if (isModSet(AA->getModRefInfo(&I, IndexLoc))) {
        LLVM_DEBUG(dbgs() << "  [RingBuffer] Rejecting: may-write to index "
                          << "array in loop: " << I << "\n");
        return false;
      }
    }
  }

  // Check loop bounds are available
  auto LoopLB = findLoopBounds(L, *SE);
  if (!LoopLB)
    return false;

  return true;
}

/// What a read of the index array costs the loop, per iteration.
///
/// \p Covered says which of the index loads have a prefetch of their own, one
/// entry per index load and zero where none was scheduled. A read that a
/// prefetch covers is charged nothing beyond the floor, since the line is on
/// its way by the time it runs; an uncovered one is charged what the profile
/// measured. Sibling index loads issue together, so what the loop waits for is
/// the slowest of them rather than their sum.
float UniversalDataPrefetch::indexReadCost(const IndirectAccessInfo &Info,
                                           ArrayRef<unsigned> Covered) {
  float Cost = L1LatencyCycles;
  for (auto [Idx, IndexLoad] : enumerate(Info.IndexLoads)) {
    if (Idx < Covered.size() && Covered[Idx] > 0)
      continue;
    if (const LoadProfileEntry *IndexProfile = getLoadProfile(IndexLoad))
      Cost = std::max(Cost, (float)IndexProfile->AvgLatency);
  }
  return Cost;
}

/// Whether to carry a[i+n] to the demand load in a ring buffer rather than read
/// a[] a second time.
///
/// Both mechanisms add the same ahead read of a[]. What separates them is the
/// demand read: cloning leaves it in the loop body, while the ring replaces it
/// with a read of a stack slot, a write of the next value into that slot, and
/// the mask that wraps the index.
///
/// So what the ring costs is those three accesses, and what it saves is the
/// demand read. That read is the furthest consumer of its line -- the ahead
/// read touched it n iterations earlier and any prefetch for it earlier still
/// -- so whether it finds the line still there is exactly the question the
/// profiled latency answers: a load the profile puts at DRAM is one whose lines
/// do not survive that long, which is why it misses at all. It is therefore
/// charged what the profile says regardless of what was scheduled for it.
bool UniversalDataPrefetch::shouldUseRingBuffer(const PlacementDecision &P) {
  if (!PrefetchUseRingBuffer || !canUseRingBuffer(P))
    return false;

  float DemandCost = indexReadCost(P.Indirect, {});
  float RingCost = L1LatencyCycles + RingAccessCycles;
  LLVM_DEBUG(dbgs() << "  [RingBuffer] demand read of the index array costs "
                    << DemandCost << " cycles, the ring " << RingCost << "\n");
  return DemandCost > RingCost;
}

/// The instructions of \p Info's address slice that \p Upto is computed from,
/// itself included, in the slice's own order.
static SmallVector<Instruction *, 16>
sliceClosure(const IndirectAccessInfo &Info, Value *Upto) {
  SmallPtrSet<const Value *, 16> Needed;
  Needed.insert(Upto);

  // The slice is in topological order, so walking it backwards reaches every
  // instruction after everything that reads it.
  SmallVector<Instruction *, 16> Out;
  // orderedSlice() builds its answer, so it has to be held while being walked:
  // a range over the temporary alone outlives what it points into.
  SmallVector<Instruction *, 16> Ordered = Info.orderedSlice();
  for (Instruction *I : reverse(Ordered)) {
    if (!Needed.count(I))
      continue;
    Out.push_back(I);
    for (Value *Op : I->operands())
      Needed.insert(Op);
    // A PHI is rebuilt as a chain of selects, which reads what the terminator
    // deciding between the arms tested. That is not an operand of the PHI.
    if (auto *PN = dyn_cast<PHINode>(I))
      if (auto It = Info.PhiSelects.find(PN); It != Info.PhiSelects.end())
        Needed.insert(It->second.Cond);
  }
  std::reverse(Out.begin(), Out.end());
  return Out;
}

/// What the prefetches for the loads deeper down the chain add, counted once
/// per distance rather than once per prefetch.
///
/// A stage is what the slice comes to at one distance, and two stages at the
/// same distance compute the same values: the induction variable is advanced by
/// the same amount, so every instruction reached from it holds the same result.
/// Where two of the deeper loads are read by the same clone and wait the same
/// number of cycles, they are scheduled the same distance and share their whole
/// prefix, which is built once and read by both. Counting each stage's slice on
/// its own would charge the candidate for code it does not emit.
static SmallVector<Instruction *, 16>
deepStageClones(const IndirectAccessInfo &Info, const PlacementDecision &P) {
  DenseMap<unsigned, SmallPtrSet<Instruction *, 16>> PerDistance;
  SmallVector<Instruction *, 16> Out;
  for (auto [Idx, DeepLoad] : enumerate(Info.DeepLoads)) {
    if (Idx >= P.DeepDistances.size() || P.DeepDistances[Idx] == 0)
      continue;
    auto &Built = PerDistance[P.DeepDistances[Idx]];
    for (Instruction *I :
         sliceClosure(Info, DeepLoad->getPointerOperand()->stripPointerCasts()))
      if (Built.insert(I).second)
        Out.push_back(I);
  }
  return Out;
}

/// Which loads of \p Info's slice each of its values was computed from.
static DenseMap<const Value *, SmallPtrSet<const LoadInst *, 2>>
sliceLoadSources(const IndirectAccessInfo &Info) {
  DenseMap<const Value *, SmallPtrSet<const LoadInst *, 2>> Feeds;
  for (Instruction *I : Info.orderedSlice()) {
    SmallPtrSet<const LoadInst *, 2> From;
    auto Take = [&](Value *V) {
      if (auto *LI = dyn_cast<LoadInst>(V))
        From.insert(LI);
      if (auto It = Feeds.find(V); It != Feeds.end())
        From.insert(It->second.begin(), It->second.end());
    };
    for (Value *Op : I->operands())
      Take(Op);
    if (auto *PN = dyn_cast<PHINode>(I))
      if (auto It = Info.PhiSelects.find(PN); It != Info.PhiSelects.end())
        Take(It->second.Cond);
    Feeds[I] = std::move(From);
  }
  return Feeds;
}

/// Give every load in the address slice that misses a prefetch of its own, and
/// say how far ahead each one runs.
///
/// The clone that reaches the target's address runs \p n iterations ahead and
/// reads every load in the slice there. Covering one of those reads means
/// issuing its prefetch a further latency's worth of iterations ahead again:
/// issuing it at \p n would fetch the very line the clone is about to touch, in
/// the same iteration, with no lead time at all.
///
/// A load addressed by another load's value has no address to advance, so the
/// prefetch covering it is a second clone of the slice, and that clone reads
/// the loads under it at its own distance rather than at \p n. Each load is
/// therefore scheduled from the loads it feeds, deepest first, which is what
/// lets a chain of any depth resolve rather than only b[a[i]].
void UniversalDataPrefetch::scheduleSliceDistances(PlacementDecision &P,
                                                   unsigned n,
                                                   unsigned IterTime,
                                                   unsigned MaxAhead,
                                                   bool WithDeepPrefetches) {
  const IndirectAccessInfo &Info = P.Indirect;
  P.IndexDistances.assign(Info.IndexLoads.size(), 0);
  P.DeepDistances.assign(Info.DeepLoads.size(), 0);

  // How far ahead the furthest clone that reads each load runs. Every load in
  // the slice is read by the clone computing the target's address, and one
  // that feeds a load given a clone of its own is read further ahead by that.
  DenseMap<const LoadInst *, unsigned> ReadAt;
  for (LoadInst *LI : Info.IndexLoads)
    ReadAt[LI] = n;
  for (LoadInst *LI : Info.DeepLoads)
    ReadAt[LI] = n;

  auto lead = [&](LoadInst *LI) -> unsigned {
    const LoadProfileEntry *E = getLoadProfile(LI);
    if (E && isDelinquentLoad(*E))
      return latencyInIterations(*E, IterTime);
    LLVM_DEBUG(dbgs() << "  Slice load stays in cache, no prefetch for it: "
                      << *LI << "\n");
    return 0;
  };
  auto place = [&](LoadInst *LI, unsigned &Slot) -> bool {
    unsigned Lead = lead(LI);
    if (!Lead)
      return false;
    // A prefetch for a load in the slice sits further ahead than the data
    // prefetch, so it is the one that runs into the limit first. Dropping it
    // leaves the data prefetch, which is where most of the benefit is.
    if (ReadAt[LI] + Lead > MaxAhead) {
      LLVM_DEBUG(dbgs() << "  Distance " << (ReadAt[LI] + Lead) << " > max "
                        << MaxAhead << ", dropping the prefetch for " << *LI
                        << "\n");
      return false;
    }
    Slot = ReadAt[LI] + Lead;
    return true;
  };

  // The ring buffer carries the index array's values rather than cloning the
  // slice, and does not know how to make the further clone a deep load's
  // prefetch needs.
  if (!P.UseRingBuffer && WithDeepPrefetches) {
    DenseMap<const Value *, SmallPtrSet<const LoadInst *, 2>> Feeds =
        sliceLoadSources(Info);
    // Deepest first, so that a load's distance is settled before the loads
    // feeding it are told how far ahead its clone will read them.
    for (unsigned Idx = Info.DeepLoads.size(); Idx-- > 0;) {
      LoadInst *DeepLoad = Info.DeepLoads[Idx];
      if (!place(DeepLoad, P.DeepDistances[Idx]))
        continue;
      for (const LoadInst *Under : Feeds[DeepLoad->getPointerOperand()])
        ReadAt[Under] = std::max(ReadAt[Under], P.DeepDistances[Idx]);
    }
  }

  for (auto [Idx, IndexLoad] : enumerate(Info.IndexLoads))
    place(IndexLoad, P.IndexDistances[Idx]);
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
  // canUseRingBuffer, which gates this path, admits exactly one index load.
  LoadInst *IndexLoad = Info.IndexLoads.front();
  unsigned k = P.IndexDistances.front();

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
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // This path keeps the constant step the rest of the cloned-slice path has
  // given up, and refuses here rather than further down where the failure
  // would be incidental.
  //
  // The reason is what the clamped value becomes. Everywhere else it
  // addresses a prefetch, so a bound that stops a step short of the truth
  // costs one prefetch; here the clamped read is stored in the ring and
  // handed back n iterations later as the index an iteration really uses,
  // which is why this function asks findIVLastValueSCEV directly instead of
  // going through classifyIVBound. That needs a backedge-taken count, and a
  // loop whose step has no sign until it runs does not have one -- so a
  // run-time step would fail below in any case, as a safety refusal that says
  // nothing about why. Refusing it here sends the candidate to the non-ring
  // cloned-slice path, which can take it.
  auto RingStep = Info.constStep();
  if (!RingStep) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: step is not a constant\n");
    PREFETCH_SKIP(NumSkippedRingNonConstStep);
    return false;
  }
  const int64_t RingStepMag = RingStep->first;
  const bool RingStepPositive = RingStep->second;

  // Get index load's pointer SCEV (must be AddRec — checked in analysis)
  Value *IndexLoadPtr = IndexLoad->getPointerOperand();
  const SCEV *IndexPtrSCEV = SE->getSCEV(IndexLoadPtr);
  const SCEVAddRecExpr *IndexAddRec = dyn_cast<SCEVAddRecExpr>(IndexPtrSCEV);
  if (!IndexAddRec || !IndexAddRec->isAffine()) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: index ptr not affine AddRec\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  const SCEV *StrideSCEV = IndexAddRec->getStepRecurrence(*SE);
  const SCEV *BaseSCEV = IndexAddRec->getStart();

  SCEVExpander Expander(*SE, M->getDataLayout(), "ring");
  if (!Expander.isSafeToExpand(BaseSCEV) ||
      !Expander.isSafeToExpand(StrideSCEV)) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: SCEV not safe to expand\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The warm-up below reads a[] from the preheader, i.e. speculatively. Only
  // a rotated loop guarantees that reaching the preheader implies at least
  // one iteration, which is what makes element 0 known to be in bounds.
  if (!L->isRotatedForm()) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: loop is not in rotated form\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The ring's own counter is built in the induction variable's type, which a
  // pointer cannot be: it is counted from zero and masked, neither of which a
  // pointer does. A pointer-walked loop therefore takes the clone-load path,
  // which generateIndirectPrefetchCode falls back to when this returns false.
  //
  // This refusal and the one below it must precede the first instruction
  // emitted: the alloca and the warm-up that follow are not undone by a
  // return, and a refusal after them leaves a dead buffer and up to n loads
  // and stores in the preheader of a loop that then prefetches by cloning
  // instead.
  PHINode *IV = Info.IV;
  Type *IVTy = IV->getType();
  if (!IVTy->isIntegerTy()) {
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  BasicBlock *Latch = L->getLoopLatch();
  if (!Latch || pred_size(Header) != 2 || !isPowerOf2_32(n)) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: need a simplified loop and a "
                      << "power-of-two size (n=" << n << ")\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // Number of the last valid iteration. The warm-up needs it to clamp its
  // speculative reads: without it a loop that runs fewer than n iterations
  // would read past the end of a[].
  const SCEV *BTCSCEV = SE->getBackedgeTakenCount(L);
  if (isa<SCEVCouldNotCompute>(BTCSCEV) || !Expander.isSafeToExpand(BTCSCEV)) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: backedge-taken count unavailable\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // ========================================================================
  // Part -1: everything that can refuse, before anything is emitted.
  // ========================================================================
  // The refusals below are the ones that used to sit after the alloca, the
  // warm-up and the ring's header code had been built. None of them depends
  // on code this function emits, and a refusal that arrives late leaves a
  // dead buffer, n speculative loads and stores in the preheader, and half a
  // ring in the header of a loop that then transforms by cloning -- the
  // warm-up alone being real loads, it could fault where the source never
  // would. Every check is therefore decided here, and the code after Part 0
  // cannot fail.
  //
  // Where the induction variable stops has to be exact here. Everywhere else
  // the clamp only decides what gets prefetched, so a bound that stops a
  // step short of the truth costs one prefetch and nothing else; here the
  // clamped read is what the ring hands back n iterations later as the index
  // the loop uses, so stopping short means an iteration that still runs
  // reads the wrong element. Backing the bound out of the latch's comparison
  // operand would have to know whether the latch tests the induction
  // variable or its increment, which differs between a counting-up and a
  // counting-down loop; evaluating the recurrence at the backedge-taken
  // count does not have to know.
  const SCEV *LastIVSCEV = findIVLastValueSCEV(L, IV, *SE, Expander);
  if (!LastIVSCEV) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: last induction value unavailable\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The demand read's pointer must be computed by the pre-index slice: that
  // is the computation whose clone takes the original load's place. A
  // pointer nothing in the slice builds has no clone to read ahead from.
  Value *OrigIndexPtr = IndexLoad->getPointerOperand();
  Value *StrippedPtr = OrigIndexPtr->stripPointerCasts();
  auto *StrippedInst = dyn_cast<Instruction>(StrippedPtr);
  if (!StrippedInst || !is_contained(Info.PreIndexInsts, StrippedInst)) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: index pointer is not built by "
                      << "the pre-index slice\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The data prefetch needs an address this transform computes: the tail of
  // the post-index slice, or the target load's own pointer when the slice
  // reaches it directly. An integer there would silently turn an index into
  // a pointer and prefetch a garbage location, so the type is checked here
  // rather than after the address has been built.
  Type *DataAddrTy = nullptr;
  Value *TargetPtr = C.Load->getPointerOperand()->stripPointerCasts();
  if (!Info.PostIndexInsts.empty())
    DataAddrTy = Info.PostIndexInsts.back()->getType();
  else if (TargetPtr == (Value *)IndexLoad)
    DataAddrTy = IndexLoad->getType();
  else if (isa<Instruction>(TargetPtr) &&
           is_contained(Info.PreIndexInsts, cast<Instruction>(TargetPtr)))
    DataAddrTy = TargetPtr->getType();
  if (!DataAddrTy || !DataAddrTy->isPointerTy()) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: no pointer address to prefetch "
                      << "from this shape\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The slice clone refuses only a PHI it has no way to rebuild. That is
  // decidable without emitting anything, and the walk below mirrors
  // cloneSliceInst's order -- PreIndexInsts fully, then PostIndexInsts -- so
  // its answer is the one codegen will get: a carried value stands in for
  // itself unless something ahead of the PHI in the walk rebuilt it, and a
  // select-flattened PHI is always rebuilt.
  DenseSet<Value *> Remapped;
  Remapped.insert(IV);
  auto SliceCloneable = [&](ArrayRef<Instruction *> Slice) {
    for (Instruction *I : Slice) {
      auto *PN = dyn_cast<PHINode>(I);
      if (!PN) {
        Remapped.insert(I);
        continue;
      }
      if (auto Carried = Info.CarriedPhis.find(PN);
          Carried != Info.CarriedPhis.end()) {
        if (!Remapped.count(Carried->second))
          return false;
      } else if (!Info.PhiSelects.count(PN)) {
        return false;
      }
      Remapped.insert(I);
    }
    return true;
  };
  if (!SliceCloneable(Info.PreIndexInsts) ||
      !SliceCloneable(Info.PostIndexInsts)) {
    LLVM_DEBUG(dbgs() << "  Ring buffer: slice PHI cannot be rebuilt\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The refusals above fire before anything exists to undo. The defensive
  // refusals below cannot make that claim: if the invariant behind one of
  // them ever drifts, emission has already happened, so emission records
  // exactly what it added and a refusal takes it back out again. The blocks
  // are snapshotted rather than the creations counted, which keeps the
  // expansions SCEVExpander makes on this function's behalf covered too.
  SmallVector<BasicBlock *, 4> EmittedBlocks = {&F.getEntryBlock(), Preheader,
                                                Header, Latch};
  DenseSet<Instruction *> PreExisting;
  for (BasicBlock *BB : EmittedBlocks)
    for (Instruction &I : *BB)
      PreExisting.insert(&I);
  auto Rollback = [&]() {
    for (BasicBlock *BB : reverse(EmittedBlocks)) {
      SmallVector<Instruction *, 32> Added;
      for (Instruction &I : *BB)
        if (!PreExisting.count(&I))
          Added.push_back(&I);
      for (Instruction *I : reverse(Added)) {
        if (!I->use_empty())
          I->replaceAllUsesWith(PoisonValue::get(I->getType()));
        I->eraseFromParent();
      }
    }
  };

  // ========================================================================
  // Part 0: Allocate ring buffer in function entry block
  // ========================================================================
  Type *ElemTy = IndexLoad->getType();
  Type *RingTy = ArrayType::get(ElemTy, n);

  BasicBlock &EntryBlock = F.getEntryBlock();
  IRBuilder<> EntryBuilder(&EntryBlock, EntryBlock.getFirstInsertionPt());
  AllocaInst *RingBuf =
      EntryBuilder.CreateAlloca(RingTy, nullptr, "prefetch_ring");
  RingBuf->setAlignment(Align(M->getDataLayout().getTypeAllocSize(ElemTy)));

  // ========================================================================
  // Part 1: Initialize ring buffer in preheader
  // Sequentially load a[start], a[start+step], ..., a[start+(n-1)*step]
  // These are sequential loads — HW prefetcher handles them efficiently.
  // ========================================================================
  IRBuilder<> PreBuilder(Preheader->getTerminator());

  // Expand base address: &a[StartVal]. SCEV keeps pointer-typed values
  // pointer-typed -- an IntToPtr is an SCEVUnknown of the pointer, not of the
  // integer -- so this expansion cannot meet a width gap.
  Value *BasePtr = Expander.expandCodeFor(BaseSCEV, PreBuilder.getPtrTy(),
                                          Preheader->getTerminator());

  // Expand stride value (bytes per iteration), and the last iteration's
  // number. Both come out of SCEV in whatever type the loop counts in, which
  // an i32 counter against a masked i32 bound makes i32 -- the
  // Perl_pp_padrange shape, where expanding an i32 count as i64 tripped
  // SCEVExpander's width assertion and took the link down with it. The
  // widening is done where casts belong, at the SCEV level, and is a no-op
  // where the widths already agree. The count is non-negative, so its
  // widening is zero-extension; the stride may be negative -- a counting-down
  // loop steps backwards -- so its widening is signed. findIVLastValueSCEV
  // works this way already.
  Value *StrideVal = Expander.expandCodeFor(
      SE->getTruncateOrSignExtend(StrideSCEV, PreBuilder.getInt64Ty()),
      PreBuilder.getInt64Ty(), Preheader->getTerminator());

  Value *LastIter = Expander.expandCodeFor(
      SE->getTruncateOrZeroExtend(BTCSCEV, PreBuilder.getInt64Ty()),
      PreBuilder.getInt64Ty(), Preheader->getTerminator());

  // Initialize: for j = 0 to n-1, ring[j] = load a[StartVal + min(j,
  // last)*step] Slots beyond the last iteration are never read back, so
  // clamping only has to keep the speculative load in bounds.
  for (unsigned j = 0; j < n; ++j) {
    Value *SafeJ = PreBuilder.CreateIntrinsic(
        Intrinsic::umin, {PreBuilder.getInt64Ty()},
        {PreBuilder.getInt64(j), LastIter}, {}, "ring_init_iter." + Twine(j));
    Value *CurPtr = PreBuilder.CreateGEP(PreBuilder.getInt8Ty(), BasePtr,
                                         PreBuilder.CreateMul(SafeJ, StrideVal),
                                         "ring_ptr." + Twine(j));

    Value *Val = PreBuilder.CreateLoad(ElemTy, CurPtr, "ring_init." + Twine(j));

    // Store into ring[j]
    Value *SlotPtr = PreBuilder.CreateGEP(
        RingTy, RingBuf, {PreBuilder.getInt32(0), PreBuilder.getInt32(j)},
        "ring_slot." + Twine(j));
    PreBuilder.CreateStore(Val, SlotPtr);
  }

  LLVM_DEBUG(dbgs() << "  Ring buffer initialized with " << n << " elements\n");

  // ========================================================================
  // Part 2: Ring buffer read + ahead-load + data prefetch in loop header
  // ========================================================================
  // Insert at the first insertion point (after PHI nodes).
  // This is before the original index load, so CachedIdx dominates all
  // uses of the original index load.
  Instruction *InsertPt = &*Header->getFirstInsertionPt();
  IRBuilder<> Builder(InsertPt);

  // Ring buffer index. Recovering the iteration number from the IV would need
  // a division by the IV step, so carry a dedicated 0,1,2,... counter
  // instead; it costs one add in the latch. findPlacement rounds the distance
  // to a power of two so the wrap is an AND rather than a urem.

  PHINode *Counter =
      PHINode::Create(IVTy, 2, "ring_counter", Header->getFirstNonPHIIt());
  IRBuilder<> LatchBuilder(Latch->getTerminator());
  Value *CounterNext = LatchBuilder.CreateAdd(
      Counter, ConstantInt::get(IVTy, 1), "ring_counter_next");
  Counter->addIncoming(ConstantInt::get(IVTy, 0), Preheader);
  Counter->addIncoming(CounterNext, Latch);

  Value *RingIdx =
      Builder.CreateAnd(Counter, ConstantInt::get(IVTy, n - 1), "ring_idx");

  // Read ring[iv % n] → cached_idx (= a[iv], loaded n iterations ago)
  Value *ReadSlot = Builder.CreateGEP(
      RingTy, RingBuf, {Builder.getInt32(0), RingIdx}, "ring_read");
  LoadInst *CachedIdx = Builder.CreateLoad(ElemTy, ReadSlot, "cached_idx");

  LLVM_DEBUG(dbgs() << "  Ring buffer read: " << *CachedIdx << "\n");

  // Compute safe_iv = clamp(iv + n*step, bound) for boundary check. The
  // bound's availability was decided before anything was emitted; what
  // remains here is only its expansion.
  int64_t OffsetVal =
      RingStepPositive ? (int64_t)n * RingStepMag : -(int64_t)n * RingStepMag;

  Value *Bound =
      Expander.expandCodeFor(LastIVSCEV, IVTy, Preheader->getTerminator());

  Value *SafeIV =
      clampAdvancedIV(IV, OffsetVal, Bound, RingStepPositive, Builder);

  LLVM_DEBUG(dbgs() << "  SafeIV: " << *SafeIV << "\n");

  // Clone PreIndexInsts with SafeIV → compute &a[safe_iv]
  DenseMap<Value *, Value *> VMap;
  VMap[IV] = SafeIV;

  // Clonability was decided before anything was emitted, so these clones
  // are not expected to refuse; the defensive path keeps a drifted
  // invariant from building on, and takes what was emitted back out.
  for (Instruction *I : Info.PreIndexInsts) {
    Value *Clone = cloneSliceInst(I, Info, VMap, Builder, ".rb");
    assert(Clone && "slice clonability was checked before emission");
    if (!Clone) {
      Rollback();
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }
    LLVM_DEBUG(dbgs() << "  Cloned pre-index: " << *Clone << "\n");
  }

  // Ahead-load: load a[safe_iv] — the ONLY memory load for array a[]
  // This is a stride-1 stream that the HW prefetcher tracks efficiently.
  Value *NewIndexPtr = VMap.lookup(OrigIndexPtr);
  if (!NewIndexPtr)
    NewIndexPtr = VMap.lookup(OrigIndexPtr->stripPointerCasts());
  assert(NewIndexPtr && "index pointer coverage was checked before emission");
  if (!NewIndexPtr) {
    Rollback();
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  LoadInst *AheadLoad = cast<LoadInst>(IndexLoad->clone());
  AheadLoad->setDebugLoc(DebugLoc());
  // The ahead-load runs speculatively on an advanced IV, so drop UB-implying
  // metadata and poison-generating flags for the same reasons as the other
  // cloned instructions.
  AheadLoad->dropUBImplyingAttrsAndMetadata();
  AheadLoad->dropPoisonGeneratingFlags();
  AheadLoad->setOperand(0, NewIndexPtr);
  Builder.Insert(AheadLoad, IndexLoad->getName() + ".ahead");
  VMap[IndexLoad] = AheadLoad;

  LLVM_DEBUG(dbgs() << "  Ahead-load: " << *AheadLoad << "\n");

  // Store ahead-load into ring[iv % n] for future use (n iterations later)
  Builder.CreateStore(AheadLoad, ReadSlot);

  // Clone PostIndexInsts with AheadLoad → compute &b[ahead_load]
  for (Instruction *I : Info.PostIndexInsts) {
    Value *Clone = cloneSliceInst(I, Info, VMap, Builder, ".rb");
    assert(Clone && "slice clonability was checked before emission");
    if (!Clone) {
      Rollback();
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }
    LLVM_DEBUG(dbgs() << "  Cloned post-index: " << *Clone << "\n");
  }

  // Compute data prefetch address. Its availability and pointer type were
  // decided before anything was emitted.
  Value *DataPrefetchAddr = nullptr;
  if (!Info.PostIndexInsts.empty())
    DataPrefetchAddr = VMap.lookup(Info.PostIndexInsts.back());
  if (!DataPrefetchAddr)
    DataPrefetchAddr =
        VMap.lookup(C.Load->getPointerOperand()->stripPointerCasts());
  assert(DataPrefetchAddr && DataPrefetchAddr->getType()->isPointerTy() &&
         "data prefetch address was checked before emission");
  if (!DataPrefetchAddr || !DataPrefetchAddr->getType()->isPointerTy()) {
    Rollback();
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  Value *DataPrefetchPtr = Builder.CreatePointerBitCastOrAddrSpaceCast(
      DataPrefetchAddr, Builder.getPtrTy());

  // Insert data prefetch: prefetch b[a[iv+n]]
  CallInst *DataPrefetch = emitPrefetch(Builder, DataPrefetchPtr, &C.Profile);

  LLVM_DEBUG(dbgs() << "  Inserted data prefetch: " << *DataPrefetch << "\n");

  // ========================================================================
  // Part 3: Index prefetch (if index load is delinquent)
  // With a ring buffer the ahead-load a[iv+n] is the only read of a[], so it
  // is what the index prefetch has to cover. Its distance was scheduled from
  // the ahead-load's own distance plus the index array's latency.
  // ========================================================================
  if (k > 0) {
    const SCEV *kSCEV = SE->getConstant(APInt(64, k));
    const SCEV *IndexOffsetSCEV = SE->getMulExpr(StrideSCEV, kSCEV);
    const SCEV *IndexPrefetchAddrSCEV =
        SE->getAddExpr(IndexPtrSCEV, IndexOffsetSCEV);

    if (Expander.isSafeToExpandAt(IndexPrefetchAddrSCEV, InsertPt)) {
      Value *IndexPrefetchAddr = Expander.expandCodeFor(
          IndexPrefetchAddrSCEV, Builder.getPtrTy(), InsertPt);
      CallInst *IndexPrefetch =
          emitPrefetch(Builder, IndexPrefetchAddr, getLoadProfile(IndexLoad));
      LLVM_DEBUG(dbgs() << "  Inserted index prefetch: " << *IndexPrefetch
                        << "\n");
    }
  }

  // ========================================================================
  // Part 4: Replace original index load with ring buffer read
  // CachedIdx (in header) dominates all uses of IndexLoad (in loop body).
  // After replacement, the original index load becomes dead → DCE removes it.
  // ========================================================================
  IndexLoad->replaceAllUsesWith(CachedIdx);
  LLVM_DEBUG(dbgs() << "  Replaced index load " << *IndexLoad << " with "
                    << *CachedIdx << "\n");

  NumPrefetchesDirBIndirect += k > 0 ? 2 : 1;
  ++NumRingBuffersUsed;

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "RingBufferPrefetchInserted", C.Load)
            << "Inserted ring buffer indirect prefetch (size="
            << ore::NV("RingSize", n) << ", data distance=" << ore::NV("n", n)
            << ")");

  return true;
}

/// Whether the chain value is masked on its way from \p ChainPhi to the
/// address \p TargetLoad reads, by something the loop cannot vary.
///
/// This is asked of the path rather than of the slice. A scan of the whole
/// slice for any `and` with a loop-invariant operand answers a different
/// question -- one an unrelated mask on an unrelated value satisfies -- and
/// what the copy's safety rests on is that *the index it uses* is the one the
/// program declared bounded. So the walk starts at the load's pointer and goes
/// back towards the PHI over the projection, and the first `and` it meets with
/// one operand inside the loop and one outside is the mask.
///
/// It is a statement of the program's, not a proof: nothing here shows the
/// mask is no wider than the table it indexes. The caller reaches for it only
/// where the must-execute argument has already failed.
/// Whether some value on the operand path from \p V back through the loop is
/// the chain PHI. Used to tell the operand of a mask that carries the chain
/// from the one that is the mask.
static bool reachesChainPhi(const Value *V, const PHINode *ChainPhi,
                            const Loop *L) {
  SmallVector<const Value *, 8> Worklist{V};
  SmallPtrSet<const Value *, 8> Seen;
  while (!Worklist.empty()) {
    const Value *W = Worklist.pop_back_val();
    if (W == ChainPhi)
      return true;
    if (!Seen.insert(W).second)
      continue;
    const auto *I = dyn_cast<Instruction>(W);
    if (!I || !L->contains(I->getParent()))
      continue;
    for (const Value *Op : I->operand_values())
      Worklist.push_back(Op);
  }
  return false;
}

static bool chainIndexIsMasked(const PHINode *ChainPhi,
                               const LoadInst *TargetLoad, const Loop *L) {
  SmallVector<const Value *, 8> Worklist{
      TargetLoad->getPointerOperand()->stripPointerCasts()};
  SmallPtrSet<const Value *, 8> Seen;
  while (!Worklist.empty()) {
    const Value *V = Worklist.pop_back_val();
    if (V == ChainPhi || !Seen.insert(V).second)
      continue;
    const auto *I = dyn_cast<Instruction>(V);
    if (!I || !L->contains(I->getParent()))
      continue;
    if (const auto *BO = dyn_cast<BinaryOperator>(I))
      if (BO->getOpcode() == Instruction::And) {
        // One operand has to carry the chain and the other has to be the
        // mask, and which is which has to be established rather than
        // assumed: an `and` of two loop-invariant values sitting in the
        // address says nothing about the chain index, and an `and` of two
        // values that both move with the loop masks nothing. Only when
        // exactly one operand moves with the loop *and* that operand leads
        // back to the chain PHI is this the loop's statement of the table's
        // extent.
        const Value *Moving = nullptr;
        unsigned InLoop = 0;
        for (const Value *Op : BO->operand_values())
          if (const auto *OpInst = dyn_cast<Instruction>(Op))
            if (L->contains(OpInst->getParent())) {
              InLoop++;
              Moving = Op;
            }
        if (InLoop == 1 && reachesChainPhi(Moving, ChainPhi, L))
          return true;
      }
    for (const Value *Op : I->operand_values())
      Worklist.push_back(Op);
  }
  return false;
}

/// The cross-function form of the batch pipeline: the producing loop is a
/// callee's, the array was its argument, and the mask it returned is what the
/// consumer walks. What is generated is a loop right after the call, walking
/// the mask's set bits and prefetching the array slot each names -- the shape
/// of the manual patch this direction exists to reproduce, including its
/// filtering: only the slots the callee filled are walked, so no stale pointer
/// is ever prefetched.
///
/// \p Group is every placement that walks the same mask of the same call. One
/// loop serves them all: the walk, the slot GEP and the element load are the
/// same for each, and only the offset the consumer reads at differs, so each
/// distinct offset adds one GEP and one prefetch to the body. A second
/// generated loop would walk the mask and reload every slot again for a
/// prefetch the first loop's body could have carried.
bool UniversalDataPrefetch::generateMaskWalkCode(
    ArrayRef<std::pair<PrefetchCandidate *, const PlacementDecision *>> Group) {
  if (Group.empty())
    return false;
  const PlacementDecision &P0 = *Group.front().second;
  CallBase *CB = P0.BatchCall;
  Value *Mask = P0.BatchMask;
  if (!CB || !CB->getParent() || !Mask || !CB->getNextNode())
    return false;
  BasicBlock *CallBB = CB->getParent();

  // The call's block is split after the call: everything the call's
  // successors run stays in the tail block, and the prefetch loop is
  // inserted between the two.
  BasicBlock *Tail =
      CallBB->splitBasicBlock(CB->getNextNode(), "batch.pf.tail");
  // splitBasicBlock moved the call's old terminator into a branch to Tail;
  // the prefetch loop goes where that branch is, and its exit replaces it.
  BasicBlock *Head =
      BasicBlock::Create(F.getContext(), "batch.pf.head", &F, Tail);
  BasicBlock *Body =
      BasicBlock::Create(F.getContext(), "batch.pf.body", &F, Tail);
  BasicBlock *Exit =
      BasicBlock::Create(F.getContext(), "batch.pf.exit", &F, Tail);
  CallBB->getTerminator()->eraseFromParent();
  BranchInst::Create(Head, CallBB);

  // The mask type: the call's return value's.
  Type *MaskTy = Mask->getType();
  PHINode *Remain = PHINode::Create(MaskTy, 2, "batch.pf.remain", Head);
  Remain->addIncoming(Mask, CallBB);
  IRBuilder<> HB(Head);
  Value *Done =
      HB.CreateICmpEQ(Remain, ConstantInt::get(MaskTy, 0), "batch.pf.done");
  HB.CreateCondBr(Done, Exit, Body);

  // The bit index of the lowest set bit, the array slot it names, and one
  // prefetch of that slot's pointer per distinct offset the group reads at.
  IRBuilder<> BB(Body);
  Function *Ctz =
      Intrinsic::getOrInsertDeclaration(F.getParent(), Intrinsic::cttz, MaskTy);
  Value *Idx = BB.CreateCall(Ctz, {Remain, BB.getFalse()}, "batch.pf.ctz");
  Value *Slot = BB.CreateGEP(P0.BatchElemTy, P0.BatchArr, Idx, "batch.pf.slot");
  Value *Elem = BB.CreateLoad(P0.BatchElemTy, Slot, "batch.pf.elem");
  SmallSet<int64_t, 4> Offsets;
  for (const auto &[C, P] : Group) {
    // Two readers of the same offset share a line, and the first one's
    // prefetch already brings it in.
    if (!Offsets.insert(P->BatchOffset.getSExtValue()).second)
      continue;
    Value *Addr = Elem;
    if (!P->BatchOffset.isZero()) {
      Value *Off =
          ConstantInt::get(Type::getInt64Ty(F.getContext()), P->BatchOffset);
      Addr = BB.CreateGEP(Type::getInt8Ty(F.getContext()), Elem, Off,
                          "batch.pf.addr");
    }
    emitPrefetch(BB, Addr, &C->Profile);
  }
  Value *Cleared = BB.CreateAnd(
      Remain, BB.CreateSub(Remain, ConstantInt::get(MaskTy, 1), "batch.pf.dec"),
      "batch.pf.cleared");
  BB.CreateBr(Head);
  Remain->addIncoming(Cleared, Body);
  BranchInst::Create(Tail, Exit);
  ++NumBatchPipelines;

  // The generated loop split a block, which invalidates every CFG analysis
  // the pipeline holds -- the post-dominator tree among them, which nothing
  // here can patch in place. The emission itself is deferred to after the
  // candidate loop (see run), so nothing that navigates the function's loops
  // or dominators runs between the split and the pass's return; what is left
  // is to tell the pipeline.
  ChangedCFG = true;

  LLVM_DEBUG(dbgs() << "  [Batch] generated mask-walk prefetch loop after "
                    << *CB << " for " << Group.size() << " load(s), "
                    << Offsets.size() << " offset(s)\n");
  for (const auto &[C, P] : Group)
    ORE->emit(OptimizationRemark(DEBUG_TYPE, "PrefetchInserted", C->Load)
              << "Inserted callsite batch-pipeline prefetch loop (stores="
              << "mask-walk"
              << ", lead=" << ore::NV("Lead", P->BatchLead) << ")");
  return true;
}

/// Emit the batch-pipeline prefetches: one per producing store, issued right
/// after the store, at the constant offset the consuming loop reads.
///
/// The address needs no projection at all -- the store's value operand *is*
/// the pointer the consuming loop will dereference, so what is emitted is a
/// GEP of a live value by a constant and the prefetch call that reads it.
/// The GEP is not inbounds: the pointer is the program's own and the offset
/// is the consumer's own, so the address is one the program itself reads on
/// every consuming iteration, and the prefetch is non-faulting whatever it
/// names. Inserted after the store, where the stored pointer is live and
/// nothing between the store and the prefetch can redefine it.
bool UniversalDataPrefetch::generateBatchPrefetchCode(
    PrefetchCandidate &C, const PlacementDecision &P) {
  if (P.Dir != PrefetchDirection::DirectionBBatch)
    return false;

  // The cross-function form is emitted by generateMaskWalkCode, after the
  // candidate loop and once per fill call (see run); it never comes here.
  if (P.BatchCall)
    return false;

  if (P.BatchStores.empty())
    return false;

  unsigned Emitted = 0;

  for (const PlacementDecision::BatchStore &BS : P.BatchStores) {
    StoreInst *SI = BS.Store;
    if (!SI || !SI->getParent()) {
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }

    // The insertion point: the store's next instruction, in the store's own
    // block. The stored value dominates it by construction.
    BasicBlock *BB = SI->getParent();
    Instruction *InsertPt = SI->getNextNode();
    if (!InsertPt) {
      // The store is the terminator's predecessor; insert before the
      // terminator, which is also "after the store".
      InsertPt = BB->getTerminator();
    }
    IRBuilder<> Builder(InsertPt);

    // The address: stored pointer + constant offset, as a plain GEP on i8 so
    // the offset is byte-granular whatever the pointer's element type is.
    Value *Ptr = SI->getValueOperand();
    if (Ptr->getType() != Builder.getPtrTy())
      Ptr = Builder.CreatePointerCast(Ptr, Builder.getPtrTy());
    Value *Addr = Ptr;
    if (!P.BatchOffset.isZero()) {
      Value *Off =
          ConstantInt::get(Type::getInt64Ty(F.getContext()), P.BatchOffset);
      Addr = Builder.CreateGEP(Type::getInt8Ty(F.getContext()), Ptr, Off,
                               "batch_prefetch_addr");
    }

    // The locality is the profile's own call (the line is read by the
    // consuming loop shortly after -- high reuse), so the default 3 with the
    // streaming hint's override, exactly what a same-loop prefetch gets.
    CallInst *PrefetchCI = emitPrefetch(Builder, Addr, &C.Profile);
    (void)PrefetchCI;
    ++Emitted;
    ++NumBatchPipelines;

    LLVM_DEBUG(dbgs() << "  [Batch] inserted after " << *SI << ": "
                      << *PrefetchCI << "\n");
  }

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "PrefetchInserted", C.Load)
            << "Inserted batch-pipeline prefetch for load (latency="
            << ore::NV("Latency", C.Profile.AvgLatency) << ", direction=batch"
            << ", stores=" << ore::NV("Stores", P.BatchStores.size())
            << ", lead=" << ore::NV("Lead", P.BatchLead) << ")");

  return Emitted > 0;
}

/// Whether both of \p PN's incoming values are tested non-null before they
/// arrive: the preheader's entry value on the edge into the loop, and the
/// latch's carried value on the back edge. A pointer walk rotated into this
/// shape only ever hands the PHI a pointer it has itself checked, so a copy
/// reading at the chain value's own offset touches a field of a real object
/// on every iteration -- including the ones that leave before the original
/// load runs, which is what the must-execute grade cannot say here.
static bool chainPhiIsNullGuarded(const PHINode *PN, const Loop *L) {
  BasicBlock *Latch = L->getLoopLatch();
  BasicBlock *Preheader = L->getLoopPreheader();
  if (!Latch || !Preheader)
    return false;
  // The null check does not always sit on the edge into the header itself:
  // a rotated walk often reaches the loop through a merge block whose PHI
  // collects one checked value per arm -- each arm's own terminator tested
  // the value it brings before taking the edge. The question is asked
  // recursively through those merges, of every value that arrives.
  std::function<bool(const BasicBlock *, Value *, const BasicBlock *, unsigned)>
      GuardedEdge = [&](const BasicBlock *Src, Value *Incoming,
                        const BasicBlock *Dest, unsigned Depth) -> bool {
    if (Depth > 4)
      return false;
    if (auto *Merge = dyn_cast<PHINode>(Incoming)) {
      if (Merge->getParent() != Src)
        return false;
      for (unsigned I = 0; I < Merge->getNumIncomingValues(); ++I)
        if (!GuardedEdge(Merge->getIncomingBlock(I), Merge->getIncomingValue(I),
                         Src, Depth + 1))
          return false;
      return true;
    }
    // The tested value may sit behind the inttoptr the RCU idiom feeds the
    // PHI through; the bits the compare tests are the bits carried.
    Value *Tested = Incoming->stripPointerCasts();
    auto *BI = dyn_cast<BranchInst>(Src->getTerminator());
    if (!BI)
      return false;
    // A preheader never carries the test itself: getLoopPreheader requires a
    // single successor, so the rotated walk's guard is one block further up,
    // and loop-simplify puts the preheader between them. A block with one
    // predecessor and one successor passes on exactly what reached it.
    if (BI->isUnconditional()) {
      const BasicBlock *Pred = Src->getSinglePredecessor();
      return Pred && GuardedEdge(Pred, Incoming, Src, Depth + 1);
    }
    if (BI->getSuccessor(0) == Dest && BI->getSuccessor(1) == Dest)
      return false;
    bool EdgeOnTrue = BI->getSuccessor(0) == Dest;
    auto *Cmp = dyn_cast<ICmpInst>(BI->getCondition());
    if (!Cmp)
      return false;
    bool IsEq;
    if (Cmp->getPredicate() == CmpInst::ICMP_EQ)
      IsEq = true;
    else if (Cmp->getPredicate() == CmpInst::ICMP_NE)
      IsEq = false;
    else
      return false;
    Value *Other = nullptr;
    if (Cmp->getOperand(0) == Tested)
      Other = Cmp->getOperand(1);
    else if (Cmp->getOperand(1) == Tested)
      Other = Cmp->getOperand(0);
    if (!Other)
      return false;
    auto *C = dyn_cast<Constant>(Other);
    if (!C || !C->isNullValue())
      return false;
    // The edge into the loop is taken when the carried value is non-null.
    return IsEq ? !EdgeOnTrue : EdgeOnTrue;
  };
  const BasicBlock *Header = PN->getParent();
  return GuardedEdge(Preheader, PN->getIncomingValueForBlock(Preheader), Header,
                     0) &&
         GuardedEdge(Latch, PN->getIncomingValueForBlock(Latch), Header, 0);
}

/// The chain-slot schedule: copy the load to the top of the loop, and prefetch
/// the slot the copy names. What the copy reads is the address the loop's own
/// iteration is about to read -- the projection of the PHI it enters with --
/// so on an iteration that reaches the load the copy has run the same access
/// a little early and nothing more. An iteration that leaves the loop before
/// the load (a `break`) is the one place the copy is ahead of the program
/// rather than of the schedule, and what keeps that read from faulting is
/// either the mask, provably holding the address inside the object, or SVE's
/// non-faulting load standing in for the copy.
///
/// The prefetch address is the same projection run on the copy's result: the
/// chain value one step on, masked and scaled the way the loop masks and
/// scales every step. Steady state, each copy's miss is covered by the
/// prefetch the previous iteration's copy issued, and the loop carries a hit
/// and a prefetch in place of a miss.
bool UniversalDataPrefetch::generateChainPrefetchCode(
    PrefetchCandidate &C, const PlacementDecision &P) {
  Loop *L = P.TargetLoop;
  const IndirectAccessInfo &Info = P.Indirect;
  LoadInst *TargetLoad = C.Load;
  PHINode *ChainPhi = Info.ChainPhi;

  if (!L || !ChainPhi || TargetLoad != Info.ChainLoad) {
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The copy has to be a real read of memory, which a volatile access is
  // not one to make twice. An atomic one is: its copy keeps the ordering --
  // two acquires of one address are one more edge than the program asked
  // for and never fewer -- and the value the copy produces feeds nothing
  // but the prefetch address, where a stale answer wastes a prefetch and
  // faults nothing.
  if (TargetLoad->isVolatile()) {
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  const DataLayout &DL = F.getDataLayout();

  BasicBlock *Header = L->getHeader();
  Instruction *InsertPt = &*Header->getFirstInsertionPt();

  // Whether the projection below can be built at all, asked before anything
  // is inserted so that a refusal leaves the function as it found it.
  //
  // The clone loop maps the PHI to a seed and each projection instruction to
  // its clone, and reuses every other operand as it stands. An operand that is
  // neither -- a value defined inside the loop but below the header, which the
  // slice did not carry -- would be reused at an insertion point above its own
  // definition. That is a use before its definition: the verifier rejects the
  // module, and in a ThinLTO build the link is what fails. There is no way to
  // repair it here, so the candidate goes.
  Value *WantedAddr = TargetLoad->getPointerOperand()->stripPointerCasts();
  {
    SmallPtrSet<const Value *, 8> Produced;
    Produced.insert(ChainPhi);
    for (Instruction *I : Info.PreIndexInsts) {
      if (isa<PHINode>(I) || I == TargetLoad)
        continue;
      if (any_of(I->operands(),
                 [&](const Use &U) { return U.get() == TargetLoad; }))
        continue;
      for (Value *Op : I->operand_values())
        if (!Produced.count(Op) && !DT->dominates(Op, InsertPt)) {
          LLVM_DEBUG(dbgs() << "  [Chain] Projection needs " << *Op
                            << ", which the header cannot see, skipping\n");
          PREFETCH_SKIP(NumSkippedSafety);
          return false;
        }
      Produced.insert(I);
    }
    if (!Produced.count(WantedAddr) && !DT->dominates(WantedAddr, InsertPt)) {
      LLVM_DEBUG(dbgs() << "  [Chain] The load's address is not what the "
                           "projection produces, skipping\n");
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }
  }

  // How the copy is read, in grades of what is known about it.
  //
  // What the copy reads is the projection of the PHI this iteration enters
  // with -- operand for operand the loop's own address computation, which is
  // why GVN folds the two together. So on any iteration that reaches the
  // load, the copy has read exactly the bytes the load is about to read, and
  // no property of the mask is needed to say so. The whole exposure is the
  // iteration that leaves the loop before reaching the load.
  //
  // That has an exact test, and it is the first grade: if the load is
  // guaranteed to execute on every iteration that begins -- no early exit and
  // no throwing call between the header and it -- then the copy is not
  // speculative on any path, whatever it indexes and whether or not it is
  // masked at all. This proves more than the mask ever could: an unmasked
  // index walk, which nothing below this grade admits without paying for the
  // non-faulting sequence, needs no mask to reach it. (It does not yet reach
  // the bare pointer walk, `p = p->next`: matchChainPhi requires a GEP's base
  // to be loop-invariant, and there the base is the chain value itself, so
  // that shape is refused before ever arriving here.)
  //
  // Where an early exit does leave the loop before the load -- zlib's
  // `longest_match` breaks out on a long enough match -- what is left is the
  // mask. A constant mask over a global or an alloca is still a proof: the
  // index is held inside the object whatever the loop does. A mask whose
  // other operand is merely loop-invariant -- zlib's `cur & s->w_mask`, read
  // from the structure -- is the program's own statement of the table's
  // extent, and taking it is trust, not proof: nothing here checks that the
  // mask is no wider than the table. It is the same trust the hand-written
  // form of this transform, a `__builtin_prefetch` on the masked next slot,
  // has always asked for, and it buys the loop a plain load where the
  // non-faulting sequence would cost four instructions -- in a loop small
  // enough to want a prefetch, the difference between the transform paying
  // and not. It is asked of the mask actually on the path from the PHI to the
  // address, not of any `and` anywhere in the slice.
  //
  // Nothing of the three -- no must-execute, no mask -- and only SVE's
  // non-faulting read will do.
  bool NonFaulting = false;
  SimpleLoopSafetyInfo SafetyInfo;
  SafetyInfo.computeLoopSafetyInfo(L);
  bool MustExecute = SafetyInfo.isGuaranteedToExecute(*TargetLoad, DT, L);
  if (!MustExecute) {
    IndirectAccessInfo::PointerBound B;
    bool ConstantMasked = findPointerBound(TargetLoad, DL, B) &&
                          maskKeepsAddressInBound(TargetLoad, DL, B);
    if (!ConstantMasked && !chainIndexIsMasked(ChainPhi, TargetLoad, L) &&
        !chainPhiIsNullGuarded(ChainPhi, L)) {
      if (canUseNonFaultingLoad(TargetLoad, /*AllowAtomic=*/true)) {
        NonFaulting = true;
      } else {
        LLVM_DEBUG(dbgs() << "  [Chain] The copy runs on iterations the load "
                             "does not, is not masked, and cannot be read "
                             "without faulting, skipping\n");
        PREFETCH_SKIP(NumSkippedChainRead);
        return false;
      }
    }
  }

  // The copy feeds its own result back into the projection in the PHI's
  // place, so what the load produces has to be usable there: the same type,
  // an integer the builder can widen or narrow into the PHI's integer, or
  // the pointer-width integer of the RCU idiom, which the builder casts back
  // to the pointer the projection indexes from. Asked here rather than after
  // the copy is emitted, for the same reason as the check above -- a refusal
  // below the builder would leave a dead load, and under a non-faulting read
  // a dead FFR sequence, in the header of a loop the pass then reports it
  // did not transform.
  Type *PhiTy = ChainPhi->getType();
  Type *LoadTy = TargetLoad->getType();
  if (LoadTy != PhiTy &&
      !(LoadTy->isIntegerTy() &&
        (PhiTy->isIntegerTy() ||
         (PhiTy->isPointerTy() &&
          LoadTy->getIntegerBitWidth() ==
              F.getDataLayout().getPointerTypeSizeInBits(PhiTy))))) {
    LLVM_DEBUG(dbgs() << "  [Chain] The copy's value cannot stand in for the "
                         "chain PHI, skipping\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  IRBuilder<> Builder(InsertPt);

  // The projection from a chain value to the load's address, cloned with a
  // chain value of the builder's choosing in the PHI's place. PreIndexInsts
  // is the slice in topological order with no index load in it -- for a chain
  // that is exactly the projection -- and everything in it is either a
  // projection instruction or a value the header can already see, which the
  // builder reuses as it stands; the check above is what makes that true. The
  // cast the latch feeds the PHI through is in the slice as the PHI's
  // operand, but it is the feedback rather than the projection -- the
  // widening the builder does itself below -- so it is dropped here rather
  // than cloned against the load it reads.
  auto projectChainValue = [&](Value *Seed) -> Value * {
    DenseMap<Value *, Value *> Map;
    Map[ChainPhi] = Seed;
    for (Instruction *I : Info.PreIndexInsts) {
      // The PHI is what the seed stands in for, and a clone of it would have
      // no incoming edges to bring; nothing else in the projection is a PHI.
      // The target load is the one thing the projection must never redo --
      // the copy is the redoing, and it is emitted once, below.
      if (isa<PHINode>(I) || I == TargetLoad)
        continue;
      if (any_of(I->operands(),
                 [&](const Use &U) { return U.get() == TargetLoad; }))
        continue;
      auto *Cloned = I->clone();
      Builder.Insert(Cloned, "chain.proj");
      for (Use &U : Cloned->operands()) {
        auto It = Map.find(U.get());
        if (It != Map.end())
          U.set(It->second);
      }
      Map[I] = Cloned;
    }
    // Either the projection produced the address, or the address is a value
    // the header could already see and is used as it stands. The check above
    // established that one of the two holds.
    auto It = Map.find(WantedAddr);
    return It != Map.end() ? It->second : WantedAddr;
  };

  // The copy's address: the projection of the PHI, which is the address this
  // iteration's own load reads and GVN will fold with the loop's copy of it.
  Value *CopyAddr = projectChainValue(ChainPhi);

  // The copy itself.
  Value *CopyVal;
  if (NonFaulting) {
    CopyVal = emitNonFaultingLoad(CopyAddr, TargetLoad->getType(), Builder,
                                  "chain.copy", EmittedFFR);
  } else {
    auto *Copy = Builder.CreateAlignedLoad(
        TargetLoad->getType(), CopyAddr, TargetLoad->getAlign(), "chain.copy");
    // Keeping the original's ordering is what lets GVN fold the copy into
    // the loop's own load -- the one hoisted load this arrangement is --
    // rather than leaving the loop two reads of one address.
    if (TargetLoad->isAtomic())
      Copy->setAtomic(TargetLoad->getOrdering(), TargetLoad->getSyncScopeID());
    CopyVal = Copy;
  }

  // The chain value the copy produced, in whatever the projection wants. A
  // pointer walk's load already produces it; an index walk's is widened or
  // narrowed to the PHI's width. The check above established it is one or the
  // other.
  Value *Seed = CopyVal;
  if (LoadTy != PhiTy)
    Seed = PhiTy->isPointerTy()
               ? Builder.CreateIntToPtr(CopyVal, PhiTy, "chain.seed")
               : Builder.CreateIntCast(CopyVal, PhiTy, false, "chain.seed");

  // The prefetch: the projection of the copy's result, which is the address
  // the next iteration's copy reads. Its locality hint is the lowest a keep
  // can be: a chain slot is read once and left -- the walk never comes back,
  // and a slot kept in the first level is a line of something hotter evicted
  // for data the loop is finished with. The profile's streaming verdict
  // cannot see this -- a chain slot's samples read as cache hits for the same
  // reason every delinquent load's do, the level a sample names being where
  // the access was found rather than where it waited -- so the structure says
  // it instead, through PrefetchChainLocality rather than the profile.
  Value *PrefetchAddr = projectChainValue(Seed);
  emitPrefetch(Builder, PrefetchAddr, &C.Profile,
               /*LocalityHint=*/(unsigned)PrefetchChainLocality);

  ++NumChainPipelines;

  LLVM_DEBUG(dbgs() << "  [Chain] copy at " << Header->getName() << " reads "
                    << *CopyAddr << "\n"
                    << "  [Chain] prefetches " << *PrefetchAddr << "\n");

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "ChainPrefetchInserted", TargetLoad)
            << "Inserted chain-slot prefetch (one-step copy, exposed stall="
            << ore::NV("ExposedStall", (unsigned)effectiveExposedStall(
                                           C.Profile, L1LatencyCycles))
            << " cycles, iteration=" << ore::NV("IterTime", P.IterTime)
            << " cycles)");

  return true;
}

bool UniversalDataPrefetch::generateIndirectPrefetchCode(
    PrefetchCandidate &C, const PlacementDecision &P) {
  Loop *L = P.TargetLoop;
  const IndirectAccessInfo &Info = P.Indirect;
  unsigned n = P.DataDistance;

  // The ring buffer, where the distance was picked on the understanding that it
  // would be used. Its generation can still fail on something codegen finds,
  // and cloning is then the fallback.
  if (P.UseRingBuffer) {
    if (generateIndirectPrefetchCodeWithRingBuffer(C, P))
      return true;
    LLVM_DEBUG(dbgs() << "  Ring buffer generation failed, falling back "
                      << "to clone-load approach\n");
  }

  // The data prefetch, plus one per index load that was scheduled a lead of
  // its own. An index prefetch whose address will not expand is dropped from
  // the count below.
  unsigned Needed = 1 + P.numIndexPrefetches() + P.numDeepPrefetches();

  LLVM_DEBUG({
    dbgs() << "[UniversalPrefetch] === Step 6: Indirect Code Generation ===\n";
    dbgs() << "  Direction: B-Indirect (two-level prefetch)\n";
    dbgs() << "  TargetLoop: " << L->getHeader()->getName() << "\n";
    dbgs() << "  DataDistance (n): " << n << "\n";
  });

  // Get the loop preheader and header for insertion
  BasicBlock *Header = L->getHeader();
  Instruction *InsertPt = &*Header->getFirstInsertionPt();
  IRBuilder<> Builder(InsertPt);

  Module *M = F.getParent();

  // A load the slice may only read inside a copy of the source's null test is
  // cloned straight-line like the rest, and the region around it is built
  // once everything is emitted. Until then it is an ordinary load sitting
  // unguarded in the header, so a candidate abandoned in between must take
  // what it emitted with it: the rest of the slice is free of side effects and
  // left for DCE, as it always was, but this load is not.
  Instruction *EmitBoundary = InsertPt->getPrevNode();
  SmallVector<std::pair<LoadInst *, Value *>, 1> GuardRegions;
  bool EmittedGuardedLoad = false;

  auto bailAfterEmission = [&]() {
    if (!EmittedGuardedLoad)
      return false;
    Instruction *First =
        EmitBoundary ? EmitBoundary->getNextNode() : &*Header->begin();
    SmallVector<Instruction *, 32> Run;
    for (Instruction *I = First; I && I != InsertPt; I = I->getNextNode())
      Run.push_back(I);
    for (Instruction *I : reverse(Run))
      I->eraseFromParent();
    return false;
  };

  // ========================================================================
  // Part 1: Data prefetch (distance n, needs boundary check)
  // ========================================================================

  // The induction variable the slice is built on, which is what everything
  // below is advanced from and clamped on. It counts either in the loop's own
  // units, when it is an integer, or in bytes, when the loop walks a pointer;
  // Info.Step is in the same units either way, being read off the recurrence
  // SCEV built for this very PHI. Anything else -- a floating-point recurrence
  // is the only other thing a header PHI can be -- has no such arithmetic and
  // never reaches here, analyzeIndirectAccess having required an affine integer
  // or pointer recurrence.
  PHINode *IV = Info.IV;
  Type *IVTy = IV->getType();
  if (!IVTy->isIntegerTy() && !IVTy->isPointerTy()) {
    LLVM_DEBUG(dbgs() << "  IV is neither an integer nor a pointer\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // The step, and how much of it is known now.
  //
  // A constant step is spent as a magnitude and a sign, exactly as it was
  // before run-time steps were allowed, so that nothing about the code emitted
  // for such a loop changes. A step the loop only learns at run time is
  // materialised once in the preheader, together with its sign as an `i1`; both
  // are loop-invariant, so the only thing the loop body gains is the one `xor`
  // clampAdvancedIVRuntimeDir emits. Without a preheader there is nowhere to
  // put either, and the candidate is refused.
  auto ConstStep = Info.constStep();
  Value *StepVal = nullptr;    // the signed step, when it is not a constant
  Value *NegStepVal = nullptr; // and its negation, so no loop has to make it
  Value *StepIsNegative = nullptr;
  if (!ConstStep) {
    BasicBlock *Preheader = L->getLoopPreheader();
    if (!Preheader) {
      LLVM_DEBUG(
          dbgs() << "  Run-time step with no preheader to build it in\n");
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }
    Instruction *PreTerm = Preheader->getTerminator();
    SCEVExpander StepExp(*SE, M->getDataLayout(), "prefetch_step");
    StepVal = StepExp.expandCodeFor(Info.Step, Info.Step->getType(), PreTerm);
    NegStepVal = StepExp.expandCodeFor(SE->getNegativeSCEV(Info.Step),
                                       Info.Step->getType(), PreTerm);
    IRBuilder<> PreBuilder(PreTerm);
    StepIsNegative = PreBuilder.CreateICmpSLT(
        StepVal, ConstantInt::get(StepVal->getType(), 0), "step_neg");
  }

  // `IV` moved \p Distance iterations on, as a value where the clamp needs it,
  // and the same amount back. Loop-invariant in both forms -- a constant, or a
  // preheader multiply -- so neither costs the loop body anything.
  auto offsetFor = [&](unsigned Distance, bool Negated) -> Value * {
    if (ConstStep) {
      int64_t Mag = ConstStep->first * (int64_t)Distance;
      int64_t Signed = ConstStep->second ? Mag : -Mag;
      if (Negated)
        Signed = -Signed;
      return IVTy->isPointerTy()
                 ? (Value *)ConstantInt::getSigned(Builder.getInt64Ty(), Signed)
                 : (Value *)ConstantInt::getSigned(IVTy, Signed);
    }
    Type *StepTy = Info.Step->getType();
    const SCEV *Off =
        SE->getMulExpr(SE->getConstant(StepTy, Distance), Info.Step);
    if (Negated)
      Off = SE->getNegativeSCEV(Off);
    SCEVExpander OffExp(*SE, M->getDataLayout(), "prefetch_off");
    return OffExp.expandCodeFor(Off, StepTy,
                                L->getLoopPreheader()->getTerminator());
  };

  // Where the induction variable stands at the end, by whichever route can say.
  // The same question placement asked, and it must come back the same way.
  SCEVExpander BoundExp(*SE, M->getDataLayout(), "prefetch_bound");
  Value *EndVal = nullptr;
  const SCEV *LastVal = nullptr;
  bool EndValIsOnePast = true;
  ICmpInst *EndCmp = nullptr;
  IVBoundRoute Route = classifyIVBound(L, IV, *SE, *DT, BoundExp, EndVal,
                                       LastVal, &EndValIsOnePast, &EndCmp);
  if (Route == IVBoundRoute::None) {
    LLVM_DEBUG(dbgs() << "  Cannot get loop bounds for boundary check\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }

  // An end value tested on the induction variable itself, rather than on its
  // step, is one the loop's own index loads have already read at by the time
  // the test runs, provided they run before it. Walking it back a step then
  // clamps one element short of what the loop reads, so it is the bound as it
  // stands. See findIVEndValue.
  bool EndValIsLastTaken = !EndValIsOnePast && EndCmp &&
                           all_of(Info.IndexLoads, [&](const LoadInst *IL) {
                             return DT->dominates(IL, EndCmp);
                           });
  // Boundary check: clamp to bound. What the bound is depends on which route
  // answered. The recurrence gives the last value the induction variable takes,
  // which is already the bound; a latch-derived end value is where it stops, so
  // that one is bound = EndVal - Step (for positive step) or EndVal + Step (for
  // negative), which for a pointer induction variable is that many bytes back
  // rather than a subtraction.
  // Without a bound there is no clamp, which the prefetch itself survives --
  // it does not fault -- but a cloned index load does not, being a real
  // dereference of an address the loop may never reach. findPlacement rejects
  // that combination; this is the second line of defence.
  Value *Bound = nullptr;
  if (P.CanBoundCheck) {
    // One step back from where the induction variable stops, whichever way it
    // runs -- a subtraction for an integer, that many bytes back for a pointer.
    // `End - Step` says it in one expression for a signed step, so a run-time
    // step needs no sign here; a constant one keeps the two-armed form it has
    // always emitted, which for a negative step is an addition of a positive
    // magnitude rather than a subtraction of a negative one.
    auto stepBack = [&](Value *End, IRBuilder<> &B) {
      if (ConstStep)
        return ConstStep->second
                   ? retreatIV(End, ConstStep->first, B, "loop_bound")
                   : advanceIV(End, ConstStep->first, B, "loop_bound");
      return advanceIV(End, NegStepVal, B, "loop_bound");
    };
    // Three arms, in order. First the recurrence, whose value is the last one
    // the induction variable takes and so is already the bound: walking it back
    // a step the way a latch-derived end value has to be walked back would
    // clamp one element short. Failing that -- the latch route having answered
    // instead -- preferably the bound is computed once, before the loop. And
    // failing that it is rebuilt at the header from the values the previous
    // iteration handed over, which costs a few instructions per iteration but
    // is the only way to clamp against a bound the body recomputes.
    if (Route == IVBoundRoute::BTC) {
      if (BasicBlock *Preheader = L->getLoopPreheader())
        Bound =
            BoundExp.expandCodeFor(LastVal, IVTy, Preheader->getTerminator());
    } else if (canUseLoopEndValue(L, EndVal)) {
      IRBuilder<> PreBuilder(L->getLoopPreheader()->getTerminator());
      Bound = EndValIsLastTaken ? EndVal : stepBack(EndVal, PreBuilder);
    } else if (Value *HdrEnd = rebuildAtHeader(L, EndVal, &Builder, InsertPt)) {
      Bound = EndValIsLastTaken ? HdrEnd : stepBack(HdrEnd, Builder);
    }
  }
  if (!Bound && !Info.IndexLoads.empty()) {
    // Without a bound there is no clamp, which the prefetch itself survives --
    // it does not fault -- but a cloned index load does not, being a real
    // dereference of an address the loop may never reach. findPlacement rejects
    // that combination; this is the second line of defence.
    LLVM_DEBUG(dbgs() << "  No bound to clamp the index load's address to\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }
  LLVM_DEBUG(if (Bound) dbgs() << "  Bound: " << *Bound << "\n");

  // What has been built at each distance so far. A stage is the slice as it
  // comes out at one distance, and two stages at the same distance compute the
  // same values -- the induction variable is advanced by the same amount, so
  // every instruction reached from it holds the same result. The second stage
  // is therefore built from what the first left rather than again from the
  // induction variable. Stages at *different* distances share nothing beyond
  // the induction variable itself, their values being of different iterations.
  DenseMap<unsigned, DenseMap<Value *, Value *>> StageClones;

  // Rebuild the part of the address slice that \p Upto is computed from, on an
  // induction variable \p Distance iterations ahead of where the loop has got
  // to, and hand back the clone of \p Upto.
  auto cloneUpto = [&](Value *Upto, unsigned Distance,
                       StringRef Suffix) -> Value * {
    auto [Stage, IsNewStage] = StageClones.try_emplace(Distance);
    DenseMap<Value *, Value *> &VMap = Stage->second;

    if (IsNewStage) {
      Value *OffsetVal = offsetFor(Distance, /*Negated=*/false);
      Value *SafeIV;
      if (!Bound)
        SafeIV = advanceIV(IV, OffsetVal, Builder, "iv_advanced");
      else if (ConstStep)
        SafeIV =
            clampAdvancedIV(IV, OffsetVal, Bound, ConstStep->second, Builder);
      else
        SafeIV = clampAdvancedIVRuntimeDir(
            IV, OffsetVal, offsetFor(Distance, /*Negated=*/true), Bound,
            StepIsNegative, Builder);
      LLVM_DEBUG(dbgs() << "  Advanced IV for " << Distance
                        << " iterations ahead: " << *SafeIV << "\n");
      VMap[IV] = SafeIV;
    }

    for (Instruction *I : sliceClosure(Info, Upto)) {
      if (VMap.count(I)) {
        LLVM_DEBUG(dbgs() << "  Already built at distance " << Distance << ": "
                          << *I << "\n");
        continue;
      }
      Value *Clone = cloneSliceInst(I, Info, VMap, Builder, Suffix);
      if (!Clone)
        return nullptr;
      // The guarded load is recorded before anything below can give up, so
      // that giving up erases it. One region per candidate: the same load
      // reached again at another distance would need a second.
      if (auto It = Info.GuardedLoads.find(I); It != Info.GuardedLoads.end()) {
        EmittedGuardedLoad = true;
        if (!GuardRegions.empty())
          return nullptr;
        Value *Tested = VMap.lookup(It->second);
        if (!Tested) {
          // Not rebuilt for this iteration: usable only if it is the same at
          // every iteration.
          auto *TI = dyn_cast<Instruction>(It->second);
          if (TI && L->contains(TI))
            return nullptr;
          Tested = It->second;
        }
        GuardRegions.push_back({cast<LoadInst>(Clone), Tested});
      }
      // A load whose address did not move is one the advanced induction
      // variable failed to reach, and its clone reads what the loop is reading
      // now rather than what the address wanted. Unless it never had an address
      // to move: a base pointer read from the same place every iteration -- the
      // data pointer of the vector being indexed, reloaded in the loop because
      // some call in it might have reallocated -- is read by the clone exactly
      // as the loop reads it, which is the value the advanced address needs.
      if (auto *LoadI = dyn_cast<LoadInst>(I);
          LoadI && clonedLoadAddress(Clone) == LoadI->getPointerOperand() &&
          !SE->isLoopInvariant(SE->getSCEV(LoadI->getPointerOperand()), L)) {
        LLVM_DEBUG(dbgs() << "  Slice load's address did not advance: " << *I
                          << "\n");
        return nullptr;
      }
      LLVM_DEBUG(dbgs() << "  Cloned: " << *Clone << "\n");
    }
    return VMap.lookup(Upto);
  };

  // The target load's own pointer computation is the end of the slice, which is
  // why it belongs in the slice rather than outside it.
  Value *DataAddrSrc = Info.PostIndexInsts.empty()
                           ? C.Load->getPointerOperand()->stripPointerCasts()
                           : Info.PostIndexInsts.back();
  Value *DataPrefetchAddr = cloneUpto(DataAddrSrc, n, ".pref");
  if (!DataPrefetchAddr) {
    LLVM_DEBUG(dbgs() << "  Cannot determine data prefetch address\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return bailAfterEmission();
  }
  // Must be a real address. Casting an integer here would silently turn an
  // index into a pointer and prefetch a garbage location.
  if (!DataPrefetchAddr->getType()->isPointerTy()) {
    LLVM_DEBUG(dbgs() << "  Data prefetch address is not a pointer: "
                      << *DataPrefetchAddr << "\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return bailAfterEmission();
  }

  Value *DataPrefetchPtr = Builder.CreatePointerBitCastOrAddrSpaceCast(
      DataPrefetchAddr, Builder.getPtrTy());

  // Insert data prefetch
  CallInst *DataPrefetch = emitPrefetch(Builder, DataPrefetchPtr, &C.Profile);

  LLVM_DEBUG(dbgs() << "  Inserted data prefetch: " << *DataPrefetch << "\n");

  // ========================================================================
  // Part 2: Prefetches for the loads further down the chain, working outwards
  // from the target. Their address is not affine, so unlike an index prefetch
  // each one needs the slice up to it built again, at its own distance.
  // ========================================================================
  for (auto [Idx, DeepLoad] : enumerate(Info.DeepLoads)) {
    unsigned D = P.DeepDistances[Idx];
    if (D == 0)
      continue;

    Value *Addr = cloneUpto(DeepLoad->getPointerOperand()->stripPointerCasts(),
                            D, ".deep");
    if (!Addr || !Addr->getType()->isPointerTy()) {
      // A deep stage that stopped after cloning the guarded load a second
      // time has left that clone unguarded, and abandoning the candidate is
      // the only way to remove it.
      if (EmittedGuardedLoad && !Addr) {
        LLVM_DEBUG(dbgs() << "  Deep stage stopped inside a guarded slice\n");
        PREFETCH_SKIP(NumSkippedSafety);
        return bailAfterEmission();
      }
      LLVM_DEBUG(dbgs() << "  Cannot reach the address of " << *DeepLoad
                        << " at distance " << D << "\n");
      --Needed;
      continue;
    }

    Value *Ptr =
        Builder.CreatePointerBitCastOrAddrSpaceCast(Addr, Builder.getPtrTy());
    CallInst *DeepPrefetch =
        emitPrefetch(Builder, Ptr, getLoadProfile(DeepLoad));

    LLVM_DEBUG(dbgs() << "  Inserted deep prefetch (d=" << D
                      << "): " << *DeepPrefetch << "\n");
  }

  // ========================================================================
  // Part 3: Index prefetches, one per index load that was scheduled a distance
  // of its own. No boundary check is needed: llvm.prefetch does not fault.
  // These come after the data prefetch so that a candidate abandoned above
  // leaves nothing behind.
  // ========================================================================
  for (auto [Idx, IndexLoad] : enumerate(Info.IndexLoads)) {
    unsigned k = P.IndexDistances[Idx];
    if (k == 0)
      continue;

    // prefetch &a[iv + k]. The pointer moves affinely in the loop, which
    // analyzeIndirectAccess established, but the recurrence can sit under a
    // cast or a scaling rather than at the root; without one at the root there
    // is no stride to advance by, so this one index prefetch is dropped.
    const SCEV *IndexPtrSCEV = SE->getSCEV(IndexLoad->getPointerOperand());
    const auto *IndexAddRec = dyn_cast<SCEVAddRecExpr>(IndexPtrSCEV);
    if (!IndexAddRec || !IndexAddRec->isAffine()) {
      LLVM_DEBUG(dbgs() << "  Index ptr has no stride to advance: "
                        << *IndexPtrSCEV << "\n");
      --Needed;
      continue;
    }

    // Compute &a[iv + k] = base + k * stride
    const SCEV *IndexStride = IndexAddRec->getStepRecurrence(*SE);
    const SCEV *kSCEV = SE->getConstant(APInt(64, k));
    const SCEV *IndexOffsetSCEV = SE->getMulExpr(IndexStride, kSCEV);
    const SCEV *IndexPrefetchAddrSCEV =
        SE->getAddExpr(IndexPtrSCEV, IndexOffsetSCEV);

    SCEVExpander Expander(*SE, M->getDataLayout(), "prefetch");
    if (!Expander.isSafeToExpandAt(IndexPrefetchAddrSCEV, InsertPt)) {
      LLVM_DEBUG(dbgs() << "  Index prefetch addr not safe to expand\n");
      --Needed;
      continue;
    }

    Value *IndexPrefetchAddr = Expander.expandCodeFor(
        IndexPrefetchAddrSCEV, Builder.getPtrTy(), InsertPt);

    CallInst *IndexPrefetch =
        emitPrefetch(Builder, IndexPrefetchAddr, getLoadProfile(IndexLoad));

    LLVM_DEBUG(dbgs() << "  Inserted index prefetch (k=" << k
                      << "): " << *IndexPrefetch << "\n");
  }
  // The guarded load and everything emitted after it -- the prefetches it
  // feeds, and with them any later prefetch of this candidate -- go into a
  // block entered only when the copy of the source's test says non-null. The
  // loop's own body resumes in the block after it, which both arms reach.
  for (auto [GuardedClone, Tested] : GuardRegions) {
    BasicBlock *Pre = GuardedClone->getParent();
    BasicBlock *GuardedBB =
        SplitBlock(Pre, GuardedClone, DT, LI, nullptr, "pref.guarded");
    BasicBlock *Tail =
        SplitBlock(GuardedBB, InsertPt, DT, LI, nullptr, "pref.tail");
    Instruction *OldBr = Pre->getTerminator();
    IRBuilder<> PreBuilder(OldBr);
    Value *NonNull = PreBuilder.CreateICmpNE(
        Tested, Constant::getNullValue(Tested->getType()), "pref.nonnull");
    PreBuilder.CreateCondBr(NonNull, GuardedBB, Tail);
    OldBr->eraseFromParent();
    DT->insertEdge(Pre, Tail);
    // The blocks SCEV recorded the loop's exits against may have moved into
    // the tail.
    SE->forgetLoop(L);
    ChangedCFG = true;
    ++NumGuardedLoadBranches;
  }

  NumPrefetchesDirBIndirect += Needed;

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "IndirectPrefetchInserted", C.Load)
            << "Inserted indirect prefetch (data distance=" << ore::NV("n", n)
            << ", index prefetches=" << ore::NV("IndexPrefetches", Needed - 1)
            << ")");

  return true;
}

/// The chase pipeline's codegen: read the next hop's slot inside the source's
/// own null test, and prefetch what the hop names.
///
/// What the loop does with the node the chase reads -- the compare body --
/// is the lead, and the null test is what makes the hop's slot safe to read
/// there: the node has been validated, the slot the same one the loop reads
/// an advance-iteration later under the invariant that a node reachable at
/// this level has height above it. The hop's own value has not been
/// validated, so the prefetches wait behind a test of their own, in a
/// diamond the rest of the arm runs around; the slot read itself needs no
/// such guard, being the read the loop is about to make anyway.
bool UniversalDataPrefetch::generateChasePipelineCode(
    PrefetchCandidate &C, const PlacementDecision &P) {
  LoadInst *A = P.Indirect.IndexLoads.front();
  Loop *L = P.TargetLoop;

  // Where the source's own null test has cleared the chased value. The
  // placement saw this; codegen looks again rather than carrying blocks
  // across the two, the same way it re-derives everything else.
  Value *Tested = nullptr;
  BranchInst *NullBr = findNullGuard(*C.Load, *DT, *L, Tested);
  if (!NullBr || Tested->stripPointerCasts() != A) {
    LLVM_DEBUG(dbgs() << "  The source's null test on the chased value is "
                      << "gone, skipping\n");
    PREFETCH_SKIP(NumSkippedSafety);
    return false;
  }
  auto *Cmp = cast<ICmpInst>(NullBr->getCondition());
  BasicBlock *NonNullArm = Cmp->getPredicate() == ICmpInst::ICMP_EQ
                               ? NullBr->getSuccessor(1)
                               : NullBr->getSuccessor(0);
  // The arm's first instruction, before the candidate and everything else
  // the advance iteration does with the node. What the hop read waits on
  // is the chase result the loop has just waited on itself, so the slot
  // read issues as early as the node is knowable.
  Instruction *RestStart = &*NonNullArm->getFirstInsertionPt();
  IRBuilder<> B(RestStart);

  // The next node as a pointer, the value the chase just read. A fresh
  // cast rather than the loop's own: the loop's inttoptr may sit after the
  // insertion point, and the cast computes nothing either way.
  Value *Next = A->getType()->isPointerTy()
                    ? (Value *)A
                    : B.CreateIntToPtr(A, B.getPtrTy(), "chase.next");
  // The slot the chase reads, as the loop builds it -- the same GEP chain,
  // the same indices, in the same order -- rebuilt on the node the chase
  // just named: the read the loop makes an advance-iteration later, moved
  // to where its result has an iteration of compare body to land behind.
  SmallVector<GetElementPtrInst *, 4> Chain;
  gepChainRoot(A->getPointerOperand(), Chain);
  Value *Slot = Next;
  for (GetElementPtrInst *GEP : reverse(Chain)) {
    SmallVector<Value *, 4> Idxs;
    for (unsigned K = 1; K < GEP->getNumOperands(); ++K)
      Idxs.push_back(GEP->getOperand(K));
    Slot = GEP->isInBounds() ? B.CreateInBoundsGEP(GEP->getSourceElementType(),
                                                   Slot, Idxs, "chase.slot")
                             : B.CreateGEP(GEP->getSourceElementType(), Slot,
                                           Idxs, "chase.slot");
  }

  // The hop's own value, read as the loop will read it: the same width, the
  // same alignment, and the same ordering -- a second acquire of an address
  // the program acquires itself an iteration later is one more edge than
  // it asked for and never fewer.
  auto *NN = B.CreateAlignedLoad(A->getType(), Slot, A->getAlign(), "chase.nn");
  if (A->isAtomic())
    NN->setAtomic(A->getOrdering(), A->getSyncScopeID());
  Value *NNPtr = A->getType()->isPointerTy()
                     ? (Value *)NN
                     : B.CreateIntToPtr(NN, B.getPtrTy(), "chase.nn.p");
  Value *NonNull = B.CreateICmpNE(NN, ConstantInt::get(NN->getType(), 0),
                                  "chase.nn.nonnull");

  // What the prefetches ask for: the node the hop names -- the line the
  // next advance iteration's key load and tower read sit on -- and, when
  // the loop reads a payload at a fixed distance from the node, that
  // line. The payload GEP is deliberately not in-bounds: the payload is
  // its own allocation, and llvm.prefetch never faults, but poison is
  // still poison.
  int64_t PayloadOffsetVal = 0;
  uint64_t PayloadBytes = chasePayloadDistance(C);
  const auto *SlotAddRec =
      dyn_cast<SCEVAddRecExpr>(SE->getSCEV(A->getPointerOperand()));
  const SCEVConstant *StepC =
      SlotAddRec ? dyn_cast<SCEVConstant>(SlotAddRec->getStepRecurrence(*SE))
                 : nullptr;
  int64_t StepBytes = StepC ? StepC->getAPInt().getSExtValue() : 0;
  if (StepBytes > 0)
    PayloadOffsetVal = (int64_t)PayloadBytes;
  else if (StepBytes < 0)
    PayloadOffsetVal = -(int64_t)PayloadBytes;
  if (!PayloadOffsetVal)
    LLVM_DEBUG(dbgs() << " No constant slot stride to side the payload "
                      << "line with or distance to size it with, "
                      << " prefetching the node alone\n");

  CallInst *First = emitPrefetch(B, NNPtr, &C.Profile);
  CallInst *Last = First;
  if (PayloadOffsetVal) {
    Value *Payload = B.CreateGEP(
        B.getInt8Ty(), NNPtr,
        ConstantInt::get(B.getInt64Ty(), PayloadOffsetVal), "chase.payload");
    Last = emitPrefetch(B, Payload, &C.Profile);
    ++NumChasePayloadPrefetches;
  }
  // Prefetches read the hop's value before the loop has validated it
  // as a node, so they go where only a non-null hop reaches. The rest of
  // the arm -- the candidate load and the compare the lead is measured
  // against -- runs either way.
  BasicBlock *Arm = NonNullArm;
  BasicBlock *Guarded =
      SplitBlock(Arm, First, DT, LI, nullptr, "chase.guarded");
  BasicBlock *Tail =
      SplitBlock(Guarded, RestStart, DT, LI, nullptr, "chase.tail");
  Instruction *OldBr = Arm->getTerminator();
  IRBuilder<> ArmB(OldBr);
  ArmB.CreateCondBr(NonNull, Guarded, Tail);
  OldBr->eraseFromParent();
  DT->insertEdge(Arm, Tail);
  // The blocks SCEV recorded the loop's exits against may have moved into
  // the tail.
  SE->forgetLoop(L);
  ChangedCFG = true;
  ++NumChasePipelines;

  LLVM_DEBUG(dbgs() << "  Inserted chase pipeline: " << *NN << "\n"
                    << "  Prefetching: " << *First << "\n");
  if (Last != First)
    LLVM_DEBUG(dbgs() << "  Prefetching: " << *Last << "\n");
  ORE->emit(OptimizationRemark(DEBUG_TYPE, "ChasePrefetchInserted", C.Load)
            << "Inserted chase-pipeline prefetch(hop-1, payload offset="
            << ore::NV("offset", PayloadOffsetVal) << ")");

  return true;
}

/// Cover the span the short inner loop is about to read, at a distance counted
/// in the enclosing loop's iterations. The prefetches go in the inner loop's
/// preheader, which runs once per outer iteration, so this is an outer-loop
/// prefetch that happens to sit where the span it covers is about to be read.
bool UniversalDataPrefetch::generatePromotedPrefetchCode(
    PrefetchCandidate &C, const PlacementDecision &P) {
  const auto *AddRec =
      cast<SCEVAddRecExpr>(SE->getSCEV(C.Load->getPointerOperand()));
  const auto *SpanStart = cast<SCEVAddRecExpr>(AddRec->getStart());
  const SCEV *InnerStep = AddRec->getStepRecurrence(*SE);
  const SCEV *OuterStep = SpanStart->getStepRecurrence(*SE);

  // Where the span will start, P.Distance outer iterations from now.
  const SCEV *Advanced = SE->getAddExpr(
      SpanStart, SE->getMulExpr(OuterStep, SE->getConstant(OuterStep->getType(),
                                                           P.Distance)));

  BasicBlock *Preheader = C.L->getLoopPreheader();
  Instruction *InsertPt = Preheader->getTerminator();
  IRBuilder<> Builder(InsertPt);
  SCEVExpander Expander(*SE, F.getDataLayout(), "promoted_addr");

  for (unsigned K = 0; K < P.PromotedCount; ++K) {
    const SCEV *Addr = SE->getAddExpr(
        Advanced,
        SE->getMulExpr(InnerStep, SE->getConstant(InnerStep->getType(),
                                                  K * P.PromotedItersPerLine)));
    Value *AddrVal = Expander.expandCodeFor(Addr, Builder.getPtrTy(), InsertPt);
    emitPrefetch(Builder, AddrVal, &C.Profile);
  }

  NumPromotedPrefetches += P.PromotedCount;

  LLVM_DEBUG(dbgs() << "  [Promote] " << P.PromotedCount << " prefetches in "
                    << Preheader->getName() << "\n");

  ORE->emit(OptimizationRemark(DEBUG_TYPE, "PrefetchPromoted", C.Load)
            << "Inner loop too short to prefetch from; issued "
            << ore::NV("Count", P.PromotedCount)
            << " prefetches from the enclosing loop, "
            << ore::NV("Distance", P.Distance) << " of its iterations ahead");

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

    // Insert prefetch intrinsic in the loop header, before the first
    // non-PHI instruction. Compute the address there to ensure all
    // loop variables are available.
    BasicBlock *Header = L->getHeader();
    Instruction *InsertPt = &*Header->getFirstInsertionPt();
    IRBuilder<> Builder(InsertPt);
    Type *I8PtrTy = Builder.getPtrTy();
    SCEVExpander Expander(*SE, F.getDataLayout(), "prefetch_addr");
    Value *PrefetchAddr =
        Expander.expandCodeFor(PrefetchAddrSCEV, I8PtrTy, InsertPt);

    CallInst *PrefetchCI = emitPrefetch(Builder, PrefetchAddr, &C.Profile);

    ++NumPrefetchesDirB;

    emitPreLoopPrefetches(L, AddRec, Distance, &C.Profile);

    LLVM_DEBUG(dbgs() << "  Inserted prefetch: " << *PrefetchCI << "\n"
                      << "  Prefetch addr: " << *PrefetchAddr << "\n");

    ORE->emit(OptimizationRemark(DEBUG_TYPE, "PrefetchInserted", C.Load)
              << "Inserted prefetch for load (latency="
              << ore::NV("Latency", C.Profile.AvgLatency) << ", direction=B"
              << ", distance=" << ore::NV("Distance", Distance) << ")");

    return true;
  }

  if (P.Dir == PrefetchDirection::DirectionBPromoted)
    return generatePromotedPrefetchCode(C, P);

  if (P.Dir == PrefetchDirection::DirectionBChain)
    return generateChainPrefetchCode(C, P);

  if (P.Dir == PrefetchDirection::DirectionBChase)
    return generateChasePipelineCode(C, P);

  if (P.Dir == PrefetchDirection::DirectionBBatch)
    return generateBatchPrefetchCode(C, P);

  if (P.Dir == PrefetchDirection::DirectionBIndirect) {
    return generateIndirectPrefetchCode(C, P);
  }

  if (P.Dir == PrefetchDirection::DirectionA) {
    // Direction A: Call-chain delay prefetch
    // Clone the safe address slice from callee to caller, insert prefetch
    // before the call site. Distance = 0 (one-shot, no loop).
    if (!P.CalleeSlice || !P.CalleeSlice->Safe) {
      PREFETCH_SKIP(NumSkippedSafety);
      return false;
    }
    return generatePartialInlinePrefetch(C, *P.CalleeSlice, nullptr, 0);
  }

  return false;
}

// ============================================================================
// Main entry point
// ============================================================================

/// Everything about a candidate that does not depend on where it was placed:
/// which load it is, which layer found it, and what the profile says about it.
/// Shared so that a candidate and the placement it may or may not become are
/// reported on the same key and can be matched up.
void UniversalDataPrefetch::reportCandidateFields(raw_ostream &OS,
                                                  const PrefetchCandidate &C) {
  const LoadProfileEntry &P = C.Profile;
  if (const DebugLoc &DL = C.Load->getDebugLoc())
    OS << DL->getFilename() << ":" << DL->getLine();
  else
    OS << "<no debug location>";
  if (const Function *Owner = C.Load->getFunction(); Owner && Owner != &F)
    OS << " in " << Owner->getName();
  switch (C.Layer) {
  case CandidateLayer::LoopLocal:
    OS << " layer=loop";
    break;
  case CandidateLayer::CrossFunction:
    OS << " layer=callee";
    break;
  case CandidateLayer::CallChain:
    OS << " layer=chain";
    break;
  }
  OS << " count=" << P.Count << " avg=" << P.AvgLatency
     << " max=" << P.MaxLatency;
  OS << " src=";
  static constexpr StringLiteral Names[] = {"L1", "L2", "L3", "dram", "remote"};
  for (unsigned I = 0; I < LoadProfileEntry::NumDataSources; ++I)
    OS << (I ? "/" : "") << Names[I] << ":" << format("%.3f", P.sourceShare(I));
  OS << " tlbwalk=" << format("%.3f", P.tlbWalkShare())
     << " cachemiss=" << format("%.3f", cacheSlowShare(P))
     << " slowlat=" << format("%.1f", effectiveSlowLatency(P, L1LatencyCycles))
     << " exposed="
     << format("%.1f", effectiveExposedStall(P, L1LatencyCycles));
}

/// A candidate, as identified, before anything has been decided about it.
///
/// Only placements were reported, so a verbose build said what the pass did and
/// nothing about what it turned away. Which of the two is the interesting one
/// depends on the question: widening coverage needs the refusals, and the
/// refusals are these lines minus the placed ones, matched on the key above.
void UniversalDataPrefetch::reportCandidate(const PrefetchCandidate &C) {
  if (!PrefetchVerboseDump)
    return;
  std::string Line;
  raw_string_ostream OS(Line);
  OS << "[Prefetch] candidate in " << F.getName() << " for ";
  reportCandidateFields(OS, C);
  OS << "\n";
  errs() << Line;
}

void UniversalDataPrefetch::reportRejection(const PrefetchCandidate &C) {
  if (!PrefetchVerboseDump)
    return;
  std::string Line;
  raw_string_ostream OS(Line);
  OS << "[Prefetch] rejected in " << F.getName() << " for ";
  reportCandidateFields(OS, C);
  // The same quantity the `placed` line reports, so that the two sides of a
  // census can be read against each other. Several gates refuse on a
  // comparison against this number -- the chain pipeline's minimum iteration
  // time above all -- and without it a census can see such a gate fire but not
  // what it fired on, so the threshold it enforces cannot be calibrated from
  // one. Layer 3 candidates are attached to a call chain rather than to a
  // loop and have none to report.
  OS << " iter=" << (C.L ? estimateIterationTime(C.L) : 0);
  OS << " reason=";
  if (LastSkipCounter) {
    // The counters are all named NumSkippedSomething; the prefix says nothing
    // the word `rejected` has not already said.
    OS << StringRef(LastSkipCounter).drop_front(StringRef("NumSkipped").size())
       << "@" << LastSkipLine;
  } else {
    // A refusal path that bumps no counter. That is a finding about the pass,
    // not a hole in this line: it names a gate nobody ever instrumented.
    OS << "Unrecorded@0";
  }
  OS << "\n";
  errs() << Line;
}

void UniversalDataPrefetch::reportInsertion(const PrefetchCandidate &C,
                                            const PlacementDecision &Plc) {
  if (!PrefetchVerboseDump)
    return;

  std::string Line;
  raw_string_ostream OS(Line);
  OS << "[Prefetch] placed in " << F.getName() << " for ";
  reportCandidateFields(OS, C);
  // What the distance was set to, and what was known about the loop when it was
  // set. A distance that reached the cap was asked for more lead than the cap
  // allows; where the trip count is unknown as well, nothing said the loop has
  // even that many iterations to give.
  OS << " dist=" << Plc.Distance;
  if (Plc.DataDistance)
    OS << " datadist=" << Plc.DataDistance;
  OS << " iter=" << Plc.IterTime
     << " trip=" << (Plc.TargetLoop ? estimateTripCount(Plc.TargetLoop) : 0);
  // Which loop it went in. Several loops in one function can inline the same
  // comparison and so report the same file and line, and without this they read
  // as one load prefetched several times -- omnetpp's findGateDesc has three
  // such loops, and that is exactly how it was misread.
  if (Plc.TargetLoop) {
    OS << " loop=";
    StringRef HeaderName = Plc.TargetLoop->getHeader()->getName();
    if (!HeaderName.empty()) {
      OS << HeaderName;
    } else {
      // A release build discards value names, and that is the build this line
      // is needed in: the three findGateDesc loops were misread in an LTO dump,
      // where every block is unnamed and the name above is empty. The loop's
      // own source line and nesting depth tell two loops apart without relying
      // on names surviving.
      OS << "hdr@";
      if (const DebugLoc &DL = Plc.TargetLoop->getStartLoc())
        OS << DL->getLine();
      else
        OS << "?";
      OS << ":d" << Plc.TargetLoop->getLoopDepth();
    }
  }
  // Direction A has no distance to report -- it fetches once, before the call.
  // What stands in for one is how many instructions are certain to run before
  // the load asks for the line.
  if (Plc.Dir == PrefetchDirection::DirectionA)
    OS << " lead=" << Plc.CallChainLead;
  // The batch direction likewise has no distance: the lead is the boundary
  // between the producing and consuming loops, and what is worth reporting
  // is how many producing stores the prefetches went after and the structural
  // lead that was estimated for them.
  if (Plc.Dir == PrefetchDirection::DirectionBBatch)
    OS << " batchstores=" << Plc.BatchStores.size()
       << " lead=" << Plc.BatchLead;
  OS << "\n";
  errs() << Line;
}

bool UniversalDataPrefetch::run() {
  // An imported definition is here only so that callers can inline it; code
  // generation drops it in favour of the module that owns it, the same way
  // MachineFunctionPass::runOnFunction does. A prefetch put in one reaches no
  // binary. Under ThinLTO that is most of what this pass would otherwise do,
  // every called function being imported once per calling module. Nothing is
  // lost by leaving it alone: where the callee survives uninlined, the address
  // is cloned out of it by the caller's own run.
  if (F.hasAvailableExternallyLinkage())
    return false;

  bool Changed = false;
  Budget = PrefetchBudgetPerFunction;

  // The callsite/mask-walk batch form is the only codegen that splits
  // blocks. Its emissions are collected here and run after the candidate
  // loop, so that no candidate's Loop pointers, cached SCEV entries or
  // block iterators are invalidated under it mid-flight.
  std::vector<std::pair<PrefetchCandidate *, PlacementDecision>>
      DeferredMaskWalks;
  auto SameMaskWalk = [](const PlacementDecision &A,
                         const PlacementDecision &B) {
    return A.BatchCall == B.BatchCall && A.BatchMask == B.BatchMask &&
           A.BatchArr == B.BatchArr && A.BatchElemTy == B.BatchElemTy;
  };
  // What a deferred walk costs is charged when it is deferred, not when it
  // is emitted: every candidate after it is admitted against the budget
  // that is left, and a charge that waits for the end of the loop leaves
  // the whole budget in view of all of them. The cost is what the walk
  // will actually add, given the ones already deferred -- a new loop for
  // the first reader of a mask (the twelve estimateHotPathCost admitted it
  // on), one GEP and one prefetch for a further offset into the same walk,
  // and nothing for an offset the walk already prefetches. A walk that
  // fails to emit keeps its charge; the budget errs low, as it does
  // everywhere else.
  auto DeferMaskWalk = [&](PrefetchCandidate &C, PlacementDecision P) {
    unsigned Cost = 12;
    for (const auto &D : DeferredMaskWalks) {
      if (!SameMaskWalk(D.second, P))
        continue;
      if (D.second.BatchOffset.getSExtValue() == P.BatchOffset.getSExtValue()) {
        Cost = 0;
        break;
      }
      Cost = 2;
    }
    chargeBudget(Cost);
    DeferredMaskWalks.emplace_back(&C, std::move(P));
  };

  auto AnnotatedLoads = [this] {
    unsigned N = 0;
    for (BasicBlock &BB : F)
      for (Instruction &I : BB)
        if (I.getMetadata(LLVMContext::MD_load_prof))
          ++N;
    return N;
  };

  LLVM_DEBUG({
    dbgs() << "[UniversalPrefetch] Processing function: " << F.getName()
           << " (profiled loads=" << AnnotatedLoads() << ")\n";
  });

  if (PrefetchVerboseDump) {
    errs() << "[Prefetch] Function: " << F.getName()
           << " (profiled loads=" << AnnotatedLoads() << ")\n";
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
    reportCandidate(C);
    // Whatever a previous candidate's refusal left behind says nothing about
    // this one. A gate that bumps no counter has to come out as unrecorded
    // rather than as the last gate that did.
    LastSkipCounter = nullptr;
    LastSkipLine = 0;

    // Asked here rather than anywhere earlier: cache lines have been merged by
    // now, so refusing a candidate removes it and changes nothing about the
    // ones that stay.
    if (isBelowProfileCountShare(C.Profile, CachedInfo.ProfileTotalCount)) {
      PREFETCH_SKIP(NumSkippedColdShare);
      reportRejection(C);
      continue;
    }

    // Step 2: For Layer 2 (cross-function), try partial inlining.
    // Clone the safe address computation from the callee, offset the IV
    // by the prefetch distance, and insert a prefetch in the loop header.
    if (C.Layer == CandidateLayer::CrossFunction) {
      // The batch pipeline is asked first under its flag, for the same
      // reason as in findPlacement: a callee load that reads a field of an
      // argument the caller filled a batch with has its lead in the loop
      // boundary, and a mask-walk prefetch at the fill call is the precise
      // placement where the slice clone's distance schedule is a stand-in.
      // Both layer's batch recognizers are tried; the callee may itself be
      // the consumer of a batch its caller filled (L1 form inside the
      // callee's loops) or the field reader of the caller's batch (L2).
      if (PrefetchBatchPipeline) {
        PlacementDecision BP;
        bool BatchPlaced = tryBatchPipelineL2(C, BP);
        if (!BatchPlaced)
          BatchPlaced = tryBatchPipelineStructField(C, BP);
        if (BatchPlaced && isProfitable(C, BP)) {
          // The mask-walk form splits blocks, so its emission is deferred
          // to after the candidate loop: no later candidate navigates a
          // CFG that moved under it. The store-follow form changes no
          // blocks and is emitted inline.
          if (BP.BatchCall) {
            DeferMaskWalk(C, std::move(BP));
            continue;
          }
          unsigned BBefore = 0;
          unsigned BAfter = 0;
          if (!BP.BatchStores.empty()) {
            BBefore = countHotPathInsts(
                LI->getLoopFor(BP.BatchStores.front().Store->getParent()));
          }
          if (generateCode(C, BP)) {
            if (!BP.BatchStores.empty())
              BAfter = countHotPathInsts(
                  LI->getLoopFor(BP.BatchStores.front().Store->getParent()));
            chargeBudget(BAfter - BBefore);
            Changed = true;
            reportInsertion(C, BP);
            continue;
          }
          // generateCode refused to emit what the recognizer shaped:
          // fall through to the slice clone below rather than dropping
          // the candidate on the batch's claim alone.
        }
        // A batch shape that is not profitable (or not emitted) is not a
        // verdict on the candidate, only on one placement of it. The
        // slice-clone form below still gets its turn -- the mutex and
        // logging loads kept theirs through it for exactly this reason.
      }
      Function *Callee = C.CallSite->getCalledFunction();
      if (!Callee) {
        PREFETCH_SKIP(NumSkippedSafety);
        reportRejection(C);
        continue;
      }

      if (!shouldPartialInline(Callee, C.CallSite)) {
        // The callee stamped its own exit; a stamp here would overwrite it.
        reportRejection(C);
        continue;
      }

      // Analyze callee slice
      PlacementDecision::CalleeSliceData SliceInfo;
      if (!analyzeCalleeSlice(Callee, C.Load, C.CallSite, C.L, SliceInfo)) {
        LLVM_DEBUG(dbgs() << "  Layer 2: callee slice unsafe, skipping\n");
        reportRejection(C);
        continue;
      }

      // Compute prefetch distance
      unsigned IterTime = estimateIterationTime(C.L);
      if (IterTime == 0) {
        PREFETCH_SKIP(NumSkippedDistance);
        reportRejection(C);
        continue;
      }
      unsigned Distance = latencyInIterations(C.Profile, IterTime);
      if (!distanceWithinReach(C.L, Distance)) {
        reportRejection(C);
        continue;
      }
      if (Distance > PrefetchMaxIterationsAhead) {
        LLVM_DEBUG(dbgs() << "  Layer 2: distance " << Distance << " capped at "
                          << PrefetchMaxIterationsAhead << "\n");
        Distance = PrefetchMaxIterationsAhead;
      }

      if (!fitDistanceToTripCount(C.L, Distance)) {
        reportRejection(C);
        continue;
      }

      // Check profitability with TTI-based cost model
      PlacementDecision P;
      P.Dir = PrefetchDirection::DirectionB; // reuse DirectionB for cost
      P.CalleeSlice = std::move(SliceInfo);
      if (!isProfitable(C, P)) {
        reportRejection(C);
        continue;
      }

      // Generate code
      unsigned Before = countHotPathInsts(C.L);
      if (generatePartialInlinePrefetch(C, *P.CalleeSlice, C.L, Distance)) {
        chargeBudget(countHotPathInsts(C.L) - Before);
        // Filled in here rather than above so that only the report changes:
        // isProfitable reads both fields, and setting them before it would move
        // the decision, not just the line describing it. A successful Layer 2
        // placement used to leave no trace at all in the dump, which is why
        // 502.gcc_r's census read 94 placements against 253 linked prfm.
        P.TargetLoop = C.L;
        P.Distance = Distance;
        P.IterTime = estimateIterationTime(C.L);
        reportInsertion(C, P);
        Changed = true;
      } else {
        reportRejection(C);
      }
      continue;
    }

    // Step 4: Find placement
    PlacementDecision P = findPlacement(C);
    if (P.Dir == PrefetchDirection::Skip) {
      LLVM_DEBUG(dbgs() << "  Skipped: no valid placement\n");
      reportRejection(C);
      continue;
    }

    // A schedule that is more than what is left of the allowance is not simply
    // turned away. The prefetches covering the address slice sit further ahead
    // and are the larger part of what the candidate costs, and giving them up
    // leaves the data prefetch, which is where most of the benefit was; so ask
    // again without them before giving up on the candidate. The ones for the
    // loads deeper down go first: each of those is a whole second clone of the
    // slice, where an index prefetch is one address and a call.
    if (estimateHotPathCost(C, P) > Budget && P.numDeepPrefetches() > 0) {
      LLVM_DEBUG(dbgs() << "  Does not fit in " << Budget
                        << " instructions; retrying without the prefetches for "
                           "the deeper loads\n");
      P.DeepDistances.assign(P.DeepDistances.size(), 0);
      // An index load's distance was set from the furthest clone that reads it,
      // and the clone a deep load's prefetch would have made was the furthest.
      // With that prefetch gone nothing reads the slice that far ahead any
      // more, so leaving the index prefetch out there fetches a line the loop
      // will not reach for many more iterations than it needs to. Schedule
      // again, from what is actually left to read it.
      scheduleSliceDistances(P, P.DataDistance, P.IterTime,
                             PrefetchMaxIterationsAhead,
                             /*WithDeepPrefetches=*/false);
    }

    if (estimateHotPathCost(C, P) > Budget && P.numIndexPrefetches() > 0) {
      LLVM_DEBUG(dbgs() << "  Does not fit in " << Budget
                        << " instructions; retrying without the index "
                           "prefetches\n");
      P.IndexDistances.assign(P.IndexDistances.size(), 0);
    }

    // Step 5: Check profitability. A cloned-slice placement that fails here
    // is refused for a distance the reader's own loop cannot supply -- and
    // the two reasons a loop cannot supply a distance (a trip count too
    // short to cover the latency, an iteration time too small for any
    // distance) are both properties of the reader, not of the data. The
    // batch-pipeline placement reads the same data with a lead that is not
    // a distance at all, so it is tried here rather than losing the
    // candidate to the coverage gate. Only under its own flag, and only
    // where the refused placement was a same-loop one.
    if (!isProfitable(C, P)) {
      if ((P.Dir == PrefetchDirection::DirectionBIndirect ||
           P.Dir == PrefetchDirection::DirectionB) &&
          tryBatchPipelinePlacement(C, P) && isProfitable(C, P)) {
        // fall through with the batch placement
      } else {
        LLVM_DEBUG(dbgs() << "  Skipped: not profitable\n");
        reportRejection(C);
        continue;
      }
    }

    // Step 6: Generate code. What the candidate costs is only known once its
    // code is there, so what is charged is what was actually added rather than
    // the floor the check above admitted it on.
    // What the codegen step charges is the instruction growth of the loop
    // the prefetches land in, which for every direction before this one is
    // TargetLoop. The batch direction is the exception: its prefetches go
    // into the producing loop's blocks, so that is the loop whose growth is
    // charged; the callsite form generates its own loop between the fill
    // call and the consumer, and what that costs the function is charged
    // wholesale by DeferMaskWalk.
    // As in the cross-function branch above: the callsite form's emission
    // is deferred past the candidate loop, and only it is.
    if (P.Dir == PrefetchDirection::DirectionBBatch && P.BatchCall) {
      DeferMaskWalk(C, std::move(P));
      continue;
    }
    unsigned Before;
    if (P.Dir == PrefetchDirection::DirectionBBatch && !P.BatchStores.empty())
      Before = countHotPathInsts(
          LI->getLoopFor(P.BatchStores.front().Store->getParent()));
    else
      Before = countHotPathInsts(P.TargetLoop);
    if (generateCode(C, P)) {
      unsigned After;
      if (P.Dir == PrefetchDirection::DirectionBBatch && !P.BatchStores.empty())
        After = countHotPathInsts(
            LI->getLoopFor(P.BatchStores.front().Store->getParent()));
      else
        After = countHotPathInsts(P.TargetLoop);
      chargeBudget(After - Before);
      Changed = true;
      reportInsertion(C, P);
    } else {
      reportRejection(C);
    }
  }

  // The deferred mask-walk emissions, in the order they placed, one loop
  // per walk: every placement walking the same mask of the same call is
  // emitted into the loop of the first one. Their budget was charged when
  // they were deferred.
  SmallVector<bool, 8> Emitted(DeferredMaskWalks.size(), false);
  for (size_t I = 0; I < DeferredMaskWalks.size(); ++I) {
    if (Emitted[I])
      continue;
    SmallVector<std::pair<PrefetchCandidate *, const PlacementDecision *>, 4>
        Group;
    for (size_t J = I; J < DeferredMaskWalks.size(); ++J) {
      if (Emitted[J] || !SameMaskWalk(DeferredMaskWalks[I].second,
                                      DeferredMaskWalks[J].second))
        continue;
      Emitted[J] = true;
      Group.emplace_back(DeferredMaskWalks[J].first,
                         &DeferredMaskWalks[J].second);
    }
    bool Generated = generateMaskWalkCode(Group);
    for (const auto &[C, P] : Group) {
      if (Generated) {
        Changed = true;
        reportInsertion(*C, *P);
      } else {
        PREFETCH_SKIP(NumSkippedSafety);
        reportRejection(*C);
      }
    }
  }

  // Print summary
  LLVM_DEBUG({
    dbgs() << "\n[UniversalPrefetch] === Summary for " << F.getName()
           << " ===\n";
    dbgs() << "  Candidates: " << Candidates.size() << "\n";
    dbgs() << "  Prefetches inserted: "
           << (NumPrefetchesDirB + NumPrefetchesDirBIndirect +
               NumPrefetchesDirA + NumPromotedPrefetches + NumChasePipelines +
               NumChasePayloadPrefetches)
           << "\n";
    dbgs() << "  Skipped (profit): " << NumSkippedProfit << "\n";
    dbgs() << "  Skipped (budget): " << NumSkippedBudget << "\n";
    dbgs() << "  Skipped (tlb walk): " << NumSkippedTlbWalk << "\n";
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
    LazyBlockFrequencyInfoPass::getLazyBFIAnalysisUsage(AU);
    AU.addRequired<DominatorTreeWrapperPass>();
    AU.addRequired<LoopInfoWrapperPass>();
    AU.addRequiredID(LoopSimplifyID);
    AU.addRequired<OptimizationRemarkEmitterWrapperPass>();
    AU.addRequired<ProfileSummaryInfoWrapperPass>();
    AU.addRequired<ScalarEvolutionWrapperPass>();
    AU.addRequired<TargetLibraryInfoWrapperPass>();
    AU.addRequired<TargetTransformInfoWrapperPass>();
  }

  bool doInitialization(Module &M) override {
    UniversalDataPrefetch::invalidateDelinquentInfo();
    return false;
  }

  bool runOnFunction(Function &F) override {
    if (skipFunction(F))
      return false;

    auto *AA = &getAnalysis<AAResultsWrapperPass>().getAAResults();
    auto *BFI = &getAnalysis<LazyBlockFrequencyInfoPass>().getBFI();
    auto *DT = &getAnalysis<DominatorTreeWrapperPass>().getDomTree();
    auto *LI = &getAnalysis<LoopInfoWrapperPass>().getLoopInfo();
    auto *SE = &getAnalysis<ScalarEvolutionWrapperPass>().getSE();
    auto *TTI = &getAnalysis<TargetTransformInfoWrapperPass>().getTTI(F);
    auto *ORE = &getAnalysis<OptimizationRemarkEmitterWrapperPass>().getORE();
    auto *PSI = &getAnalysis<ProfileSummaryInfoWrapperPass>().getPSI();

    // AA answers for any function this pass is not running on are built from
    // the analyses of that function, and the library info is one of them: an
    // immutable pass hands it out for whichever function is asked after.
    auto GetTLI = [this](Function &G) -> TargetLibraryInfo & {
      return getAnalysis<TargetLibraryInfoWrapperPass>().getTLI(G);
    };

    UniversalDataPrefetch Impl(F, AA, BFI, DT, LI, SE, TTI, ORE, PSI, GetTLI);
    return Impl.run();
  }
};

class UniversalPrefetchAnnotationLegacyPass : public ModulePass {
public:
  static char ID;

  UniversalPrefetchAnnotationLegacyPass() : ModulePass(ID) {
    initializeUniversalPrefetchAnnotationLegacyPassPass(
        *PassRegistry::getPassRegistry());
  }

  void getAnalysisUsage(AnalysisUsage &AU) const override {
    AU.setPreservesAll();
  }

  bool runOnModule(Module &M) override {
    // This pass is reached only through -enable-universal-prefetcher, so an
    // unset profile here is a build that asked for prefetching and will get
    // none. The file given to -fprofile-sample-use used to be read in its
    // place; a build that relied on that lands here, and this is what tells
    // it why. Once: it is a build-wide setting, and a ThinLTO link runs the
    // pass once per module.
    if (PrefetchProfileFile.empty()) {
      // Function-local static: initialised once, and thread-safely.
      static const bool Warned = [] {
        WithColor::warning()
            << "-enable-universal-prefetcher is set but -prefetch-profile-file "
               "is not; no load profile is read and no prefetch is placed (a "
               "-fprofile-sample-use profile is not read as the load "
               "profile)\n";
        return true;
      }();
      (void)Warned;
    }
    // The pass writes metadata and nothing else, so telling the pass manager
    // nothing changed is right even where loads were annotated.
    annotateLoadProfiles(M);
    return false;
  }
};

} // end anonymous namespace

char UniversalPrefetchAnnotationLegacyPass::ID = 0;
INITIALIZE_PASS(UniversalPrefetchAnnotationLegacyPass,
                "universal-prefetch-annotate",
                "Universal Prefetch Load Profile Annotation", false, false)

ModulePass *llvm::createUniversalPrefetchAnnotationPass() {
  return new UniversalPrefetchAnnotationLegacyPass();
}

char UniversalDataPrefetchLegacyPass::ID = 0;
INITIALIZE_PASS_BEGIN(UniversalDataPrefetchLegacyPass,
                      "universal-data-prefetch", "Universal Data Prefetch",
                      false, false)
INITIALIZE_PASS_DEPENDENCY(AAResultsWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LazyBFIPass)
INITIALIZE_PASS_DEPENDENCY(DominatorTreeWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LoopInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(LoopSimplify)
INITIALIZE_PASS_DEPENDENCY(OptimizationRemarkEmitterWrapperPass)
INITIALIZE_PASS_DEPENDENCY(ProfileSummaryInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(ScalarEvolutionWrapperPass)
INITIALIZE_PASS_DEPENDENCY(TargetLibraryInfoWrapperPass)
INITIALIZE_PASS_DEPENDENCY(TargetTransformInfoWrapperPass)
INITIALIZE_PASS_END(UniversalDataPrefetchLegacyPass, "universal-data-prefetch",
                    "Universal Data Prefetch", false, false)

FunctionPass *llvm::createUniversalDataPrefetchPass() {
  return new UniversalDataPrefetchLegacyPass();
}

// ============================================================================
// New PM pass
// ============================================================================

PreservedAnalyses UniversalDataPrefetchPass::run(Function &F,
                                                 FunctionAnalysisManager &AM) {
  auto &AA = AM.getResult<AAManager>(F);
  auto &BFI = AM.getResult<BlockFrequencyAnalysis>(F);
  auto &DT = AM.getResult<DominatorTreeAnalysis>(F);
  auto &LI = AM.getResult<LoopAnalysis>(F);
  auto &SE = AM.getResult<ScalarEvolutionAnalysis>(F);
  auto &TTI = AM.getResult<TargetIRAnalysis>(F);
  auto &ORE = AM.getResult<OptimizationRemarkEmitterAnalysis>(F);
  // A module analysis cannot be computed from a function pass, so a pipeline
  // that wants the gate asks for it with require<profile-summary>.
  auto *PSI = AM.getResult<ModuleAnalysisManagerFunctionProxy>(F)
                  .getCachedResult<ProfileSummaryAnalysis>(*F.getParent());

  // Library info on demand for whichever function a callee query names -- the
  // analysis is a pure function of the function and its module's triple.
  auto GetTLI = [&AM](Function &G) -> TargetLibraryInfo & {
    return AM.getResult<TargetLibraryAnalysis>(G);
  };

  UniversalDataPrefetch Impl(F, &AA, &BFI, &DT, &LI, &SE, &TTI, &ORE, PSI,
                             GetTLI);
  bool Changed = Impl.run();

  if (!Changed)
    return PreservedAnalyses::all();
  PreservedAnalyses PA;
  if (!Impl.changedCFG())
    PA.preserveSet<CFGAnalyses>();
  return PA;
}

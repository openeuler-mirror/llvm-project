//===- llvm-profgen.cpp - LLVM SPGO profile generation tool -----*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// llvm-profgen generates SPGO profiles from perf script ouput.
//
//===----------------------------------------------------------------------===//

#include "ErrorHandling.h"
#include "PerfReader.h"
#include "ProfileGenerator.h"
#include "ProfiledBinary.h"
#include "llvm/DebugInfo/Symbolize/SymbolizableModule.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/InitLLVM.h"
#include "llvm/Support/TargetSelect.h"
#include "llvm/Support/VirtualFileSystem.h"
#include <algorithm>
#include <array>

static cl::OptionCategory ProfGenCategory("ProfGen Options");

static cl::opt<std::string> PerfScriptFilename(
    "perfscript", cl::value_desc("perfscript"),
    cl::desc("Path of perf-script trace created by Linux perf tool with "
             "`script` command(the raw perf.data should be profiled with -b)"),
    cl::cat(ProfGenCategory));
static cl::alias PSA("ps", cl::desc("Alias for --perfscript"),
                     cl::aliasopt(PerfScriptFilename));

static cl::opt<std::string> PerfDataFilename(
    "perfdata", cl::value_desc("perfdata"),
    cl::desc("Path of raw perf data created by Linux perf tool (it should be "
             "profiled with -b)"),
    cl::cat(ProfGenCategory));
static cl::alias PDA("pd", cl::desc("Alias for --perfdata"),
                     cl::aliasopt(PerfDataFilename));

static cl::opt<std::string> UnsymbolizedProfFilename(
    "unsymbolized-profile", cl::value_desc("unsymbolized profile"),
    cl::desc("Path of the unsymbolized profile created by "
             "`llvm-profgen` with `--skip-symbolization`"),
    cl::cat(ProfGenCategory));
static cl::alias UPA("up", cl::desc("Alias for --unsymbolized-profile"),
                     cl::aliasopt(UnsymbolizedProfFilename));

static cl::opt<std::string> SampleProfFilename(
    "llvm-sample-profile", cl::value_desc("llvm sample profile"),
    cl::desc("Path of the LLVM sample profile"), cl::cat(ProfGenCategory));

static cl::opt<std::string> SPEOutputFile("spe-out", cl::value_desc("spe-out"),
                                          cl::init(""),
                                          cl::desc("Output profile file path"),
                                          cl::cat(ProfGenCategory));

static cl::opt<std::string>
    BinaryPath("binary", cl::value_desc("binary"), cl::Required,
               cl::desc("Path of profiled executable binary."),
               cl::cat(ProfGenCategory));

static cl::opt<uint32_t>
    ProcessId("pid", cl::value_desc("process Id"), cl::init(0),
              cl::desc("Process Id for the profiled executable binary."),
              cl::cat(ProfGenCategory));

static cl::opt<std::string> DebugBinPath(
    "debug-binary", cl::value_desc("debug-binary"),
    cl::desc("Path of debug info binary, llvm-profgen will load the DWARF info "
             "from it instead of the executable binary."),
    cl::cat(ProfGenCategory));

extern cl::opt<bool> ShowDisassemblyOnly;
extern cl::opt<bool> ShowSourceLocations;
extern cl::opt<bool> SkipSymbolization;

using namespace llvm;
// === ARM SPE raw decode support ===
#include "PerfDataFileReader.h"

static cl::opt<std::string> SPEPerfDataFilename(
    "spe-perfdata", cl::value_desc("spe-perfdata"),
    cl::desc("Path of raw perf.data with ARM SPE data. "
             "Use --spe-raw-decode to decode SPE packets directly."),
    cl::cat(ProfGenCategory));

static cl::opt<bool>
    SPERawDecode("spe-raw-decode", cl::init(false),
                 cl::desc("Decode ARM SPE packets directly from perf.data "
                          "to generate load latency profile (SecLoadProfile)"),
                 cl::cat(ProfGenCategory));

static cl::opt<unsigned>
    SPETopN("spe-top-n", cl::init(0),
            cl::desc("Only keep the top N hottest load addresses (0=all)"),
            cl::cat(ProfGenCategory));

static cl::opt<unsigned> SPEMinLatency(
    "spe-min-latency", cl::init(0),
    cl::desc("Drop samples that completed in fewer than this many cycles. The "
             "default keeps all of them, and it should be left there: what a "
             "load costs is not its slowest access but how often it takes one, "
             "and discarding the fast accesses leaves no way to tell a load "
             "that misses every time from one that misses once in fifty. "
             "The same goes for the hardware's own min_latency filter at "
             "record time. Provided for reproducing profiles collected that "
             "way."),
    cl::cat(ProfGenCategory));

/// SPE samples aggregated for one instruction address.
struct AddrStats {
  uint64_t TotalCount = 0;
  uint64_t TotalLatency = 0;
  uint16_t MaxLatency = 0;
  // One bucket per sampleprof::LoadProfileEntry::DataSourceType, with unknown
  // last. A load is served by whatever level happens to hold the line that
  // time, so the level seen on any one sample says nothing about the load; what
  // characterizes it is how the samples divide across the levels, which is what
  // is carried through to the profile.
  static constexpr unsigned UnknownBucket =
      sampleprof::LoadProfileEntry::NumDataSources;
  std::array<uint64_t, UnknownBucket + 1> SourceCounts = {};
  uint64_t TlbWalkCount = 0;

  static unsigned bucketOf(uint8_t Source) {
    return Source < UnknownBucket ? Source : UnknownBucket;
  }
};

static int runSPERawDecode(StringRef BinaryPath, StringRef PerfDataPath,
                           StringRef OutputFile) {
  using namespace llvm;
  using namespace sampleprof;

  errs() << "[SPE] Binary: " << BinaryPath << "\n";
  errs() << "[SPE] Perf data: " << PerfDataPath << "\n";

  // 1. Parse perf.data
  PerfDataFileReader Reader(PerfDataPath);
  if (!Reader.parse()) {
    errs() << "[SPE] Failed to parse perf.data\n";
    return 1;
  }

  if (!Reader.isARMSPE()) {
    errs() << "[SPE] perf.data does not contain ARM SPE data\n";
    return 1;
  }

  // 2. Process SPE chunks → load samples
  auto Samples = processSPEChunks(Reader.getSPEChunks());
  if (Samples.empty()) {
    errs() << "[SPE] No load samples found\n";
    return 1;
  }

  // 3. Load binary for symbolization
  ProfiledBinary Binary(BinaryPath, "");

  // 3a. Process MMAP2 events to set binary base address
  //     This maps runtime virtual addresses to binary preferred addresses
  for (const auto &Evt : Reader.getMmap2Events()) {
    StringRef MmapPath(Evt.Filename);
    if (!MmapPath.contains(sys::path::filename(BinaryPath)) ||
        !(Evt.Prot & 0x4))
      continue;
    // A binary can have several executable mappings. canonicalizeVirtualAddress
    // computes Addr - BaseAddress + PreferredBaseAddress, where the preferred
    // address is that of the *first text segment*, so BaseAddress is only
    // meaningful for the mapping of that same segment. Match on the file offset
    // to pick it, otherwise every symbolized address is off by the difference
    // between the two segments' file offsets.
    if (Evt.Pgoff != Binary.getTextSegmentOffset())
      continue;
    Binary.setBaseAddress(Evt.Addr);
    Binary.setIsLoadedByMMap(true);
    break;
  }

  // 4. Aggregate samples by address (convert runtime VA to binary address)
  std::unordered_map<uint64_t, AddrStats> Stats;
  for (const auto &S : Samples) {
    if (S.Latency < SPEMinLatency)
      continue;
    // Convert runtime virtual address to binary preferred address
    uint64_t CanonicalAddr = Binary.canonicalizeVirtualAddress(S.PC);
    auto &Stat = Stats[CanonicalAddr];
    Stat.TotalCount++;
    Stat.TotalLatency += S.Latency;
    Stat.MaxLatency = std::max(Stat.MaxLatency, S.Latency);
    Stat.SourceCounts[AddrStats::bucketOf(S.DataSource)]++;
    Stat.TlbWalkCount += S.TlbWalk;
  }

  // 5. Sort by hotness (count * avg_latency)
  std::vector<std::pair<uint64_t, AddrStats>> Sorted;
  for (const auto &KV : Stats) {
    uint64_t Hotness =
        KV.second.TotalCount * (KV.second.TotalLatency / KV.second.TotalCount);
    Sorted.emplace_back(KV.first, KV.second);
    Sorted.back().second.TotalCount = Hotness; // reuse for sorting
  }
  std::sort(Sorted.begin(), Sorted.end(), [](const auto &A, const auto &B) {
    return A.second.TotalCount > B.second.TotalCount;
  });

  // 6. Generate SampleProfileMap with SecLoadProfile
  SampleProfileMap ProfileMap;
  std::set<std::string> NameStorage;

  unsigned NumToProcess =
      SPETopN > 0 ? std::min((size_t)SPETopN, Sorted.size()) : Sorted.size();

  for (unsigned i = 0; i < NumToProcess; i++) {
    uint64_t Addr = Sorted[i].first;
    AddrStats &Stat = Stats[Addr];

    // Get frame location from binary
    // getCachedFrameLocationStack will return empty if the address
    // is not in the binary's code range, so we don't need a separate
    // addressIsCode check.
    auto FrameVec = Binary.getCachedFrameLocationStack(Addr);
    if (FrameVec.empty())
      continue;

    // Get function name and line offset
    FunctionId FuncId = FrameVec.back().Func;
    NameStorage.insert(FuncId.str());

    uint32_t LineOffset = FrameVec.back().Location.LineOffset;
    // getCachedFrameLocationStack returns the raw DWARF discriminator, but the
    // consumer (UniversalDataPrefetch::getLoadProfile) keys on the base
    // discriminator. Decode here so both sides agree.
    uint32_t Discriminator = ProfileGeneratorBase::getBaseDiscriminator(
        FrameVec.back().Location.Discriminator, Binary.useFSDiscriminator());

    // Create or get FunctionSamples
    SampleContext Context(FuncId);
    FunctionSamples &FS = ProfileMap[Context];
    FS.setContext(Context);
    FS.addTotalSamples(Stat.TotalCount);
    FS.addHeadSamples(Stat.TotalCount);
    FS.addBodySamples(LineOffset, Discriminator, Stat.TotalCount);

    // Add LoadProfileEntry
    LoadProfileEntry Entry;
    Entry.Count = Stat.TotalCount;
    Entry.AvgLatency = Stat.TotalLatency / Stat.TotalCount;
    Entry.MaxLatency = Stat.MaxLatency;
    // The whole distribution, not the level that answered most of the samples:
    // a load answered by DRAM one time in ten and out of L1 the rest is a
    // different thing from one answered by DRAM every time, and both name DRAM
    // as their dominant level only in the second case. Samples whose level went
    // undetermined stay in the unknown bucket and are carried in no share.
    for (unsigned K = 0; K < LoadProfileEntry::NumDataSources; ++K)
      Entry.SourceCounts[K] = Stat.SourceCounts[K];
    Entry.TlbWalkCount = Stat.TlbWalkCount;
    FS.addLoadProfile(LineOffset, Discriminator, Entry);

    // The address is printed alongside the source location because several
    // loads of one line are one entry in the profile and separate ones here,
    // and telling them apart is what says which of them the samples went to.
    errs() << "[SPE] " << FuncId << " off=" << LineOffset << " at "
           << format_hex(Addr, 0, true) << " lat=" << Entry.AvgLatency
           << " count=" << Entry.Count << " src={";
    for (unsigned K = 0; K < LoadProfileEntry::NumDataSources; ++K)
      errs() << (K ? "," : "") << Entry.SourceCounts[K];
    errs() << "} unknown=" << Stat.SourceCounts[AddrStats::UnknownBucket]
           << " tlbwalk=" << Entry.TlbWalkCount << "\n";
  }

  // 7. Write profile
  auto WriterOrErr = SampleProfileWriter::create(OutputFile, SPF_Ext_Binary);
  if (auto EC = WriterOrErr.getError()) {
    errs() << "[SPE] Error creating writer: " << EC.message() << "\n";
    return 1;
  }
  auto Writer = std::move(WriterOrErr.get());
  if (auto EC = Writer->write(ProfileMap)) {
    errs() << "[SPE] Error writing profile: " << EC.message() << "\n";
    return 1;
  }

  errs() << "[SPE] Profile written to " << OutputFile << "\n";
  errs() << "[SPE] Total functions: " << ProfileMap.size() << "\n";
  errs() << "[SPE] Total load samples: " << Samples.size() << "\n";
  return 0;
}
using namespace sampleprof;

// Validate the command line input.
static void validateCommandLine() {
  // Allow the missing perfscript if we only use to show binary disassembly.
  if (!ShowDisassemblyOnly && !SPERawDecode) {
    // Validate input profile is provided only once
    bool HasPerfData = PerfDataFilename.getNumOccurrences() > 0;
    bool HasPerfScript = PerfScriptFilename.getNumOccurrences() > 0;
    bool HasUnsymbolizedProfile =
        UnsymbolizedProfFilename.getNumOccurrences() > 0;
    bool HasSampleProfile = SampleProfFilename.getNumOccurrences() > 0;
    uint16_t S =
        HasPerfData + HasPerfScript + HasUnsymbolizedProfile + HasSampleProfile;
    if (S != 1) {
      std::string Msg =
          S > 1
              ? "`--perfscript`, `--perfdata` and `--unsymbolized-profile` "
                "cannot be used together."
              : "Perf input file is missing, please use one of `--perfscript`, "
                "`--perfdata` and `--unsymbolized-profile` for the input.";
      exitWithError(Msg);
    }

    auto CheckFileExists = [](bool H, StringRef File) {
      if (H && !llvm::sys::fs::exists(File)) {
        std::string Msg = "Input perf file(" + File.str() + ") doesn't exist.";
        exitWithError(Msg);
      }
    };

    CheckFileExists(HasPerfData, PerfDataFilename);
    CheckFileExists(HasPerfScript, PerfScriptFilename);
    CheckFileExists(HasUnsymbolizedProfile, UnsymbolizedProfFilename);
    CheckFileExists(HasSampleProfile, SampleProfFilename);
  }

  if (!llvm::sys::fs::exists(BinaryPath)) {
    std::string Msg = "Input binary(" + BinaryPath + ") doesn't exist.";
    exitWithError(Msg);
  }

  if (CSProfileGenerator::MaxCompressionSize < -1) {
    exitWithError("Value of --compress-recursion should >= -1");
  }
  if (ShowSourceLocations && !ShowDisassemblyOnly) {
    exitWithError("--show-source-locations should work together with "
                  "--show-disassembly-only!");
  }
}

static PerfInputFile getPerfInputFile() {
  PerfInputFile File;
  if (PerfDataFilename.getNumOccurrences()) {
    File.InputFile = PerfDataFilename;
    File.Format = PerfFormat::PerfData;
  } else if (PerfScriptFilename.getNumOccurrences()) {
    File.InputFile = PerfScriptFilename;
    File.Format = PerfFormat::PerfScript;
  } else if (UnsymbolizedProfFilename.getNumOccurrences()) {
    File.InputFile = UnsymbolizedProfFilename;
    File.Format = PerfFormat::UnsymbolizedProfile;
  }
  return File;
}

int main(int argc, const char *argv[]) {
  InitLLVM X(argc, argv);

  // Initialize targets and assembly printers/parsers.
  InitializeAllTargetInfos();
  InitializeAllTargetMCs();
  InitializeAllDisassemblers();

  cl::HideUnrelatedOptions({&ProfGenCategory, &getColorCategory()});
  cl::ParseCommandLineOptions(argc, argv, "llvm SPGO profile generator\n");
  validateCommandLine();

  // Load symbols and disassemble the code of a given binary.
  std::unique_ptr<ProfiledBinary> Binary =
      std::make_unique<ProfiledBinary>(BinaryPath, DebugBinPath);
  if (ShowDisassemblyOnly)
    return EXIT_SUCCESS;

  // SPE raw decode mode: decode ARM SPE packets directly from perf.data
  if (SPERawDecode) {
    std::string Output = SPEOutputFile.getNumOccurrences() > 0
                             ? SPEOutputFile.getValue()
                             : "spe_profile.afdo";
    return runSPERawDecode(BinaryPath, SPEPerfDataFilename, Output);
  }

  if (SampleProfFilename.getNumOccurrences()) {
    LLVMContext Context;
    auto FS = vfs::getRealFileSystem();
    auto ReaderOrErr =
        SampleProfileReader::create(SampleProfFilename, Context, *FS);
    std::unique_ptr<sampleprof::SampleProfileReader> Reader =
        std::move(ReaderOrErr.get());
    Reader->read();
    std::unique_ptr<ProfileGeneratorBase> Generator =
        ProfileGeneratorBase::create(Binary.get(), Reader->getProfiles(),
                                     Reader->profileIsCS());
    Generator->generateProfile();
    Generator->write();
  } else {
    std::optional<uint32_t> PIDFilter;
    if (ProcessId.getNumOccurrences())
      PIDFilter = ProcessId;
    PerfInputFile PerfFile = getPerfInputFile();
    std::unique_ptr<PerfReaderBase> Reader =
        PerfReaderBase::create(Binary.get(), PerfFile, PIDFilter);
    // Parse perf events and samples
    Reader->parsePerfTraces();

    if (SkipSymbolization)
      return EXIT_SUCCESS;

    std::unique_ptr<ProfileGeneratorBase> Generator =
        ProfileGeneratorBase::create(Binary.get(), &Reader->getSampleCounters(),
                                     Reader->profileIsCS());
    Generator->generateProfile();
    Generator->write();
  }

  return EXIT_SUCCESS;
}

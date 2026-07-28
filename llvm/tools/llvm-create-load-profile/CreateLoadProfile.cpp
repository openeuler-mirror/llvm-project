//===- CreateLoadProfile.cpp - Generate sample profile with SecLoadProfile ===//
//
// This tool generates an ExtBinary sample profile file containing
// SecLoadProfile entries. It's used for testing the universal data
// prefetcher pass.
//
// Usage:
//   llvm-create-load-profile --output=prof.afdo \
//     --function=foo --line=3 --latency=180 --count=100
//
// Multiple --function entries can be specified.
//===----------------------------------------------------------------------===//

#include "llvm/ProfileData/SampleProf.h"
#include "llvm/ProfileData/SampleProfWriter.h"
#include "llvm/Support/CommandLine.h"
#include "llvm/Support/Error.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"

#include <deque>
#include <string>

using namespace llvm;
using namespace sampleprof;

static cl::opt<std::string> OutputFile(
    "output", cl::Required, cl::desc("Output profile file path"),
    cl::value_desc("file"));

static cl::list<std::string> FuncSpecs(
    "function", cl::ZeroOrMore,
    cl::desc("Function spec: name:line_offset:avg_latency:count[:max_latency]"
             "[:data_source]"),
    cl::value_desc("spec"));

static cl::list<std::string> CallsiteSpecs(
    "callsite", cl::ZeroOrMore,
    cl::desc("Callsite spec: caller:line_offset:discriminator:callee "
             "(links callee profile into caller's inline tree for LTO)"),
    cl::value_desc("spec"));

static cl::opt<unsigned> DefaultMinLatency(
    "min-latency", cl::init(50), cl::Hidden,
    cl::desc("Minimum latency to mark as delinquent (for reference)"));

int main(int argc, const char *argv[]) {
  cl::ParseCommandLineOptions(argc, argv,
                              "Generate sample profile with SecLoadProfile\n");

  SampleProfileMap ProfileMap;

  // Keep function names alive since SampleContext/FunctionSamples store
  // StringRefs (non-owning) to the name data. Use deque to avoid
  // reallocation when pushing back (vector may move strings on resize).
  std::deque<std::string> NameStorage;

  for (const std::string &Spec : FuncSpecs) {
    // Parse spec: name:line_offset:avg_latency:count[:max_latency][:data_source]
    SmallVector<StringRef, 6> Parts;
    StringRef(Spec).split(Parts, ':');
    if (Parts.size() < 4) {
      errs() << "Error: invalid function spec '" << Spec
             << "', expected name:line_offset:avg_latency:count\n";
      return 1;
    }

    NameStorage.push_back(Parts[0].str());
    StringRef FuncName = NameStorage.back();
    uint32_t LineOffset;
    uint32_t AvgLatency;
    uint64_t Count;
    uint16_t MaxLatency = 0;
    uint8_t DataSource = LoadProfileEntry::DS_DRAM;

    if (Parts[1].getAsInteger(10, LineOffset) ||
        Parts[2].getAsInteger(10, AvgLatency) ||
        Parts[3].getAsInteger(10, Count)) {
      errs() << "Error: invalid numbers in spec '" << Spec << "'\n";
      return 1;
    }
    if (Parts.size() > 4)
      Parts[4].getAsInteger(10, MaxLatency);
    if (Parts.size() > 5)
      Parts[5].getAsInteger(10, DataSource);

    if (MaxLatency == 0)
      MaxLatency = AvgLatency;

    // Get or create FunctionSamples
    SampleContext Context(FuncName);
    FunctionSamples &FS = ProfileMap[Context];
    FS.setName(FuncName);
    FS.addTotalSamples(Count);
    FS.addHeadSamples(Count);

    // Add a body sample at the line offset (so the function appears in profile)
    FS.addBodySamples(LineOffset, 0, Count);

    // Add the load profile entry
    LoadProfileEntry Entry;
    Entry.Count = Count;
    Entry.AvgLatency = AvgLatency;
    Entry.MaxLatency = MaxLatency;
    Entry.DataSource = DataSource;
    FS.addLoadProfile(LineOffset, 0, Entry);

    outs() << "Added load profile for " << FuncName << " at line offset "
           << LineOffset << ": latency=" << AvgLatency
           << " count=" << Count << "\n";
  }

  // Process callsite specs: link callee profiles into caller's inline tree.
  // This is needed for LTO/ThinLTO where the callee may be inlined into
  // the caller. Without callsite info, findFunctionSamples() can't
  // traverse the inline chain to find the callee's LoadProfile.
  for (const std::string &Spec : CallsiteSpecs) {
    SmallVector<StringRef, 4> Parts;
    StringRef(Spec).split(Parts, ':');
    if (Parts.size() < 4) {
      errs() << "Error: invalid callsite spec '" << Spec
             << "', expected caller:line_offset:discriminator:callee\n";
      return 1;
    }

    NameStorage.push_back(Parts[0].str());
    StringRef CallerName = NameStorage.back();
    NameStorage.push_back(Parts[3].str());
    StringRef CalleeName = NameStorage.back();

    uint32_t LineOffset;
    uint32_t Discriminator;
    if (Parts[1].getAsInteger(10, LineOffset) ||
        Parts[2].getAsInteger(10, Discriminator)) {
      errs() << "Error: invalid numbers in callsite spec '" << Spec << "'\n";
      return 1;
    }

    // Get caller's FunctionSamples
    SampleContext CallerCtx(CallerName);
    FunctionSamples &CallerFS = ProfileMap[CallerCtx];
    CallerFS.setName(CallerName);

    // Find callee's FunctionSamples (must already exist from --function)
    SampleContext CalleeCtx(CalleeName);
    auto CalleeIt = ProfileMap.find(CalleeCtx);
    if (CalleeIt == ProfileMap.end()) {
      errs() << "Warning: callee '" << CalleeName
             << "' not found in profile, skipping callsite\n";
      continue;
    }

    // Add callee as an inlined callsite sample in the caller
    LineLocation Loc(LineOffset, Discriminator);
    FunctionSamples &CalleeFS = CallerFS.functionSamplesAt(Loc)[CalleeName.str()];
    CalleeFS.merge(CalleeIt->second);

    // Add a call target at the callsite location
    CallerFS.addBodySamples(LineOffset, Discriminator, 0);
    CallerFS.addCalledTargetSamples(LineOffset, Discriminator, CalleeName, 1);

    outs() << "Added callsite: " << CallerName << " at offset "
           << LineOffset << " calls " << CalleeName << "\n";
  }

  // Write the profile
  auto WriterOrErr = SampleProfileWriter::create(OutputFile, SPF_Ext_Binary);
  if (std::error_code EC = WriterOrErr.getError()) {
    errs() << "Error creating writer: " << EC.message() << "\n";
    return 1;
  }

  auto Writer = std::move(WriterOrErr.get());
  if (std::error_code EC = Writer->write(ProfileMap)) {
    errs() << "Error writing profile: " << EC.message() << "\n";
    return 1;
  }

  outs() << "Profile written to " << OutputFile << "\n";
  return 0;
}

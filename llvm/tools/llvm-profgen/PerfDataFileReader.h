//===-- PerfDataFileReader.h - perf.data binary reader ----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads raw perf.data files, extracts PERF_RECORD_AUXTRACE records
// containing ARM SPE raw data, and feeds them to ArmSPEPktDecoder.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_PROFGEN_PERFDATAFILEREADER_H
#define LLVM_TOOLS_LLVM_PROFGEN_PERFDATAFILEREADER_H

#include "ArmSPEPktDecoder.h"
#include "llvm/ADT/SmallVector.h"
#include "llvm/ADT/StringRef.h"
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace llvm {
namespace sampleprof {

/// perf_event_header (from linux/perf_event.h)
struct PerfEventHeader {
  uint32_t Type;
  uint16_t Misc;
  uint16_t Size;
};

/// PERF_RECORD_AUXTRACE record
struct PerfAuxtraceRecord {
  PerfEventHeader Header;
  uint64_t AuxSize;    // Size of AUX trace data following this struct
  uint64_t Offset;     // Offset within the AUX buffer
  uint64_t Ref;        // Reference number
  uint32_t Idx;        // AUX buffer index (CPU)
  uint32_t Tid;        // Thread ID
  uint32_t Cpu;        // CPU number
  uint32_t Reserved;
};

/// PERF_RECORD types we care about
enum PerfRecordType : uint32_t {
  PERF_RECORD_MMAP = 1,
  PERF_RECORD_MMAP2 = 10,
  PERF_RECORD_AUXTRACE = 71,
  PERF_RECORD_AUXTRACE_INFO = 70,
};

/// MMAP2 event (for binary loading address)
struct PerfMmap2Event {
  PerfEventHeader Header;
  uint32_t Pid, Tid;
  uint64_t Addr;
  uint64_t Len;
  uint64_t Pgoff;
  uint32_t Maj, Min;
  uint64_t Ino;
  uint64_t InoGeneration;
  uint32_t Prot, Flags;
  std::string Filename;
};

/// A chunk of SPE data with its CPU/TID context
struct SPESampleChunk {
  std::vector<uint8_t> Data;
  uint32_t Cpu;
  uint32_t Tid;
  uint64_t Offset;
};

/// Reads a perf.data file and extracts SPE data chunks
class PerfDataFileReader {
public:
  PerfDataFileReader(StringRef Filename) : Filename(Filename) {}

  /// Read and parse the perf.data file
  bool parse();

  /// Get the extracted SPE data chunks
  const std::vector<SPESampleChunk> &getSPEChunks() const { return SPEChunks; }

  /// Get MMAP2 events (binary loading addresses)
  const std::vector<PerfMmap2Event> &getMmap2Events() const { return Mmap2Events; }

  /// Check if this is an ARM SPE perf.data
  bool isARMSPE() const { return AuxtraceType == 4; }

  /// Get the PMU type
  uint32_t getPMUType() const { return PMUType; }

private:
  StringRef Filename;
  std::vector<uint8_t> FileData;
  const uint8_t *Cur = nullptr;
  const uint8_t *End = nullptr;

  std::vector<SPESampleChunk> SPEChunks;
  std::vector<PerfMmap2Event> Mmap2Events;

  uint32_t AuxtraceType = 0;
  uint32_t PMUType = 0;

  /// Parse perf.data file header
  bool parseHeader();

  /// Parse a single event record
  bool parseEvent();

  /// Parse AUXTRACE_INFO record
  bool parseAuxtraceInfo(const PerfEventHeader &Hdr);

  /// Parse AUXTRACE record (contains raw SPE data)
  bool parseAuxtrace(const PerfEventHeader &Hdr);

  /// Parse MMAP2 record
  bool parseMmap2(const PerfEventHeader &Hdr);

  /// Move to the end of a record whose payload began at RecordStart (the offset
  /// just past its header). Fails if the record claims to extend past the data
  /// section, or to end before the fields already consumed.
  bool seekPastRecord(size_t RecordStart, const PerfEventHeader &Hdr);

  size_t remaining() const { return End > Cur ? (size_t)(End - Cur) : 0; }

  // Sizes below come from the file, so the bound is expressed as a comparison
  // against the bytes left rather than `Cur + Size > End`: that form overflows
  // the pointer for a large Size and wraps back below End, letting the read
  // through.

  /// Read raw bytes
  template <typename T>
  bool readRaw(T &Val) {
    if (remaining() < sizeof(T))
      return false;
    memcpy(&Val, Cur, sizeof(T));
    Cur += sizeof(T);
    return true;
  }

  bool readBytes(void *Dst, size_t Size) {
    if (remaining() < Size)
      return false;
    memcpy(Dst, Cur, Size);
    Cur += Size;
    return true;
  }

  bool skipBytes(size_t Size) {
    if (remaining() < Size)
      return false;
    Cur += Size;
    return true;
  }
};

/// Combined SPE data processor: reads perf.data, decodes SPE packets,
/// and collects load latency samples
struct SPESampleInfo {
  /// Mirrors sampleprof::LoadProfileEntry::DS_UNKNOWN; spelled here so this
  /// header does not have to pull in SampleProf.h.
  static constexpr uint8_t DS_UNKNOWN = 0xFF;

  uint64_t PC;          // Instruction address
  uint16_t Latency;     // Total latency in cycles
  uint8_t DataSource;   // Memory level (0=L1, 1=L2, 2=L3, 3=DRAM, 0xFF=unknown)
  bool TlbWalk;         // The access walked the page tables
  uint32_t Cpu;         // CPU number
  uint32_t Tid;         // Thread ID
};

/// Process all SPE chunks and extract load samples with latency
std::vector<SPESampleInfo>
processSPEChunks(const std::vector<SPESampleChunk> &Chunks,
                 bool LoadsOnly = true);

} // namespace sampleprof
} // namespace llvm

#endif // LLVM_TOOLS_LLVM_PROFGEN_PERFDATAFILEREADER_H

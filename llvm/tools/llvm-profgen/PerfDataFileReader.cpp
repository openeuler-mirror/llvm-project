//===-- PerfDataFileReader.cpp - perf.data binary reader --------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Reads raw perf.data files and extracts ARM SPE data.
//
//===----------------------------------------------------------------------===//

#include "PerfDataFileReader.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/Format.h"

using namespace llvm;
using namespace sampleprof;

#define DEBUG_TYPE "perf-data-reader"

// perf.data magic
static const char PerfMagic[] = "PERFILE2";

bool PerfDataFileReader::parseHeader() {
  // Check magic
  if (End - Cur < 8 || memcmp(Cur, PerfMagic, 8) != 0) {
    errs() << "[PerfData] Invalid magic\n";
    return false;
  }
  Cur += 8;

  // perf_file_header layout (after magic):
  //   size (uint64) — total header size
  //   attr_size (uint64) — sizeof(perf_file_attr)
  //   attrs { offset (uint64), size (uint64) }
  //   data { offset (uint64), size (uint64) }
  //   event_types { offset (uint64), size (uint64) }
  uint64_t HeaderSize, AttrSize;
  uint64_t AttrsOff, AttrsSize;
  uint64_t DataOff, DataSize;
  uint64_t EventTypesOff, EventTypesSize;

  if (!readRaw(HeaderSize) || !readRaw(AttrSize) ||
      !readRaw(AttrsOff) || !readRaw(AttrsSize) ||
      !readRaw(DataOff) || !readRaw(DataSize) ||
      !readRaw(EventTypesOff) || !readRaw(EventTypesSize))
    return false;

  LLVM_DEBUG(dbgs() << "[PerfData] Header size=" << HeaderSize
                    << " attr_size=" << AttrSize
                    << " attrs{off=" << AttrsOff << " size=" << AttrsSize << "}"
                    << " data{off=" << DataOff << " size=" << DataSize << "}\n");

  // Move to the data section
  Cur = FileData.data() + DataOff;
  End = FileData.data() + DataOff + DataSize;

  return true;
}

bool PerfDataFileReader::parseAuxtraceInfo(const PerfEventHeader &Hdr) {
  // AUXTRACE_INFO for ARM SPE (type=4)
  // Layout: header + type(uint32) + priv[]
  uint32_t Type;
  if (!readRaw(Type))
    return false;

  AuxtraceType = Type;

  if (Type == 4) { // PERF_AUXTRACE_ARM_SPE
    // Version 1: priv[0] = PMU type, priv[1] = per_cpu_mmaps
    // Version 2: priv[0] = header_version, priv[1] = header_size,
    //            priv[2] = PMU type v2, priv[3] = cpus_num, ...
    uint64_t Version;
    if (!readRaw(Version))
      return false;

    if (Version == 1) {
      // priv[0] = PMU type
      if (!readRaw(PMUType))
        return false;
    } else if (Version == 2) {
      // priv[0] = header_version (already read)
      // priv[1] = header_size
      uint64_t HeaderSize;
      if (!readRaw(HeaderSize))
        return false;
      // priv[2] = PMU type v2
      if (!readRaw(PMUType))
        return false;
      // Skip remaining priv data
      uint64_t Remaining = HeaderSize - 3 * sizeof(uint64_t);
      if (!skipBytes(Remaining))
        return false;
    }

    LLVM_DEBUG(dbgs() << "[PerfData] AUXTRACE_INFO type=" << Type
                      << " PMU type=" << PMUType << "\n");
  }

  // Skip any remaining bytes in this record
  size_t Consumed = Cur - (FileData.data() + 0); // current position
  size_t RecordEnd = Consumed; // approximate
  return true;
}

bool PerfDataFileReader::parseAuxtrace(const PerfEventHeader &Hdr) {
  // AUXTRACE record: header + auxtrace fields + raw data
  // The auxtrace event struct is NOT the same as PerfEventHeader.Size
  // header.Size covers the struct, but the raw data follows after
  PerfAuxtraceRecord Aux;
  Aux.Header = Hdr;

  // Read the auxtrace fields (after the common header)
  if (!readRaw(Aux.AuxSize))
    return false;
  if (!readRaw(Aux.Offset))
    return false;
  if (!readRaw(Aux.Ref))
    return false;
  if (!readRaw(Aux.Idx))
    return false;
  if (!readRaw(Aux.Tid))
    return false;
  if (!readRaw(Aux.Cpu))
    return false;
  if (!readRaw(Aux.Reserved))
    return false;

  LLVM_DEBUG(dbgs() << "[PerfData] AUXTRACE size=0x" << format_hex(Aux.AuxSize, 0, true)
                    << " offset=" << Aux.Offset << " idx=" << Aux.Idx
                    << " tid=" << Aux.Tid << " cpu=" << Aux.Cpu << "\n");

  // Read the raw SPE data
  errs() << "[PerfData] AUXTRACE: aux_size=" << Aux.AuxSize << " data at offset " << (Cur - FileData.data()) << "\n";
  if (Aux.AuxSize > 0 && Cur + Aux.AuxSize <= End) {
    SPESampleChunk Chunk;
    Chunk.Data.resize(Aux.AuxSize);
    memcpy(Chunk.Data.data(), Cur, Aux.AuxSize);
    Chunk.Cpu = Aux.Cpu;
    Chunk.Tid = Aux.Tid;
    Chunk.Offset = Aux.Offset;
    SPEChunks.push_back(std::move(Chunk));
    Cur += Aux.AuxSize;
  } else {
    // Skip the data
    if (!skipBytes(Aux.AuxSize))
      return false;
  }

  return true;
}

bool PerfDataFileReader::parseMmap2(const PerfEventHeader &Hdr) {
  // MMAP2 record
  // We need to capture the binary loading address for symbolization
  size_t StartOffset = Cur - FileData.data();

  uint32_t Pid, Tid;
  uint64_t Addr, Len, Pgoff;
  uint32_t Maj, Min;
  uint64_t Ino, InoGeneration;
  uint32_t Prot, Flags;

  if (!readRaw(Pid) || !readRaw(Tid) || !readRaw(Addr) || !readRaw(Len) ||
      !readRaw(Pgoff) || !readRaw(Maj) || !readRaw(Min) || !readRaw(Ino) ||
      !readRaw(InoGeneration) || !readRaw(Prot) || !readRaw(Flags))
    return false;

  // Filename is a null-terminated string at the end
  // The total record size is Hdr.Size, so filename length = Hdr.Size - (consumed so far)
  size_t Consumed = (Cur - FileData.data()) - StartOffset;
  size_t Remaining = Hdr.Size - sizeof(Hdr) - Consumed;

  if (Remaining > 0 && Cur + Remaining <= End) {
    PerfMmap2Event Evt;
    Evt.Header = Hdr;
    Evt.Pid = Pid;
    Evt.Tid = Tid;
    Evt.Addr = Addr;
    Evt.Len = Len;
    Evt.Pgoff = Pgoff;
    Evt.Maj = Maj;
    Evt.Min = Min;
    Evt.Ino = Ino;
    Evt.InoGeneration = InoGeneration;
    Evt.Prot = Prot;
    Evt.Flags = Flags;
    // Read filename (null-terminated string)
    Evt.Filename = std::string(reinterpret_cast<const char *>(Cur), Remaining);
    // Trim trailing nulls
    size_t NullPos = Evt.Filename.find('\0');
    if (NullPos != std::string::npos)
      Evt.Filename.resize(NullPos);
    Mmap2Events.push_back(Evt);

    // Skip filename
    Cur += Remaining;
  } else {
    Cur = FileData.data() + StartOffset + Hdr.Size - sizeof(Hdr);
  }

  return true;
}

bool PerfDataFileReader::parseEvent() {
  PerfEventHeader Hdr;
  if (!readRaw(Hdr))
    return false;

  if (Hdr.Size < sizeof(Hdr)) {
    errs() << "[PerfData] Invalid event size: " << Hdr.Size << "\n";
    return false;
  }

  size_t RecordStart = Cur - FileData.data();

  errs() << "[PerfData] Event type=" << Hdr.Type << " size=" << Hdr.Size << " at offset=" << (RecordStart) << "\n";
  switch (Hdr.Type) {
  case PERF_RECORD_AUXTRACE_INFO:
    if (!parseAuxtraceInfo(Hdr))
      return false;
    // Skip to end of record
    Cur = FileData.data() + RecordStart + Hdr.Size - sizeof(Hdr);
    break;

  case PERF_RECORD_AUXTRACE: {
    // AUXTRACE has special handling: the raw data follows after the struct
    // and is NOT included in Hdr.Size
    if (!parseAuxtrace(Hdr))
      return false;
    // Don't skip — parseAuxtrace already consumed the raw data
    break;
  }

  case PERF_RECORD_MMAP2:
    if (!parseMmap2(Hdr))
      return false;
    break;

  default:
    // Skip unknown events
    Cur = FileData.data() + RecordStart + Hdr.Size - sizeof(Hdr);
    break;
  }

  return true;
}

bool PerfDataFileReader::parse() {
  // Read the entire file into memory
  auto BufOrErr = MemoryBuffer::getFile(Filename);
  if (std::error_code EC = BufOrErr.getError()) {
    errs() << "[PerfData] Cannot open " << Filename << ": " << EC.message()
           << "\n";
    return false;
  }

  auto Buf = std::move(BufOrErr.get());
  FileData.resize(Buf->getBufferSize());
  memcpy(FileData.data(), Buf->getBufferStart(), FileData.size());

  Cur = FileData.data();
  End = Cur + FileData.size();

  // Parse header
  if (!parseHeader())
    return false;

  LLVM_DEBUG(dbgs() << "[PerfData] Parsing events from offset "
                    << (Cur - FileData.data()) << " to " << FileData.size()
                    << "\n");

  // Parse events
  while (Cur < End) {
    if (!parseEvent()) {
      LLVM_DEBUG(dbgs() << "[PerfData] Failed to parse event at offset "
                        << (Cur - FileData.data()) << "\n");
      break;
    }
  }

  errs() << "[PerfData] Parsed " << SPEChunks.size() << " SPE chunks, "
         << Mmap2Events.size() << " MMAP2 events"
         << (isARMSPE() ? " (ARM SPE)" : " (not ARM SPE)") << "\n";

  return true;
}

namespace llvm { namespace sampleprof {
std::vector<SPESampleInfo>
processSPEChunks(const std::vector<SPESampleChunk> &Chunks, bool LoadsOnly) {
  std::vector<SPESampleInfo> Samples;
  unsigned totalRecords = 0;
  unsigned totalLoads = 0;

  for (const auto &Chunk : Chunks) {
    ArmSPEPktDecoder Decoder(Chunk.Data.data(), Chunk.Data.size());
    if (Chunk.Data.size() > 0)
    while (Decoder.hasMore()) {
      auto Rec = Decoder.decodeNextRecord();
      if (!Rec)
        break;
      totalRecords++;
      if (Rec->IsLoad)
        totalLoads++;
      // Filter: only loads (if LoadsOnly)
      if (LoadsOnly && !Rec->IsLoad)
        continue;
      // Skip records without PC or latency
      if (!Rec->PC || Rec->Latency == 0)
        continue;
      SPESampleInfo Info;
      Info.PC = Rec->PC;
      Info.Latency = (uint16_t)Rec->Latency;
      Info.DataSource = decodeDataSource(Rec->DataSource);
      Info.Cpu = Chunk.Cpu;
      Info.Tid = Chunk.Tid;
      Samples.push_back(Info);
    }
  }

  errs() << "[SPE] Total records: " << totalRecords
         << " loads: " << totalLoads
         << " samples: " << Samples.size() << "\n";

  return Samples;
}
} // namespace sampleprof
} // namespace llvm

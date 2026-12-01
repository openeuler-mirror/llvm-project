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
#include "llvm/ADT/STLExtras.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/Format.h"
#include "llvm/Support/MemoryBuffer.h"
#include "llvm/Support/raw_ostream.h"
#include <cassert>
#include <map>
#include <tuple>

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

  if (!readRaw(HeaderSize) || !readRaw(AttrSize) || !readRaw(AttrsOff) ||
      !readRaw(AttrsSize) || !readRaw(DataOff) || !readRaw(DataSize) ||
      !readRaw(EventTypesOff) || !readRaw(EventTypesSize))
    return false;

  LLVM_DEBUG(dbgs() << "[PerfData] Header size=" << HeaderSize
                    << " attr_size=" << AttrSize << " attrs{off=" << AttrsOff
                    << " size=" << AttrsSize << "}"
                    << " data{off=" << DataOff << " size=" << DataSize
                    << "}\n");

  // A capture killed mid-write leaves a header describing more data than the
  // file holds. Subtracting rather than adding keeps the check from wrapping.
  const uint64_t FileSize = FileData.size();
  if (DataOff > FileSize || DataSize > FileSize - DataOff) {
    errs() << "[PerfData] Data section {off=" << DataOff << " size=" << DataSize
           << "} does not fit in a " << FileSize << " byte file\n";
    return false;
  }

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
      // Skip remaining priv data. header_size counts the three fields already
      // read, so a smaller value would wrap the subtraction.
      if (HeaderSize < 3 * sizeof(uint64_t)) {
        errs() << "[PerfData] AUXTRACE_INFO header_size too small: "
               << HeaderSize << "\n";
        return false;
      }
      uint64_t Remaining = HeaderSize - 3 * sizeof(uint64_t);
      if (!skipBytes(Remaining))
        return false;
    }

    LLVM_DEBUG(dbgs() << "[PerfData] AUXTRACE_INFO type=" << Type
                      << " PMU type=" << PMUType << "\n");
  }

  // parseEvent seeks to the end of the record.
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

  LLVM_DEBUG(dbgs() << "[PerfData] AUXTRACE size=0x"
                    << format_hex(Aux.AuxSize, 0, true)
                    << " offset=" << Aux.Offset << " idx=" << Aux.Idx
                    << " tid=" << Aux.Tid << " cpu=" << Aux.Cpu << "\n");

  // Read the raw SPE data
  errs() << "[PerfData] AUXTRACE: aux_size=" << Aux.AuxSize
         << " data at offset " << (Cur - FileData.data()) << "\n";
  if (Aux.AuxSize > 0 && Aux.AuxSize <= remaining()) {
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

  // The filename fills whatever is left of the record, so its length is what
  // Hdr.Size leaves over after the header and the fixed fields. Hdr.Size comes
  // from the file: a record shorter than the fields just read would wrap this
  // subtraction into a length spanning most of the address space.
  size_t Consumed = (Cur - FileData.data()) - StartOffset;
  size_t FixedSize = sizeof(Hdr) + Consumed;
  if (Hdr.Size < FixedSize) {
    errs() << "[PerfData] MMAP2 record too small: " << Hdr.Size << "\n";
    return false;
  }
  size_t Remaining = Hdr.Size - FixedSize;

  if (Remaining > 0 && Remaining <= remaining()) {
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
    return true;
  }

  return seekPastRecord(StartOffset, Hdr);
}

bool PerfDataFileReader::seekPastRecord(size_t RecordStart,
                                        const PerfEventHeader &Hdr) {
  assert(Hdr.Size >= sizeof(Hdr) && "callers reject undersized records");
  const uint8_t *Target =
      FileData.data() + RecordStart + Hdr.Size - sizeof(Hdr);
  if (Target < Cur || Target > End) {
    errs() << "[PerfData] Record of size " << Hdr.Size
           << " extends past the data section\n";
    return false;
  }
  Cur = Target;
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

  errs() << "[PerfData] Event type=" << Hdr.Type << " size=" << Hdr.Size
         << " at offset=" << (RecordStart) << "\n";
  switch (Hdr.Type) {
  case PERF_RECORD_AUXTRACE_INFO:
    if (!parseAuxtraceInfo(Hdr))
      return false;
    // Skip to end of record
    if (!seekPastRecord(RecordStart, Hdr))
      return false;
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
    if (!seekPastRecord(RecordStart, Hdr))
      return false;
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

/// An AUXTRACE record is a fragment of a per-CPU ring buffer, not a trace in
/// its own right: a sampled record can straddle two of them, and they need not
/// appear in the file in buffer order. Decoding each fragment on its own loses
/// whichever record spans the seam and starts the next fragment's decode
/// partway through a packet. The Offset field says where the fragment sits in
/// its buffer, which is enough to put the pieces back in order and rejoin the
/// ones that are adjacent.
static std::vector<SPESampleChunk>
spliceChunks(const std::vector<SPESampleChunk> &Chunks) {
  std::vector<const SPESampleChunk *> Order;
  Order.reserve(Chunks.size());
  for (const SPESampleChunk &C : Chunks)
    Order.push_back(&C);
  llvm::stable_sort(Order,
                    [](const SPESampleChunk *A, const SPESampleChunk *B) {
                      return std::tie(A->Cpu, A->Tid, A->Offset) <
                             std::tie(B->Cpu, B->Tid, B->Offset);
                    });

  std::vector<SPESampleChunk> Out;
  uint64_t NextOffset = 0;
  for (const SPESampleChunk *C : Order) {
    bool Adjacent = !Out.empty() && Out.back().Cpu == C->Cpu &&
                    Out.back().Tid == C->Tid && C->Offset == NextOffset;
    if (Adjacent)
      Out.back().Data.insert(Out.back().Data.end(), C->Data.begin(),
                             C->Data.end());
    else
      Out.push_back(*C);
    NextOffset = C->Offset + C->Data.size();
  }
  return Out;
}

namespace llvm {
namespace sampleprof {
std::vector<SPESampleInfo>
processSPEChunks(const std::vector<SPESampleChunk> &RawChunks, bool LoadsOnly) {
  std::vector<SPESampleChunk> Chunks = spliceChunks(RawChunks);
  std::vector<SPESampleInfo> Samples;
  unsigned totalRecords = 0;
  unsigned totalLoads = 0;
  unsigned droppedNoLatency = 0;
  unsigned noDataSource = 0;
  unsigned unreadableDataSource = 0;
  std::map<uint16_t, unsigned> sourceCodes;
  std::map<uint16_t, unsigned> codeWithLlcMiss;
  unsigned unknownSource = 0;
  unsigned tlbWalks = 0;
  uint64_t abandonedBytes = 0;

  for (const auto &Chunk : Chunks) {
    ArmSPEPktDecoder Decoder(Chunk.Data.data(), Chunk.Data.size());
    if (Chunk.Data.size() > 0)
      while (Decoder.hasMore()) {
        auto Rec = Decoder.decodeNextRecord();
        if (!Rec) {
          // The decoder gave up partway through. Say how much of the buffer
          // went unread: silence here reads the same as a buffer that simply
          // held fewer samples.
          abandonedBytes += Chunk.Data.size() - Decoder.getOffset();
          break;
        }
        totalRecords++;
        if (Rec->IsLoad)
          totalLoads++;
        // Filter: only loads (if LoadsOnly)
        if (LoadsOnly && !Rec->IsLoad)
          continue;
        if (!Rec->PC)
          continue;
        // A latency of zero is a measurement, not a missing one: it is what an
        // L1 hit looks like. Dropping those leaves only the misses behind, and
        // the average latency of a load that hits L1 nine times in ten then
        // reads as a DRAM access. A record with no total-latency counter at all
        // is the different case -- it says nothing about timing, so it stays
        // out rather than being averaged in as zero.
        if (!Rec->HasLatency) {
          ++droppedNoLatency;
          continue;
        }
        SPESampleInfo Info;
        Info.PC = Rec->PC;
        Info.Latency = (uint16_t)Rec->Latency;
        // Prefer the DATA_SOURCE packet where it names a level we know; it says
        // which level answered, where the events only say which were reached.
        // Its payload is IMPDEF, though, and a core is free to emit the packet
        // carrying a code the common encoding does not define -- the HiSilicon
        // cores this was measured on emit 0x3 for every access. A code we
        // cannot read tells us as little as no packet at all, so it falls back
        // to the architected Events bitmask the same way, rather than standing
        // as an answer of "unknown". Left as unknown, every sample is
        // unattributed, and a consumer weighing how often a load waits on
        // memory sees a distribution that places nothing anywhere.
        //
        // Where the two disagree about having left the last-level cache, the
        // events win. A miss there is architected and it is dispositive -- the
        // line was not in any cache, whatever level an IMPDEF code names -- and
        // reading it off the packet instead is how the most valuable samples in
        // a profile come to be labelled as hits. On the cores measured here the
        // packet is emitted for the LLC-missing access alone, carrying 0x8,
        // which the common encoding spells "L2": every access that reached
        // memory was recorded as one that never left the near caches, and the
        // loads worth fetching for were the ones hidden.
        uint8_t FromPacket = Rec->HasDataSource
                                 ? decodeDataSource(Rec->DataSource)
                                 : (uint8_t)SPESampleInfo::DS_UNKNOWN;
        if ((Rec->Events & EV_LLC_MISS) != 0)
          FromPacket = SPESampleInfo::DS_UNKNOWN;
        Info.DataSource = FromPacket != SPESampleInfo::DS_UNKNOWN
                              ? FromPacket
                              : dataSourceFromEvents(Rec->Events);
        if (Rec->HasDataSource) {
          ++sourceCodes[Rec->DataSource];
          if (Rec->Events & EV_LLC_MISS)
            ++codeWithLlcMiss[Rec->DataSource];
        }
        if (!Rec->HasDataSource)
          ++noDataSource;
        else if (FromPacket == SPESampleInfo::DS_UNKNOWN)
          ++unreadableDataSource;
        if (Info.DataSource == SPESampleInfo::DS_UNKNOWN)
          ++unknownSource;
        // A translation miss is a penalty on top of whatever level answered,
        // and it is what the latency of an otherwise cache-resident load is
        // made of when such a load is delinquent at all. Carried separately
        // from the level for that reason.
        Info.TlbWalk = (Rec->Events & EV_TLB_WALK) != 0;
        if (Info.TlbWalk)
          ++tlbWalks;
        Info.Cpu = Chunk.Cpu;
        Info.Tid = Chunk.Tid;
        Samples.push_back(Info);
      }
  }

  errs() << "[SPE] data source codes seen:";
  for (auto &KV : sourceCodes)
    errs() << " 0x" << Twine::utohexstr(KV.first) << "=" << KV.second << "("
           << codeWithLlcMiss[KV.first] << " with LLC miss)";
  errs() << "\n";
  errs() << "[SPE] Total records: " << totalRecords << " loads: " << totalLoads
         << " samples: " << Samples.size() << " (from " << RawChunks.size()
         << " auxtrace records spliced into " << Chunks.size()
         << " buffers; dropped " << droppedNoLatency
         << " without a latency counter; " << noDataSource
         << " had no data source packet, " << unreadableDataSource
         << " carried a code outside the common encoding, " << unknownSource
         << " ended up at an unknown level, " << tlbWalks
         << " walked the page tables"
         << (abandonedBytes ? "; " + std::to_string(abandonedBytes) +
                                  " bytes left undecoded"
                            : "")
         << ")\n";

  return Samples;
}
} // namespace sampleprof
} // namespace llvm

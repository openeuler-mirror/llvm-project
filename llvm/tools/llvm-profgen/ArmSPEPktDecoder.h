//===-- ArmSPEPktDecoder.h - ARM SPE packet decoder -------------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// This file implements the ARM SPE (Statistical Profiling Extension) packet
// decoder. It parses raw SPE packet bytes from perf.data AUXTRACE records
// and extracts load latency, data source, and instruction address info.
//
// Based on ARM Architecture Reference Manual (ARMv8-A) SPE packet format.
// Rewritten from scratch based on the specification, not copied from kernel.
//
//===----------------------------------------------------------------------===//

#ifndef LLVM_TOOLS_LLVM_PROFGEN_ARMSPEPKTDECODER_H
#define LLVM_TOOLS_LLVM_PROFGEN_ARMSPEPKTDECODER_H

#include "llvm/ADT/SmallVector.h"
#include "llvm/Support/raw_ostream.h"
#include <cstdint>
#include <optional>

namespace llvm {
namespace sampleprof {

/// ARM SPE packet types
enum class ArmSPEPktType {
  PAD,
  END,
  TIMESTAMP,
  EVENTS,
  DATA_SOURCE,
  CONTEXT,
  OP_TYPE,
  ADDRESS,
  COUNTER,
  UNKNOWN
};

/// A single decoded ARM SPE packet
struct ArmSPEPkt {
  ArmSPEPktType Type = ArmSPEPktType::UNKNOWN;
  unsigned Index = 0;      // Sub-type index
  uint64_t Payload = 0;   // Raw payload value

  /// For ADDRESS packets: the address value
  /// For COUNTER packets: the latency value
  /// For OP_TYPE packets: operation type flags
  /// For DATA_SOURCE packets: data source code
  /// For EVENTS packets: event bitmask
  /// For CONTEXT packets: context ID (PID/TID)
  /// For TIMESTAMP packets: timestamp counter

  void print(raw_ostream &OS) const;
};

/// ARM SPE event flags (from EVENTS packet).
/// Bit assignment per the Arm Architecture Reference Manual, Statistical
/// Profiling Extension: the Events packet payload bit N corresponds to event N,
/// starting with "Exception generated" at bit 0.
enum ArmSPEEvent : uint64_t {
  EV_EXCEPTION     = 1ULL << 0,
  EV_RETIRED       = 1ULL << 1,
  EV_L1D_ACCESS    = 1ULL << 2,
  EV_L1D_REFILL    = 1ULL << 3,
  EV_TLB_ACCESS    = 1ULL << 4,
  EV_TLB_WALK      = 1ULL << 5,
  EV_NOT_TAKEN     = 1ULL << 6,
  EV_MISPRED       = 1ULL << 7,
  EV_LLC_ACCESS    = 1ULL << 8,
  EV_LLC_MISS      = 1ULL << 9,
  EV_REMOTE_ACCESS = 1ULL << 10,
  EV_ALIGNMENT     = 1ULL << 11,
};

/// OP_TYPE sub-types
enum ArmSPEOpType : unsigned {
  OP_OTHER       = 0,
  OP_LD_ST_ATOM  = 1,
  OP_BR_ERET     = 2,
};

/// OP_TYPE flags (in payload)
enum ArmSPEOpFlags : uint64_t {
  OP_STORE       = 1ULL << 0,  // bit 0: 1=store, 0=load
  OP_BRANCH      = 1ULL << 0,  // for BR_ERET: taken
};

/// COUNTER index sub-types
enum ArmSPECounterIndex : unsigned {
  CNT_TOTAL_LAT  = 0,  // Total latency
  CNT_ISSUE_LAT  = 1,  // Issue latency
  CNT_TRANS_LAT  = 2,  // Translation latency
};

/// ADDRESS index sub-types
enum ArmSPEAddrIndex : unsigned {
  ADDR_INS         = 0,  // PC (instruction address)
  ADDR_BRANCH      = 1,  // Branch target
  ADDR_DATA_VIRT   = 2,  // Data virtual address
  ADDR_DATA_PHYS   = 3,  // Data physical address
  ADDR_PREV_BRANCH = 4,  // Previous branch target
};

/// A decoded SPE record (one complete sampling operation)
struct ArmSPERecord {
  uint64_t Timestamp = 0;
  uint64_t PC = 0;             // Instruction address (from ADDRESS index 0)
  uint64_t DataVirtAddr = 0;   // Data virtual address (from ADDRESS index 2)
  uint32_t Latency = 0;        // Total latency in cycles (from COUNTER index 0)
  // Zero latency and no latency counter are different: the first is an L1 hit,
  // the second is a record that says nothing about timing.
  bool HasLatency = false;
  uint16_t DataSource = 0;     // Data source code (from DATA_SOURCE)
  // Code 0 means L1, so an absent DATA_SOURCE packet would otherwise read as a
  // record that hit L1.
  bool HasDataSource = false;
  uint32_t Events = 0;         // Event bitmask (from EVENTS)
  uint32_t OpType = 0;         // Operation type (from OP_TYPE)
  uint64_t ContextID = 0;      // PID/TID (from CONTEXT)
  bool IsLoad = false;         // True if this is a load operation
  bool IsStore = false;        // True if this is a store operation
  bool IsValid = false;        // True if record has valid data
};

/// ARM SPE packet decoder
/// Parses raw SPE packet bytes and assembles complete records.
class ArmSPEPktDecoder {
public:
  ArmSPEPktDecoder(const uint8_t *Data, size_t Size)
      : Start(Data), Cur(Data), End(Data + Size) {}

  /// Decode the next complete SPE record.
  /// Returns std::nullopt when no more records are available.
  std::optional<ArmSPERecord> decodeNextRecord();

  /// Check if there are more bytes to parse
  bool hasMore() const { return Cur < End; }

  /// Get current position (for debugging)
  size_t getOffset() const { return Cur - Start; }

private:
  const uint8_t *Start;
  const uint8_t *Cur;
  const uint8_t *End;

  /// Parse a single packet from the byte stream.
  /// Returns the packet and number of bytes consumed, or std::nullopt on error.
  std::optional<std::pair<ArmSPEPkt, size_t>> parsePacket();

  /// Read a payload of given size from the byte stream
  std::optional<uint64_t> readPayload(unsigned Size);
};

/// Decode a data source code to a memory level
/// Returns: 0=L1, 1=L2, 2=L3, 3=DRAM, 4=Remote, 0xFF=Unknown
uint8_t decodeDataSource(uint16_t Source);

/// Derive the memory level from the Events bitmask, for implementations that
/// emit no DATA_SOURCE packet. Same return values as decodeDataSource.
uint8_t dataSourceFromEvents(uint32_t Events);

/// Check if a data source indicates a cache miss
bool isCacheMiss(uint32_t Events);

} // namespace sampleprof
} // namespace llvm

#endif // LLVM_TOOLS_LLVM_PROFGEN_ARMSPEPKTDECODER_H

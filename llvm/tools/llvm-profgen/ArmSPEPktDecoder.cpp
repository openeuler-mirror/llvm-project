//===-- ArmSPEPktDecoder.cpp - ARM SPE packet decoder -----------*- C++ -*-===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// ARM SPE packet decoder implementation.
// Based on ARM Architecture Reference Manual (ARMv8-A) SPE packet format.
// Rewritten from scratch based on the specification.
//
//===----------------------------------------------------------------------===//

#include "ArmSPEPktDecoder.h"
#include "llvm/Support/Endian.h"
#include "llvm/Support/Debug.h"
#include "llvm/Support/raw_ostream.h"
#include "llvm/Support/Format.h"

using namespace llvm;
using namespace sampleprof;

#define DEBUG_TYPE "arm-spe-decoder"

// Header byte masks for packet type identification
// Short format: bits[7:5] determine the class, bits[4:0] are payload size/index
// Extended format: header0 bits[7:5] = 001, then header1 determines sub-type

// Class 0: PAD (0x00), END (0x01)
// Class 1: TIMESTAMP (0x71)
// Class 2: EVENTS (0x42), DATA_SOURCE (0x43), CONTEXT (0x64), OP_TYPE (0x48)
// Class 3: EXTENDED → read header1 for ADDRESS (0xB0) or COUNTER (0x98)

void ArmSPEPkt::print(raw_ostream &OS) const {
  switch (Type) {
  case ArmSPEPktType::PAD:        OS << "PAD"; break;
  case ArmSPEPktType::END:        OS << "END"; break;
  case ArmSPEPktType::TIMESTAMP:  OS << "TIMESTAMP val=" << Payload; break;
  case ArmSPEPktType::EVENTS:     OS << "EVENTS val=0x" << format_hex(Payload, 0, true); break;
  case ArmSPEPktType::DATA_SOURCE:OS << "DATA_SOURCE val=0x" << format_hex(Payload, 0, true); break;
  case ArmSPEPktType::CONTEXT:    OS << "CONTEXT idx=" << Index << " val=" << Payload; break;
  case ArmSPEPktType::OP_TYPE:    OS << "OP_TYPE idx=" << Index << " val=0x" << format_hex(Payload, 0, true); break;
  case ArmSPEPktType::ADDRESS:    OS << "ADDRESS idx=" << Index << " val=0x" << format_hex(Payload, 0, true); break;
  case ArmSPEPktType::COUNTER:    OS << "COUNTER idx=" << Index << " val=" << Payload; break;
  default:                        OS << "UNKNOWN"; break;
  }
}

static unsigned payloadLen(uint8_t HeaderByte) {
  // Payload size is encoded in bits[5:4]
  return 1U << ((HeaderByte >> 4) & 0x3);
}

std::optional<uint64_t> ArmSPEPktDecoder::readPayload(unsigned Size) {
  if (Cur + Size > End)
    return std::nullopt;
  uint64_t Val = 0;
  for (unsigned i = 0; i < Size; i++)
    Val |= ((uint64_t)Cur[i]) << (i * 8);
  Cur += Size;
  return Val;
}

std::optional<std::pair<ArmSPEPkt, size_t>>
ArmSPEPktDecoder::parsePacket() {
  if (Cur >= End)
    return std::nullopt;

  size_t startPos = Cur - Start;
  uint8_t hdr0 = *Cur;
  ArmSPEPkt Pkt;

  // PAD
  if (hdr0 == 0x00) {
    Pkt.Type = ArmSPEPktType::PAD;
    Cur++;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // END
  if (hdr0 == 0x01) {
    Pkt.Type = ArmSPEPktType::END;
    Cur++;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // TIMESTAMP (0x71)
  if (hdr0 == 0x71) {
    Pkt.Type = ArmSPEPktType::TIMESTAMP;
    Cur++;
    auto Payload = readPayload(8);
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // EVENTS (0x42) - mask check: (hdr0 & 0xCF) == 0x42
  if ((hdr0 & 0xCF) == 0x42) {
    Pkt.Type = ArmSPEPktType::EVENTS;
    Pkt.Index = hdr0 & 0x30; // payload size in bits[5:4]
    Cur++;
    auto Payload = readPayload(payloadLen(hdr0));
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // DATA_SOURCE (0x43) - mask check: (hdr0 & 0xCF) == 0x43
  if ((hdr0 & 0xCF) == 0x43) {
    Pkt.Type = ArmSPEPktType::DATA_SOURCE;
    Cur++;
    auto Payload = readPayload(payloadLen(hdr0));
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // CONTEXT (0x64) - mask check: (hdr0 & 0xFC) == 0x64
  if ((hdr0 & 0xFC) == 0x64) {
    Pkt.Type = ArmSPEPktType::CONTEXT;
    Pkt.Index = hdr0 & 0x03; // EL (exception level)
    Cur++;
    auto Payload = readPayload(payloadLen(hdr0));
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // OP_TYPE (0x48) - mask check: (hdr0 & 0xFC) == 0x48
  if ((hdr0 & 0xFC) == 0x48) {
    Pkt.Type = ArmSPEPktType::OP_TYPE;
    Pkt.Index = hdr0 & 0x03; // operation class
    Cur++;
    // OP_TYPE has fixed 1-byte payload
    auto Payload = readPayload(1);
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // ADDRESS (short format): (hdr0 & 0xF8) == 0xB0
  // No 2nd header byte — payload size from hdr0 bits[5:4]
  if ((hdr0 & 0xF8) == 0xB0) {
    Pkt.Type = ArmSPEPktType::ADDRESS;
    Pkt.Index = hdr0 & 0x07;
    Cur++;
    unsigned pLen = payloadLen(hdr0);
    auto Payload = readPayload(pLen);
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    Pkt.Payload &= (1ULL << 56) - 1;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // COUNTER (short format): (hdr0 & 0xF8) == 0x98
  if ((hdr0 & 0xF8) == 0x98) {
    Pkt.Type = ArmSPEPktType::COUNTER;
    Pkt.Index = hdr0 & 0x07;
    Cur++;
    unsigned pLen = payloadLen(hdr0);
    auto Payload = readPayload(pLen);
    if (!Payload) return std::nullopt;
    Pkt.Payload = *Payload;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // EXTENDED format: (hdr0 & 0xF8) == 0x20
  // Read header1 for sub-type (alignment, etc.)
  if ((hdr0 & 0xF8) == 0x20) {
    if (Cur + 1 >= End) return std::nullopt;
    uint8_t hdr1 = Cur[1];

    // ALIGNMENT (hdr1 == 0x00)
    if (hdr1 == 0x00) {
      Pkt.Type = ArmSPEPktType::PAD;
      Cur += 2;
      return std::make_pair(Pkt, Cur - Start - startPos);
    }

    // Unknown extended packet
    LLVM_DEBUG(dbgs() << "[ArmSPE] Unknown extended packet hdr0=0x"
                      << format_hex(hdr0, 0, true) << " hdr1=0x" << format_hex(hdr1, 0, true)
                      << "\n");
    Cur += 2;
    return std::make_pair(Pkt, Cur - Start - startPos);
  }

  // Unknown packet
  LLVM_DEBUG(dbgs() << "[ArmSPE] Unknown packet hdr0=0x" << format_hex(hdr0, 0, true)
                    << " at offset " << (Cur - Start) << "\n");
  Cur++; // skip unknown byte
  return std::make_pair(Pkt, Cur - Start - startPos);
}

std::optional<ArmSPERecord> ArmSPEPktDecoder::decodeNextRecord() {
  ArmSPERecord Rec;

  while (Cur < End) {
    auto PktResult = parsePacket();
    if (!PktResult)
      break;

    ArmSPEPkt &Pkt = PktResult->first;

    switch (Pkt.Type) {
    case ArmSPEPktType::PAD:
      continue;

    case ArmSPEPktType::END:
      // End of record — return what we have
      if (Rec.IsValid)
        return Rec;
      continue;

    case ArmSPEPktType::TIMESTAMP:
      // Timestamp marks the start of a new record
      if (Rec.IsValid) {
        // We already have a record — push back the timestamp packet
        // by rewinding to before this packet
        Cur -= PktResult->second;
        return Rec;
      }
      Rec.Timestamp = Pkt.Payload;
      Rec.IsValid = true;
      break;

    case ArmSPEPktType::EVENTS:
      Rec.Events = (uint32_t)Pkt.Payload;
      Rec.IsValid = true;
      break;

    case ArmSPEPktType::DATA_SOURCE:
      Rec.DataSource = (uint16_t)Pkt.Payload;
      Rec.IsValid = true;
      break;

    case ArmSPEPktType::CONTEXT:
      Rec.ContextID = Pkt.Payload;
      Rec.IsValid = true;
      break;

    case ArmSPEPktType::OP_TYPE:
      Rec.OpType = (uint32_t)Pkt.Payload;
      if (Pkt.Index == OP_LD_ST_ATOM) {
        Rec.IsLoad = !(Pkt.Payload & OP_STORE);
        Rec.IsStore = (Pkt.Payload & OP_STORE);
      }
      Rec.IsValid = true;
      break;

    case ArmSPEPktType::ADDRESS:
      switch (Pkt.Index) {
      case ADDR_INS:
        Rec.PC = Pkt.Payload;
        break;
      case ADDR_DATA_VIRT:
        Rec.DataVirtAddr = Pkt.Payload;
        break;
      case ADDR_DATA_PHYS:
        // Use physical if virtual not available
        if (!Rec.DataVirtAddr)
          Rec.DataVirtAddr = Pkt.Payload;
        break;
      default:
        break;
      }
      Rec.IsValid = true;
      break;

    case ArmSPEPktType::COUNTER:
      if (Pkt.Index == CNT_TOTAL_LAT)
        Rec.Latency = (uint32_t)Pkt.Payload;
      Rec.IsValid = true;
      break;

    default:
      break;
    }
  }

  // Return the last record if we have one
  if (Rec.IsValid)
    return Rec;
  return std::nullopt;
}

namespace llvm { namespace sampleprof {
uint8_t decodeDataSource(uint16_t Source) {
  // Common data source encoding (IMPDEF, but common across ARM cores)
  // Based on ARM SPE common data source definitions
  switch (Source) {
  case 0x0: return 0;  // L1
  case 0x8: return 1;  // L2
  case 0x9: return 1;  // L2 (peer core)
  case 0xA: return 2;  // L3 / local cluster
  case 0xB: return 2;  // L3 / system cache
  case 0xC: return 2;  // L3 / peer cluster
  case 0xD: return 4;  // Remote
  case 0xE: return 3;  // DRAM
  default:
    // Try to infer from events if data source is unknown
    return 0xFF; // Unknown
  }
}

bool isCacheMiss(uint32_t Events) {
  // A cache miss is indicated by LLC_MISS or L1D_REFILL
  return (Events & EV_LLC_MISS) || (Events & EV_L1D_REFILL);
}

}} // namespace llvm::sampleprof

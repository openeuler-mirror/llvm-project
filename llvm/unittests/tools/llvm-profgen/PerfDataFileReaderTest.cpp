//===-- PerfDataFileReaderTest.cpp ----------------------------------------===//
//
// Part of the LLVM Project, under the Apache License v2.0 with LLVM Exceptions.
// See https://llvm.org/LICENSE.txt for license information.
// SPDX-License-Identifier: Apache-2.0 WITH LLVM-exception
//
//===----------------------------------------------------------------------===//
//
// Every offset and length in perf.data comes from the file itself. A capture
// killed mid-write, or a file truncated in transit, yields sizes that do not
// describe the bytes actually present. These tests feed the reader such files
// and require it to stop rather than read outside the buffer.
//
// The sizes below are picked so that the arithmetic the reader performs on them
// wraps: a record shorter than its own fixed fields turns a subtraction into a
// length near SIZE_MAX, and a data section of UINT64_MAX-8 makes off+size wrap
// back below the file size.
//
// Only three of these fail outright on an unguarded reader -- the two
// data-section cases, which accept the file, and the MMAP2 case, which throws
// allocating the wrapped filename length. The rest guard pointer arithmetic
// whose result is never dereferenced in this harness (parseEvent re-derives the
// cursor from the record size afterwards), so they are regression guards and
// need ASan to show the original fault.
//
//===----------------------------------------------------------------------===//

#include "../../../tools/llvm-profgen/PerfDataFileReader.h"
#include "llvm/ADT/SmallString.h"
#include "llvm/Support/FileSystem.h"
#include "llvm/Support/raw_ostream.h"
#include "gtest/gtest.h"
#include <cstring>

using namespace llvm;
using namespace llvm::sampleprof;

namespace {

/// Builds a perf.data image in memory. The header is 72 bytes: the 8-byte magic
/// plus eight u64 fields, of which only the data section {off, size} matters
/// here.
class PerfDataBuilder {
public:
  PerfDataBuilder() {
    Bytes.insert(Bytes.end(), {'P', 'E', 'R', 'F', 'I', 'L', 'E', '2'});
    for (int I = 0; I < 8; ++I)
      appendU64(0);
    setU64(kHeaderSizeField, kHeaderBytes);
  }

  /// Everything appended after this point belongs to the data section.
  void beginData() { DataStart = Bytes.size(); }

  void appendU16(uint16_t V) { append(&V, sizeof(V)); }
  void appendU32(uint32_t V) { append(&V, sizeof(V)); }
  void appendU64(uint64_t V) { append(&V, sizeof(V)); }
  void appendZeros(size_t N) { Bytes.insert(Bytes.end(), N, 0); }

  /// Appends S null-terminated and zero-padded out to Field bytes.
  void appendPaddedString(StringRef S, size_t Field) {
    assert(S.size() < Field);
    append(S.data(), S.size());
    appendZeros(Field - S.size());
  }

  void appendRecordHeader(uint32_t Type, uint16_t Size) {
    appendU32(Type);
    appendU16(0); // misc
    appendU16(Size);
  }

  void corruptMagic() { Bytes[0] = 'X'; }

  /// Describe the data section honestly: beginData() to the current end.
  void finalize() {
    setU64(kDataOffField, DataStart);
    setU64(kDataSizeField, Bytes.size() - DataStart);
  }

  /// Describe a data section that the file does not actually contain.
  void finalizeWith(uint64_t Off, uint64_t Size) {
    setU64(kDataOffField, Off);
    setU64(kDataSizeField, Size);
  }

  ArrayRef<uint8_t> bytes() const { return Bytes; }

private:
  // Byte offsets of the u64 fields that follow the magic.
  static constexpr size_t kHeaderSizeField = 8;
  static constexpr size_t kDataOffField = 8 + 4 * sizeof(uint64_t);
  static constexpr size_t kDataSizeField = 8 + 5 * sizeof(uint64_t);
  static constexpr uint64_t kHeaderBytes = 8 + 8 * sizeof(uint64_t);

  void append(const void *P, size_t N) {
    const uint8_t *B = reinterpret_cast<const uint8_t *>(P);
    Bytes.insert(Bytes.end(), B, B + N);
  }

  void setU64(size_t At, uint64_t V) {
    memcpy(Bytes.data() + At, &V, sizeof(V));
  }

  std::vector<uint8_t> Bytes;
  size_t DataStart = kHeaderBytes;
};

/// Writes the image to a temp file and parses it; the reader takes a path, so
/// the round trip through the filesystem is unavoidable.
class ParsedFile {
public:
  explicit ParsedFile(const PerfDataBuilder &B) {
    int FD;
    if (sys::fs::createTemporaryFile("perfdata", "data", FD, Path))
      return;
    {
      raw_fd_ostream OS(FD, /*shouldClose=*/true);
      OS.write(reinterpret_cast<const char *>(B.bytes().data()),
               B.bytes().size());
    }
    Reader = std::make_unique<PerfDataFileReader>(Path);
    Ok = Reader->parse();
  }

  ~ParsedFile() {
    Reader.reset();
    if (!Path.empty())
      sys::fs::remove(Path);
  }

  bool ok() const { return Ok; }
  const PerfDataFileReader &reader() const { return *Reader; }

private:
  SmallString<128> Path;
  std::unique_ptr<PerfDataFileReader> Reader;
  bool Ok = false;
};

/// The 64 bytes of fixed MMAP2 fields; only Addr and Len are given values, as
/// they are what the assertions below look at.
void appendMmap2Fields(PerfDataBuilder &B, uint64_t Addr, uint64_t Len) {
  B.appendU32(1234); // pid
  B.appendU32(1234); // tid
  B.appendU64(Addr);
  B.appendU64(Len);
  B.appendU64(0); // pgoff
  B.appendU32(0); // maj
  B.appendU32(0); // min
  B.appendU64(0); // ino
  B.appendU64(0); // ino_generation
  B.appendU32(5); // prot
  B.appendU32(2); // flags
}

// A well-formed file, to show the new checks do not reject valid input and that
// the builder agrees with the reader on the layout.
TEST(PerfDataFileReaderTest, WellFormedMmap2) {
  PerfDataBuilder B;
  B.beginData();
  B.appendRecordHeader(PERF_RECORD_MMAP2, 8 + 64 + 8);
  appendMmap2Fields(B, 0x400000, 0x1000);
  B.appendPaddedString("/a/out", 8);
  B.finalize();

  ParsedFile P(B);
  ASSERT_TRUE(P.ok());
  ASSERT_EQ(P.reader().getMmap2Events().size(), 1u);
  EXPECT_EQ(P.reader().getMmap2Events()[0].Addr, 0x400000u);
  EXPECT_EQ(P.reader().getMmap2Events()[0].Filename, "/a/out");
}

TEST(PerfDataFileReaderTest, RejectsBadMagic) {
  PerfDataBuilder B;
  B.beginData();
  B.finalize();
  B.corruptMagic();

  ParsedFile P(B);
  EXPECT_FALSE(P.ok());
}

// The header claims a data section past the end of the file. Believing it puts
// End outside the buffer, after which every bounds check passes.
TEST(PerfDataFileReaderTest, RejectsDataSectionPastEndOfFile) {
  PerfDataBuilder B;
  B.beginData();
  B.appendZeros(32);
  B.finalizeWith(/*Off=*/72, /*Size=*/1 << 20);

  ParsedFile P(B);
  EXPECT_FALSE(P.ok());
}

// Offset and size are individually plausible but their sum wraps, so a check
// spelled `Off + Size > FileSize` would let this through.
TEST(PerfDataFileReaderTest, RejectsDataSectionWhoseExtentOverflows) {
  PerfDataBuilder B;
  B.beginData();
  B.appendZeros(32);
  B.finalizeWith(/*Off=*/72, /*Size=*/UINT64_MAX - 8);

  ParsedFile P(B);
  EXPECT_FALSE(P.ok());
}

// MMAP2 whose declared size is smaller than the fixed fields it must contain.
// The filename length is the record size minus those fields, so this yields a
// length near SIZE_MAX to copy from.
TEST(PerfDataFileReaderTest, RejectsMmap2SmallerThanItsFixedFields) {
  PerfDataBuilder B;
  B.beginData();
  B.appendRecordHeader(PERF_RECORD_MMAP2, 40); // needs at least 72
  appendMmap2Fields(B, 0x400000, 0x1000);
  B.finalize();

  ParsedFile P(B);
  // parse() stops at the bad record rather than failing outright; what matters
  // is that no event was manufactured out of the wrapped length.
  EXPECT_TRUE(P.reader().getMmap2Events().empty());
}

// The record claims to extend well past the data section. Seeking to its end
// was an unchecked pointer addition.
TEST(PerfDataFileReaderTest, RejectsRecordExtendingPastDataSection) {
  PerfDataBuilder B;
  B.beginData();
  B.appendRecordHeader(/*Type=*/99, /*Size=*/60000);
  B.appendZeros(16);
  B.finalize();

  ParsedFile P(B);
  EXPECT_TRUE(P.reader().getSPEChunks().empty());
  EXPECT_TRUE(P.reader().getMmap2Events().empty());
}

// AUXTRACE_INFO v2 declaring a priv header smaller than the three u64 the
// reader has already taken out of it; the skip length wrapped.
TEST(PerfDataFileReaderTest, RejectsAuxtraceInfoWithUndersizedPrivHeader) {
  PerfDataBuilder B;
  B.beginData();
  B.appendRecordHeader(PERF_RECORD_AUXTRACE_INFO, 8 + 4 + 3 * 8);
  B.appendU32(4); // PERF_AUXTRACE_ARM_SPE
  B.appendU64(2); // priv[0]: header_version
  B.appendU64(8); // priv[1]: header_size, below the 24 already read
  B.appendU64(7); // priv[2]: pmu type
  B.finalize();

  ParsedFile P(B);
  EXPECT_TRUE(P.reader().getSPEChunks().empty());
}

// AUXTRACE declaring more raw SPE data than the file holds.
TEST(PerfDataFileReaderTest, RejectsAuxtraceClaimingMoreDataThanPresent) {
  PerfDataBuilder B;
  B.beginData();
  B.appendRecordHeader(PERF_RECORD_AUXTRACE, 48);
  B.appendU64(1ULL << 40); // aux_size
  B.appendU64(0);          // offset
  B.appendU64(0);          // reference
  B.appendU32(0);          // idx
  B.appendU32(0);          // tid
  B.appendU32(0);          // cpu
  B.appendU32(0);          // reserved
  B.appendZeros(64);
  B.finalize();

  ParsedFile P(B);
  EXPECT_TRUE(P.reader().getSPEChunks().empty());
}

// The DATA_SOURCE packet is IMPDEF and the cores this was developed on emit
// none, so the level has to come from the architected Events packet instead.
// The bit numbering relied on below is the one the packet decoder uses: bit 0
// is "exception generated", not "retired".
TEST(ArmSPEDataSourceTest, LevelComesFromOutermostAccessWithoutAMiss) {
  // Hit in L1: the access is reported and no refill follows it.
  EXPECT_EQ(0, dataSourceFromEvents(EV_RETIRED | EV_L1D_ACCESS));

  // Missed L1 and refilled, but the LLC was never consulted, so something
  // between the two served it.
  EXPECT_EQ(1,
            dataSourceFromEvents(EV_RETIRED | EV_L1D_ACCESS | EV_L1D_REFILL));

  // Reached the LLC and hit there.
  EXPECT_EQ(2, dataSourceFromEvents(EV_RETIRED | EV_L1D_ACCESS |
                                    EV_L1D_REFILL | EV_LLC_ACCESS));

  // Missed the LLC too: the line came from memory.
  EXPECT_EQ(3, dataSourceFromEvents(EV_RETIRED | EV_L1D_ACCESS |
                                    EV_L1D_REFILL | EV_LLC_ACCESS |
                                    EV_LLC_MISS));

  // Same, but another socket's memory answered.
  EXPECT_EQ(4, dataSourceFromEvents(EV_RETIRED | EV_L1D_ACCESS |
                                    EV_L1D_REFILL | EV_LLC_ACCESS |
                                    EV_LLC_MISS | EV_REMOTE_ACCESS));

  // A record naming no level at all is not a data access. It must not read as
  // an L1 hit, which is what a zeroed data-source field looks like.
  EXPECT_EQ(0xFF, dataSourceFromEvents(EV_RETIRED));
  EXPECT_EQ(0xFF, dataSourceFromEvents(0));
}

/// Builds a raw SPE packet stream. Payload lengths follow the encoding in the
/// header byte, so the sizes below are not free choices.
class SPEStream {
public:
  void opTypeLoad() {
    Bytes.push_back(0x48 | OP_LD_ST_ATOM);
    Bytes.push_back(0x00); // Bit 0 clear: a load rather than a store.
  }

  /// Short-form Address packet: the index is in the header, payload is 8 bytes.
  void address(unsigned Index, uint64_t Addr) {
    Bytes.push_back(0xB0 | (Index & 0x7));
    appendLE(Addr, 8);
  }

  /// Extended-form Address packet: the index is split across both header bytes.
  void extendedAddress(unsigned Index, uint64_t Addr) {
    Bytes.push_back(0x20 | ((Index >> 3) & 0x3));
    Bytes.push_back(0xB0 | (Index & 0x7));
    appendLE(Addr, 8);
  }

  /// Short-form Counter packet, 2-byte payload.
  void counter(unsigned Index, uint16_t Val) {
    Bytes.push_back(0x98 | (Index & 0x7));
    appendLE(Val, 2);
  }

  void extendedCounter(unsigned Index, uint16_t Val) {
    Bytes.push_back(0x20 | ((Index >> 3) & 0x3));
    Bytes.push_back(0x98 | (Index & 0x7));
    appendLE(Val, 2);
  }

  void events(uint8_t Mask) {
    Bytes.push_back(0x42);
    Bytes.push_back(Mask);
  }

  /// Two-byte Events packet, for the events above bit 7 -- the LLC and remote
  /// ones, which is where the level of a slow load is decided.
  void eventsWide(uint16_t Mask) {
    Bytes.push_back(0x52);
    appendLE(Mask, 2);
  }

  void dataSource(uint8_t Code) {
    Bytes.push_back(0x43);
    Bytes.push_back(Code);
  }

  void timestamp(uint64_t TS) {
    Bytes.push_back(0x71);
    appendLE(TS, 8);
  }

  void end() { Bytes.push_back(0x01); }

  /// An Alignment packet pads to the next multiple of 2^Log2Align counted from
  /// the start of the buffer, so how long it is depends on where it sits. Fill
  /// is what the padding is made of; a real capture leaves whatever the buffer
  /// held.
  void alignment(unsigned Log2Align, uint8_t Fill) {
    size_t Align = (size_t)1 << Log2Align;
    size_t Start = Bytes.size();
    size_t Len = Align - (Start & (Align - 1));
    Bytes.push_back(0x20 | (uint8_t)(Log2Align - 1));
    Bytes.push_back(0x00);
    while (Bytes.size() - Start < Len)
      Bytes.push_back(Fill);
  }

  const std::vector<uint8_t> &bytes() const { return Bytes; }

private:
  void appendLE(uint64_t V, unsigned N) {
    for (unsigned I = 0; I < N; ++I)
      Bytes.push_back((uint8_t)(V >> (I * 8)));
  }

  std::vector<uint8_t> Bytes;
};

// Address and Counter have an extended form, used for the indices that do not
// fit in the three bits of the short one. Passing over such a packet as two
// bytes leaves its payload to be read as headers, so this checks both that the
// packet is understood and that the stream after it still parses.
TEST(ArmSPEPktDecoderTest, DecodesExtendedAddressAndCounter) {
  SPEStream S;
  S.opTypeLoad();
  S.extendedAddress(ADDR_INS, 0x1234);
  S.extendedCounter(CNT_TOTAL_LAT, 100);
  S.events(EV_RETIRED | EV_L1D_ACCESS);
  S.end();

  ArmSPEPktDecoder D(S.bytes().data(), S.bytes().size());
  auto Rec = D.decodeNextRecord();
  ASSERT_TRUE(Rec.has_value());
  EXPECT_TRUE(Rec->IsLoad);
  EXPECT_EQ(Rec->PC, 0x1234u);
  ASSERT_TRUE(Rec->HasLatency);
  EXPECT_EQ(Rec->Latency, 100u);
}

// An Alignment packet runs to the next alignment boundary, so its length is a
// function of its position. Reading it as two bytes leaves the padding to be
// parsed as packets; the fill byte here is a short Address header, whose 8-byte
// payload would swallow the record that follows.
TEST(ArmSPEPktDecoderTest, AlignmentPacketRunsToTheBoundary) {
  SPEStream S;
  S.alignment(/*Log2Align=*/4, /*Fill=*/0xB0);
  S.opTypeLoad();
  S.address(ADDR_INS, 0x4000);
  S.counter(CNT_TOTAL_LAT, 250);
  S.end();

  ArmSPEPktDecoder D(S.bytes().data(), S.bytes().size());
  auto Rec = D.decodeNextRecord();
  ASSERT_TRUE(Rec.has_value());
  EXPECT_EQ(Rec->PC, 0x4000u);
  EXPECT_EQ(Rec->Latency, 250u);
}

// With timestamps enabled a record ends with its Timestamp packet in place of
// an End packet. Reading the timestamp as the opening of the next record
// instead hands every record the previous one's time.
TEST(ArmSPEPktDecoderTest, TimestampEndsTheRecordItBelongsTo) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x1000);
  S.counter(CNT_TOTAL_LAT, 50);
  S.timestamp(0xAAAA);
  S.opTypeLoad();
  S.address(ADDR_INS, 0x2000);
  S.counter(CNT_TOTAL_LAT, 60);
  S.timestamp(0xBBBB);

  ArmSPEPktDecoder D(S.bytes().data(), S.bytes().size());
  auto First = D.decodeNextRecord();
  ASSERT_TRUE(First.has_value());
  EXPECT_EQ(First->PC, 0x1000u);
  EXPECT_EQ(First->Timestamp, 0xAAAAu);

  auto Second = D.decodeNextRecord();
  ASSERT_TRUE(Second.has_value());
  EXPECT_EQ(Second->PC, 0x2000u);
  EXPECT_EQ(Second->Timestamp, 0xBBBBu);
}

// An auxtrace record is a slice of a ring buffer, so a sampled record can span
// two of them, and they need not reach the file in buffer order. Decoded
// separately, the slice on the seam yields nothing and the one after it starts
// mid-packet.
TEST(ArmSPEPktDecoderTest, RecordSpanningTwoAuxtraceRecordsSurvives) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x8000);
  S.counter(CNT_TOTAL_LAT, 300);
  S.events(EV_RETIRED | EV_L1D_ACCESS);
  S.end();

  const std::vector<uint8_t> &B = S.bytes();
  size_t Split = B.size() / 2;

  // Deliberately out of buffer order.
  std::vector<SPESampleChunk> Chunks;
  Chunks.push_back({std::vector<uint8_t>(B.begin() + Split, B.end()),
                    /*Cpu=*/0, /*Tid=*/7, /*Offset=*/Split});
  Chunks.push_back({std::vector<uint8_t>(B.begin(), B.begin() + Split),
                    /*Cpu=*/0, /*Tid=*/7, /*Offset=*/0});

  auto Samples = processSPEChunks(Chunks);
  ASSERT_EQ(Samples.size(), 1u);
  EXPECT_EQ(Samples[0].PC, 0x8000u);
  EXPECT_EQ(Samples[0].Latency, 300u);
  EXPECT_EQ(Samples[0].Tid, 7u);
}

// The DATA_SOURCE payload is IMPDEF. A core that emits the packet with a code
// outside the common encoding says nothing by it, and the level then has to
// come from the architected Events packet, exactly as it does for a core that
// emits no such packet at all. Taking the packet's presence as the answer
// leaves every sample at an unknown level, which reads downstream as a load
// whose level was never measured rather than as one that hit.
TEST(ArmSPEDataSourceTest, UnrecognizedDataSourceCodeFallsBackToEvents) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x8000);
  S.counter(CNT_TOTAL_LAT, 300);
  // 0x3 is in none of the common encoding's buckets.
  S.dataSource(0x3);
  // Missed L1 and the LLC both: this one came from memory.
  S.eventsWide(EV_RETIRED | EV_L1D_ACCESS | EV_L1D_REFILL | EV_LLC_ACCESS |
               EV_LLC_MISS);
  S.end();

  std::vector<SPESampleChunk> Chunks;
  Chunks.push_back({S.bytes(), /*Cpu=*/0, /*Tid=*/7, /*Offset=*/0});

  auto Samples = processSPEChunks(Chunks);
  ASSERT_EQ(Samples.size(), 1u);
  EXPECT_EQ(Samples[0].DataSource, 3);
}

// A code the common encoding does name is still preferred over the events,
// which report which levels were reached rather than which one answered.
TEST(ArmSPEDataSourceTest, RecognizedDataSourceCodeIsPreferredOverEvents) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x8000);
  S.counter(CNT_TOTAL_LAT, 300);
  S.dataSource(0xE); // DRAM
  S.eventsWide(EV_RETIRED | EV_L1D_ACCESS);
  S.end();

  std::vector<SPESampleChunk> Chunks;
  Chunks.push_back({S.bytes(), /*Cpu=*/0, /*Tid=*/7, /*Offset=*/0});

  auto Samples = processSPEChunks(Chunks);
  ASSERT_EQ(Samples.size(), 1u);
  EXPECT_EQ(Samples[0].DataSource, 3);
}

// A miss in the last-level cache is architected, and it settles where the line
// came from no matter what an IMPDEF code claims: it was in no cache at all.
//
// This is not a hypothetical. The HiSilicon cores measured here emit the
// DATA_SOURCE packet for the LLC-missing access alone and carry 0x8 in it,
// which the common encoding spells "L2". Read off the packet, every access
// that went to memory was recorded as one that never left the near caches --
// omnetpp's profile went from an eighteenth of its samples reaching memory to
// none of them -- and a consumer weighing how often a load waits on memory saw
// the loads most worth fetching for as the ones it could safely ignore.
TEST(ArmSPEDataSourceTest, LastLevelMissOutranksTheDataSourcePacket) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x8000);
  S.counter(CNT_TOTAL_LAT, 300);
  // 0x8 is "L2" in the common encoding, and on the cores measured here it is
  // what a load that reached memory carries.
  S.dataSource(0x8);
  S.eventsWide(EV_RETIRED | EV_L1D_ACCESS | EV_L1D_REFILL | EV_LLC_ACCESS |
               EV_LLC_MISS);
  S.end();

  std::vector<SPESampleChunk> Chunks;
  Chunks.push_back({S.bytes(), /*Cpu=*/0, /*Tid=*/7, /*Offset=*/0});

  auto Samples = processSPEChunks(Chunks);
  ASSERT_EQ(Samples.size(), 1u);
  EXPECT_EQ(Samples[0].DataSource, 3);
}

// Remote memory is still told apart from local once the events are what the
// level is read from.
TEST(ArmSPEDataSourceTest, LastLevelMissToRemoteMemoryKeepsItsLevel) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x8000);
  S.counter(CNT_TOTAL_LAT, 300);
  S.dataSource(0x8);
  S.eventsWide(EV_RETIRED | EV_L1D_ACCESS | EV_L1D_REFILL | EV_LLC_ACCESS |
               EV_LLC_MISS | EV_REMOTE_ACCESS);
  S.end();

  std::vector<SPESampleChunk> Chunks;
  Chunks.push_back({S.bytes(), /*Cpu=*/0, /*Tid=*/7, /*Offset=*/0});

  auto Samples = processSPEChunks(Chunks);
  ASSERT_EQ(Samples.size(), 1u);
  EXPECT_EQ(Samples[0].DataSource, 4);
}

// Where the events report no miss past the last level, the packet is still
// what answers: it names the level, where the events only say which were
// reached.
TEST(ArmSPEDataSourceTest, PacketStillAnswersWhenNothingMissedTheLastLevel) {
  SPEStream S;
  S.opTypeLoad();
  S.address(ADDR_INS, 0x8000);
  S.counter(CNT_TOTAL_LAT, 300);
  S.dataSource(0x8); // L2 in the common encoding
  S.eventsWide(EV_RETIRED | EV_L1D_ACCESS | EV_L1D_REFILL | EV_LLC_ACCESS);
  S.end();

  std::vector<SPESampleChunk> Chunks;
  Chunks.push_back({S.bytes(), /*Cpu=*/0, /*Tid=*/7, /*Offset=*/0});

  auto Samples = processSPEChunks(Chunks);
  ASSERT_EQ(Samples.size(), 1u);
  EXPECT_EQ(Samples[0].DataSource, 1);
}

} // namespace

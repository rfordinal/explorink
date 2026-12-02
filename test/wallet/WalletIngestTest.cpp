// The device sealing an asset as it arrives -- T-2095.
//
// What these tests are for: the **offset arithmetic**. The sealer runs one pass
// over a stream it does not control the chunking of, it keeps two offsets (file
// and payload) that differ by the 32-byte header, and the header itself can
// arrive split across three chunks at a 23-byte MTU. That is the part that gets
// a windowed CTR write wrong, and it is pure arithmetic, so it is testable here
// against OpenSSL instead of mbedtls -- the same two-independent-primitives
// standard the rest of test/wallet holds (WalletCryptoHost.h).
//
// What they cannot reach is mbedtls's own calls and the SD card. The hardware
// pass is what covers those (firmware docs/wallet-crypto.md).

#include <gtest/gtest.h>

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>
#include <vector>

#include "WalletAssetIngest.h"
#include "WalletCryptoHost.h"
#include "WalletKeySlot.h"
#include "WalletManifestParser.h"
#include "WalletPayloadVerify.h"
#include "WalletUnsealed.h"
#include "WalletWebGate.h"

namespace {

// CRC-32, the zlib/esp_rom_crc32_le polynomial. Bitwise and slow on purpose:
// this is the test's instrument, and a table copied from the thing under test
// would agree with it for the wrong reason. Pinned to the standard check value
// in Crc32KnownAnswer below.
uint32_t crc32Bitwise(uint32_t crc, const uint8_t* data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
  }
  return ~crc;
}

uint32_t crc32Of(const std::vector<uint8_t>& bytes) { return crc32Bitwise(0, bytes.data(), bytes.size()); }

// The 32-byte key the session would hold. Fixed, so a failure is reproducible.
const uint8_t kKey[wallet::kWalletKeyLen] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa,
                                             0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                                             0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10};

// The callbacks the device binds to mbedtls and the ROM, bound here to OpenSSL
// and to the bitwise CRC above.
bool hostCipher(void* ctx, const uint8_t* iv, uint32_t payloadOffset, uint8_t* data, size_t len) {
  wallet::host::ctrXor(static_cast<const uint8_t*>(ctx), iv, payloadOffset, data, len);
  return true;
}

// A cipher that refuses once it has enciphered `limit` bytes, standing in for
// the session key dying part-way through a transfer -- which is what the device
// binding does now that it re-reads the key per chunk.
struct FlakyCipher {
  size_t done = 0;
  size_t limit = 0;
};

bool flakyCipher(void* ctx, const uint8_t* iv, uint32_t payloadOffset, uint8_t* data, size_t len) {
  auto* c = static_cast<FlakyCipher*>(ctx);
  if (c->done + len > c->limit) return false;
  c->done += len;
  wallet::host::ctrXor(kKey, iv, payloadOffset, data, len);
  return true;
}

// The nonce source. `ctx` null draws a fresh nonce per call from a counter --
// what the hardware RNG gives the device, as far as any test here can tell.
// A non-null ctx points at a fixed seed, so a test that compares two seals of
// the same file byte for byte can ask for the same nonce on both.
uint32_t g_nonceCounter = 0;

void hostRandom(void* ctx, uint8_t* out, size_t len) {
  uint32_t state = ctx != nullptr ? *static_cast<const uint32_t*>(ctx) : ++g_nonceCounter * 0x9E3779B9u;
  for (size_t i = 0; i < len; ++i) {
    state = state * 1103515245u + 12345u;
    out[i] = static_cast<uint8_t>(state >> 16);
  }
}

bool hostSink(void* ctx, const uint8_t* data, size_t len) {
  auto* out = static_cast<std::vector<uint8_t>*>(ctx);
  out->insert(out->end(), data, data + len);
  return true;
}

// A sink that fails once it has taken `limit` bytes, for the short-write path.
struct LimitedSink {
  std::vector<uint8_t> bytes;
  size_t limit = 0;
};

bool limitedSink(void* ctx, const uint8_t* data, size_t len) {
  auto* sink = static_cast<LimitedSink*>(ctx);
  if (sink->bytes.size() + len > sink->limit) return false;
  sink->bytes.insert(sink->bytes.end(), data, data + len);
  return true;
}

void writeLe16(uint8_t* p, uint16_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
}

void writeLe32(uint8_t* p, uint32_t v) {
  p[0] = static_cast<uint8_t>(v & 0xFF);
  p[1] = static_cast<uint8_t>((v >> 8) & 0xFF);
  p[2] = static_cast<uint8_t>((v >> 16) & 0xFF);
  p[3] = static_cast<uint8_t>((v >> 24) & 0xFF);
}

// Deterministic bytes that are not compressible and not all the same, so a
// keystream reuse or an off-by-one offset shows as a diff rather than hiding in
// a run of zeros.
std::vector<uint8_t> fakePayload(size_t len, uint32_t seed = 1) {
  std::vector<uint8_t> out(len);
  uint32_t state = seed * 2654435761u + 1u;
  for (size_t i = 0; i < len; ++i) {
    state = state * 1664525u + 1013904223u;
    out[i] = static_cast<uint8_t>(state >> 24);
  }
  return out;
}

// One asset exactly as a cleartext generator writes it: 32-byte header, flags
// clear, sha256_prefix over the plaintext payload (tools/walletgen.py,
// build_asset_header).
std::vector<uint8_t> buildPlainAsset(const std::vector<uint8_t>& payload, wallet::AssetType type, uint8_t bitDepth,
                                     uint16_t width, uint16_t height, uint32_t version) {
  std::vector<uint8_t> file(wallet::kAssetHeaderBytes, 0);
  std::memcpy(file.data(), wallet::kAssetMagic, sizeof(wallet::kAssetMagic));
  file[4] = static_cast<uint8_t>(type);
  file[5] = bitDepth;
  file[6] = 0;  // tileCol
  file[7] = 0;  // tileRow
  writeLe16(file.data() + 8, width);
  writeLe16(file.data() + 10, height);
  writeLe32(file.data() + 12, static_cast<uint32_t>(payload.size()));
  writeLe32(file.data() + 16, version);
  file[20] = 0;  // flags: a cleartext tree sets none
  file[21] = 0;  // presentation
  wallet::Sha256 sha;
  sha.update(payload.data(), payload.size());
  uint8_t digest[wallet::kSha256Bytes];
  sha.finish(digest);
  std::memcpy(file.data() + 24, digest, wallet::kSha256PrefixBytes);
  file.insert(file.end(), payload.begin(), payload.end());
  return file;
}

// A full-screen X4 tile, which is the common case.
std::vector<uint8_t> buildX4Tile(uint32_t version = 7, uint32_t seed = 1) {
  const std::vector<uint8_t> payload = fakePayload(wallet::kPanelX4.bufferBytes, seed);
  return buildPlainAsset(payload, wallet::AssetType::Fit, wallet::kBitDepth1, wallet::kPanelX4.width,
                         wallet::kPanelX4.height, version);
}

// Runs a whole file through the sealer in fixed-size chunks, the way the BLE
// transfer does. `declaredCrc` is what the sender said; pass crc32Of(file) for
// the honest case.
struct SealRun {
  wallet::IngestStatus status = wallet::IngestStatus::NotActive;
  std::vector<uint8_t> sealed;
  uint32_t plaintextCrc = 0;
  bool began = false;
};

SealRun seal(const std::vector<uint8_t>& file, size_t chunkBytes, uint32_t declaredCrc,
             const wallet::PanelGeometry& panel = wallet::kPanelX4, const uint32_t* nonceSeed = nullptr) {
  SealRun run;
  wallet::AssetIngest ingest;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = hostCipher;
  cb.cipherCtx = const_cast<uint8_t*>(kKey);
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &run.sealed;
  cb.randomCtx = const_cast<uint32_t*>(nonceSeed);
  run.began = ingest.begin(static_cast<uint32_t>(file.size()), declaredCrc, panel, cb);
  if (!run.began) return run;

  for (size_t at = 0; at < file.size(); at += chunkBytes) {
    const size_t take = std::min(chunkBytes, file.size() - at);
    run.status = ingest.feed(file.data() + at, take);
    if (run.status != wallet::IngestStatus::Ok) break;
  }
  run.plaintextCrc = ingest.plaintextCrc();
  return run;
}

// --- the instrument itself -------------------------------------------------

TEST(WalletIngest, Crc32KnownAnswer) {
  // The standard CRC-32 check value. Without this the CRC tests below would
  // prove only that the sealer agrees with the test's own mistake.
  const char* kCheck = "123456789";
  EXPECT_EQ(crc32Bitwise(0, reinterpret_cast<const uint8_t*>(kCheck), 9), 0xCBF43926u);
}

// --- the round trip --------------------------------------------------------

TEST(WalletIngest, SealsAnAssetThatDecryptsBackToThePlaintext) {
  const std::vector<uint8_t> file = buildX4Tile();
  const SealRun run = seal(file, 180, crc32Of(file));

  ASSERT_TRUE(run.began);
  ASSERT_EQ(run.status, wallet::IngestStatus::Complete);
  // The stored header is 16 bytes longer than the sent one: EWA2 carries the
  // device's nonce (T-2114).
  ASSERT_EQ(run.sealed.size(), file.size() + (wallet::kSealedAssetHeaderBytes - wallet::kAssetHeaderBytes));
  EXPECT_EQ(0, std::memcmp(run.sealed.data(), wallet::kAssetMagicSealed, 4));

  // The rest of the sender's header survives -- geometry, version,
  // presentation and the hash prefix. Only the magic and the flags change.
  EXPECT_EQ(run.sealed[20], wallet::kFlagEncrypted | wallet::kFlagNonceIv);
  std::vector<uint8_t> headerWithoutFlags(run.sealed.begin(), run.sealed.begin() + wallet::kAssetHeaderBytes);
  headerWithoutFlags[20] = 0;
  std::memcpy(headerWithoutFlags.data(), wallet::kAssetMagic, 4);
  EXPECT_EQ(0, std::memcmp(headerWithoutFlags.data(), file.data(), wallet::kAssetHeaderBytes));
  for (size_t i = wallet::kAssetNonceOffset + wallet::kAssetNonceLen; i < wallet::kSealedAssetHeaderBytes; ++i) {
    EXPECT_EQ(run.sealed[i], 0) << "reserved byte " << i;
  }

  // And the payload decrypts with the IV the read path would rebuild from the
  // flags it just read -- which is the only thing that proves the IV was right,
  // because a wrong IV produces noise and no error.
  wallet::AssetHeader header;
  ASSERT_TRUE(wallet::parseAssetHeader(run.sealed.data(), run.sealed.size(), header));
  ASSERT_EQ(header.payloadOffset(), wallet::kSealedAssetHeaderBytes);
  uint8_t iv[wallet::kAssetIvLen];
  ASSERT_TRUE(wallet::buildAssetIvForAsset(header, "0123456789abcdef", iv));
  EXPECT_EQ(0, std::memcmp(iv, run.sealed.data() + wallet::kAssetNonceOffset, wallet::kAssetNonceLen));
  std::vector<uint8_t> payload(run.sealed.begin() + header.payloadOffset(), run.sealed.end());
  wallet::host::ctrXor(kKey, iv, 0, payload.data(), payload.size());
  EXPECT_EQ(0, std::memcmp(payload.data(), file.data() + wallet::kAssetHeaderBytes, payload.size()));

  // The reply the phone compares against is the CRC of what it sent, not of
  // what is on the card.
  EXPECT_EQ(run.plaintextCrc, crc32Of(file));
  EXPECT_NE(run.plaintextCrc, crc32Of(run.sealed));
}

TEST(WalletIngest, ChunkSizeDoesNotChangeTheCiphertext) {
  // The CTR counter crosses chunk boundaries and chunks are not 16-byte
  // aligned, so a sealer that restarted the keystream per chunk -- or per
  // scratch slice -- would still produce a plausible file. This is the test
  // that catches it: 15 bytes is a 23-byte MTU, 509 is the largest BLE payload,
  // 4096 is bigger than one scratch slice, and all three must agree.
  //
  // One fixed nonce for all of them: the nonce is fresh per seal on purpose,
  // and this test is about the counter, not the nonce.
  const std::vector<uint8_t> file = buildX4Tile();
  const uint32_t declared = crc32Of(file);
  const uint32_t seed = 77;
  const SealRun reference = seal(file, 180, declared, wallet::kPanelX4, &seed);
  ASSERT_EQ(reference.status, wallet::IngestStatus::Complete);

  for (const size_t chunk : {size_t{1}, size_t{15}, size_t{31}, size_t{32}, size_t{33}, size_t{509}, size_t{4096}}) {
    const SealRun run = seal(file, chunk, declared, wallet::kPanelX4, &seed);
    EXPECT_EQ(run.status, wallet::IngestStatus::Complete) << "chunk " << chunk;
    EXPECT_EQ(run.sealed, reference.sealed) << "chunk " << chunk;
    EXPECT_EQ(run.plaintextCrc, declared) << "chunk " << chunk;
  }
}

TEST(WalletIngest, NothingIsDecidedUntilTheHeaderIsWhole) {
  // At a 23-byte MTU the 32-byte header arrives in three pieces, so nothing can
  // be decided until the third one lands.
  //
  // **Asserted as "still Ok at byte 31, Malformed at byte 32"**, because the
  // obvious version of this test cannot fail: feeding a bad header in 15-byte
  // chunks answers Malformed whether the sealer waits for all 32 bytes or
  // wrongly parses the first 15, since parseAssetHeader() refuses a short
  // buffer too. The byte-by-byte form is the one that distinguishes them.
  std::vector<uint8_t> file = buildX4Tile();
  file[5] = wallet::kBitDepth2;  // a 1bpp tile claiming grey: refused once read

  wallet::AssetIngest ingest;
  std::vector<uint8_t> sink;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = hostCipher;
  cb.cipherCtx = const_cast<uint8_t*>(kKey);
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  ASSERT_TRUE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));

  for (size_t i = 0; i < wallet::kAssetHeaderBytes - 1; ++i) {
    ASSERT_EQ(ingest.feed(file.data() + i, 1), wallet::IngestStatus::Ok) << "byte " << i;
  }
  // Nothing has been written yet either: the header the device owns is not
  // known until its last byte lands.
  EXPECT_TRUE(sink.empty());
  EXPECT_EQ(ingest.feed(file.data() + wallet::kAssetHeaderBytes - 1, 1), wallet::IngestStatus::Malformed);
}

// --- the checks that keep a bad asset off the card -------------------------

TEST(WalletIngest, FlippedPayloadByteFiresTheHashCheck) {
  // The plan's own done-test. The prefix is trusted when the keystream is built
  // and verified when the last byte lands; without this check a corrupted
  // transfer would be sealed under a keystream nobody can reproduce and would
  // be noise on the panel for ever, with every structural check passing.
  std::vector<uint8_t> file = buildX4Tile();
  file[wallet::kAssetHeaderBytes + 1234] ^= 0x40;
  // The sender's CRC is recomputed over the corrupted file, so the CRC agrees
  // and only the hash can catch it -- which is the case worth testing.
  const SealRun run = seal(file, 180, crc32Of(file));
  EXPECT_EQ(run.status, wallet::IngestStatus::HashMismatch);
}

TEST(WalletIngest, CorruptedTransferFiresTheCrcCheck) {
  const std::vector<uint8_t> file = buildX4Tile();
  const SealRun run = seal(file, 180, crc32Of(file) ^ 1u);
  EXPECT_EQ(run.status, wallet::IngestStatus::CrcMismatch);
}

TEST(WalletIngest, AlreadyEncryptedIsRefused) {
  // A sender that encrypted it used a key this board does not have. Sealing it
  // again would bury the payload under two keystreams.
  std::vector<uint8_t> file = buildX4Tile();
  file[20] = wallet::kFlagEncrypted | wallet::kFlagContentIv;
  const SealRun run = seal(file, 180, crc32Of(file));
  EXPECT_EQ(run.status, wallet::IngestStatus::Encrypted);
}

TEST(WalletIngest, BadMagicIsRefused) {
  std::vector<uint8_t> file = buildX4Tile();
  file[3] = '2';
  const SealRun run = seal(file, 180, crc32Of(file));
  EXPECT_EQ(run.status, wallet::IngestStatus::Malformed);
}

TEST(WalletIngest, AnotherPanelsTileIsRefused) {
  // One asset set per wallet, and the X3 is 792x528 at 99 B/row. Refused on the
  // way in rather than stored and refused later by the viewer.
  const std::vector<uint8_t> payload = fakePayload(wallet::kPanelX3.bufferBytes);
  const std::vector<uint8_t> file = buildPlainAsset(payload, wallet::AssetType::Fit, wallet::kBitDepth1,
                                                    wallet::kPanelX3.width, wallet::kPanelX3.height, 7);
  const SealRun run = seal(file, 180, crc32Of(file), wallet::kPanelX4);
  EXPECT_EQ(run.status, wallet::IngestStatus::WrongPanel);
}

TEST(WalletIngest, HeaderLengthMustAgreeWithTheTransfer) {
  // Two independent statements about the same file. Disagreeing means one is
  // corrupt, and the asset would read short or long for ever.
  std::vector<uint8_t> file = buildX4Tile();
  writeLe32(file.data() + 12, wallet::kPanelX4.bufferBytes - 1);
  const SealRun run = seal(file, 180, crc32Of(file));
  EXPECT_EQ(run.status, wallet::IngestStatus::BadLength);
}

TEST(WalletIngest, UnknownAssetTypeIsRefused) {
  // It would be sealed under a key only this board holds and then never drawn.
  const std::vector<uint8_t> payload = fakePayload(wallet::kPanelX4.bufferBytes);
  const std::vector<uint8_t> file = buildPlainAsset(payload, static_cast<wallet::AssetType>(99), wallet::kBitDepth1,
                                                    wallet::kPanelX4.width, wallet::kPanelX4.height, 7);
  const SealRun run = seal(file, 180, crc32Of(file));
  EXPECT_EQ(run.status, wallet::IngestStatus::Malformed);
}

TEST(WalletIngest, TooShortToBeAnAssetIsRefusedAtBegin) {
  // Nothing is opened for write before this answers, so a refusal here leaves
  // the card exactly as it was.
  wallet::AssetIngest ingest;
  std::vector<uint8_t> sink;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = hostCipher;
  cb.cipherCtx = const_cast<uint8_t*>(kKey);
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  EXPECT_FALSE(ingest.begin(wallet::kAssetHeaderBytes, 0, wallet::kPanelX4, cb));
  EXPECT_FALSE(ingest.begin(0, 0, wallet::kPanelX4, cb));
  // And a sealer that was never wired to its primitives must refuse too, rather
  // than call a null pointer on the first chunk.
  cb.cipher = nullptr;
  EXPECT_FALSE(ingest.begin(1024, 0, wallet::kPanelX4, cb));
}

TEST(WalletIngest, OverrunIsRefused) {
  const std::vector<uint8_t> file = buildX4Tile();
  wallet::AssetIngest ingest;
  std::vector<uint8_t> sink;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = hostCipher;
  cb.cipherCtx = const_cast<uint8_t*>(kKey);
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  // The declared length is honest -- a dishonest one is BadLength, which the
  // header gate catches before a byte of payload moves. This is the other case:
  // a sender that keeps sending past what it declared. One extra byte must end
  // the transfer rather than run off the end of the file the receiver sized.
  std::vector<uint8_t> padded = file;
  padded.push_back(0);
  ASSERT_TRUE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));
  size_t at = 0;
  wallet::IngestStatus status = wallet::IngestStatus::Ok;
  while (at < padded.size() && status == wallet::IngestStatus::Ok) {
    const size_t take = std::min<size_t>(180, padded.size() - at);
    status = ingest.feed(padded.data() + at, take);
    at += take;
  }
  EXPECT_EQ(status, wallet::IngestStatus::Overrun);
}

TEST(WalletIngest, ShortWriteEndsTheTransfer) {
  // A full card. The transfer must end rather than silently keep hashing.
  const std::vector<uint8_t> file = buildX4Tile();
  LimitedSink sink;
  sink.limit = 4096;
  wallet::AssetIngest ingest;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = hostCipher;
  cb.cipherCtx = const_cast<uint8_t*>(kKey);
  cb.crc32 = crc32Bitwise;
  cb.write = limitedSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  ASSERT_TRUE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));
  size_t at = 0;
  wallet::IngestStatus status = wallet::IngestStatus::Ok;
  while (at < file.size() && status == wallet::IngestStatus::Ok) {
    const size_t take = std::min<size_t>(180, file.size() - at);
    status = ingest.feed(file.data() + at, take);
    at += take;
  }
  EXPECT_EQ(status, wallet::IngestStatus::WriteFailed);
}

TEST(WalletIngest, FeedWithoutBeginIsRefused) {
  wallet::AssetIngest ingest;
  const uint8_t byte = 0;
  EXPECT_EQ(ingest.feed(&byte, 1), wallet::IngestStatus::NotActive);
}

// --- a page image, whose stride the manifest normally states ---------------

TEST(WalletIngest, PageImageIsCheckedAgainstItsOwnStride) {
  // Ingest has no manifest -- that is T-2096 -- so a page image's stride comes
  // from rawLen / height, whatever padding the generator chose. A page that can
  // hold the panel window is taken; one narrower than the panel is not.
  const uint16_t nativeWidth = 1200;
  const uint16_t nativeHeight = 1600;
  const uint32_t stride = nativeWidth / 8u;
  const std::vector<uint8_t> payload = fakePayload(stride * nativeHeight);
  const std::vector<uint8_t> file =
      buildPlainAsset(payload, wallet::AssetType::PageImage, wallet::kBitDepth1, nativeWidth, nativeHeight, 3);
  const SealRun run = seal(file, 509, crc32Of(file));
  EXPECT_EQ(run.status, wallet::IngestStatus::Complete);

  const uint16_t narrowWidth = 400;
  const uint32_t narrowStride = narrowWidth / 8u;
  const std::vector<uint8_t> narrowPayload = fakePayload(narrowStride * nativeHeight);
  const std::vector<uint8_t> narrow =
      buildPlainAsset(narrowPayload, wallet::AssetType::PageImage, wallet::kBitDepth1, narrowWidth, nativeHeight, 3);
  EXPECT_EQ(seal(narrow, 509, crc32Of(narrow)).status, wallet::IngestStatus::WrongPanel);
}

TEST(WalletIngest, GreyPlanesCarryThreePlanes) {
  // assetType 7 is three concatenated 1bpp planes, so its rawLen is three times
  // a 1bpp page's.
  //
  // **This test is written so that deleting the `3u` factor breaks it**, which
  // the first version was not: with the old "stride is at least the panel's"
  // rule, dividing by one plane merely produced a stride three times too big
  // and the asset was taken either way, so both assertions held with the factor
  // removed. The stride upper bound is what makes the two answers differ now --
  // 3 x the row is wider than the row can possibly be.
  const uint16_t width = 1200;
  const uint16_t height = 1600;
  const uint32_t planeBytes = (width / 8u) * height;
  const std::vector<uint8_t> payload = fakePayload(planeBytes * 3u);
  const std::vector<uint8_t> file =
      buildPlainAsset(payload, wallet::AssetType::GreyPlanes, wallet::kBitDepth2, width, height, 3);
  EXPECT_EQ(seal(file, 509, crc32Of(file)).status, wallet::IngestStatus::Complete);

  // Proof that the factor is load-bearing, stated as the gate rather than a
  // whole transfer: the same header read as one plane is a 450-byte stride for
  // a row that needs 150, which the stride bound refuses.
  wallet::AssetHeader asOnePlane;
  ASSERT_TRUE(wallet::parseAssetHeader(file.data(), wallet::kAssetHeaderBytes, asOnePlane));
  asOnePlane.assetType = wallet::AssetType::PageImageGrey;  // one image, not three planes
  EXPECT_EQ(wallet::checkAssetForIngest(asOnePlane, wallet::kPanelX4, planeBytes * 3u),
            wallet::IngestStatus::Malformed);
}

TEST(WalletIngest, AStrideWiderThanTheRowIsRefused) {
  // The skew case, and the reason the stride has an upper bound at all. 800
  // pixels need 100 bytes a row; this header declares 200 and every other check
  // here passes. Taken, it would be sealed and then refused for ever by the read
  // path, which compares the stride against the manifest.
  const uint16_t width = 800;
  const uint16_t height = 1600;
  const uint32_t rawLen = 200u * height;
  const std::vector<uint8_t> file =
      buildPlainAsset(fakePayload(rawLen), wallet::AssetType::PageImage, wallet::kBitDepth1, width, height, 3);
  EXPECT_EQ(seal(file, 509, crc32Of(file)).status, wallet::IngestStatus::Malformed);

  // And the honest stride for the same page is taken.
  const uint32_t honest = 100u * height;
  const std::vector<uint8_t> ok =
      buildPlainAsset(fakePayload(honest), wallet::AssetType::PageImage, wallet::kBitDepth1, width, height, 3);
  EXPECT_EQ(seal(ok, 509, crc32Of(ok)).status, wallet::IngestStatus::Complete);
}

TEST(WalletIngest, ADegeneratePanelTakesNothing) {
  // A renderer answering zero must not make every page image pass. The tile
  // branch already guarded its own geometry; this is the page branch's.
  const std::vector<uint8_t> file = buildX4Tile();
  wallet::AssetHeader header;
  ASSERT_TRUE(wallet::parseAssetHeader(file.data(), wallet::kAssetHeaderBytes, header));
  header.assetType = wallet::AssetType::PageImage;
  const wallet::PanelGeometry dead = {};
  EXPECT_EQ(wallet::checkAssetForIngest(header, dead, wallet::kPanelX4.bufferBytes), wallet::IngestStatus::WrongPanel);
}

TEST(WalletIngest, ACipherThatFailsMidTransferEndsIt) {
  // The device re-reads the session key on every chunk, so a wallet locked
  // part-way through -- the rider pressing power, CMD:WALLETLOCK -- makes the
  // cipher refuse. That must end the transfer. It cannot be caught any other
  // way: the hash and the CRC are both over the plaintext, so both would still
  // pass on a half-enciphered file.
  const std::vector<uint8_t> file = buildX4Tile();
  FlakyCipher cipher;
  cipher.limit = 10000;
  std::vector<uint8_t> sink;
  wallet::AssetIngest ingest;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = flakyCipher;
  cb.cipherCtx = &cipher;
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  ASSERT_TRUE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));
  size_t at = 0;
  wallet::IngestStatus status = wallet::IngestStatus::Ok;
  while (at < file.size() && status == wallet::IngestStatus::Ok) {
    const size_t take = std::min<size_t>(180, file.size() - at);
    status = ingest.feed(file.data() + at, take);
    at += take;
  }
  EXPECT_EQ(status, wallet::IngestStatus::CipherFailed);
}

TEST(WalletIngest, AWalletLockedMidTransferEndsWithCipherFailed) {
  // T-2104, item 1, with the device's borrow shape: the cipher takes a KeyCopy
  // from a KeySlot per call, as walletCipher() in MapTransferReceiver.cpp does,
  // and the slot is cleared part-way through. The sealer must end with
  // CipherFailed (the receiver turning that into abandon() is read off its code,
  // not run here), and the bytes written before it must decrypt back under the
  // real key.
  //
  // Single-threaded, so the clear lands between borrows and can never tear one:
  // the decrypt-back check guards the sealer's offsets across a failed call, not
  // the race. The race is WalletKeySlot.ACopyIsNeverTornByAConcurrentClear.
  struct SlotCipher {
    wallet::KeySlot<std::mutex>* slot = nullptr;
    size_t chunks = 0;
    size_t clearBefore = 0;
  };
  auto slotCipher = [](void* ctx, const uint8_t* iv, uint32_t payloadOffset, uint8_t* data, size_t len) {
    auto* c = static_cast<SlotCipher*>(ctx);
    if (c->chunks++ == c->clearBefore) c->slot->clear();
    const wallet::KeyCopy key(*c->slot);
    if (!key) return false;
    wallet::host::ctrXor(key.bytes(), iv, payloadOffset, data, len);
    return true;
  };

  const std::vector<uint8_t> file = buildX4Tile();
  wallet::KeySlot<std::mutex> slot;
  slot.set(kKey);
  SlotCipher cipher;
  cipher.slot = &slot;
  cipher.clearBefore = 20;
  std::vector<uint8_t> sink;
  wallet::AssetIngest ingest;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = slotCipher;
  cb.cipherCtx = &cipher;
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  ASSERT_TRUE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));
  size_t at = 0;
  wallet::IngestStatus status = wallet::IngestStatus::Ok;
  while (at < file.size() && status == wallet::IngestStatus::Ok) {
    const size_t take = std::min<size_t>(180, file.size() - at);
    status = ingest.feed(file.data() + at, take);
    at += take;
  }
  EXPECT_EQ(status, wallet::IngestStatus::CipherFailed);
  // It got far enough for the lock to land mid-payload, not at begin.
  EXPECT_EQ(cipher.chunks, cipher.clearBefore + 1);
  ASSERT_GT(sink.size(), wallet::kSealedAssetHeaderBytes);
  ASSERT_LT(sink.size(), file.size());

  // What did reach the sink decrypts back to the sender's bytes under the real
  // key: nothing was enciphered under a wiped one before the refusal.
  uint8_t iv[wallet::kAssetIvLen];
  wallet::AssetHeader header;
  ASSERT_TRUE(wallet::parseAssetHeader(sink.data(), sink.size(), header));
  ASSERT_TRUE(wallet::buildAssetIvForAsset(header, nullptr, iv));
  std::vector<uint8_t> payload(sink.begin() + header.payloadOffset(), sink.end());
  wallet::host::ctrXor(kKey, iv, 0, payload.data(), payload.size());
  EXPECT_TRUE(std::equal(payload.begin(), payload.end(), file.begin() + wallet::kAssetHeaderBytes));
}

TEST(WalletIngest, ADifferentKeyMidTransferEndsWithCipherFailed) {
  // The other half of T-2104 item 1: the key is present at the next borrow but
  // it is not the key the transfer began under -- locked, re-provisioned and
  // unlocked between two chunks. Same shape as walletCipher(): the generation
  // the transfer began under is the cipher's ctx.
  struct GenCipher {
    wallet::KeySlot<std::mutex>* slot = nullptr;
    uint32_t begunUnder = 0;
    size_t chunks = 0;
    size_t swapBefore = 0;
    const uint8_t* otherKey = nullptr;
  };
  auto genCipher = [](void* ctx, const uint8_t* iv, uint32_t payloadOffset, uint8_t* data, size_t len) {
    auto* c = static_cast<GenCipher*>(ctx);
    if (c->chunks++ == c->swapBefore) {
      c->slot->clear();
      c->slot->set(c->otherKey);
    }
    const wallet::KeyCopy key(*c->slot);
    if (!key || key.generation() != c->begunUnder) return false;
    wallet::host::ctrXor(key.bytes(), iv, payloadOffset, data, len);
    return true;
  };

  uint8_t other[wallet::kWalletKeyLen];
  for (size_t i = 0; i < sizeof(other); ++i) other[i] = static_cast<uint8_t>(0xA5 ^ i);
  const std::vector<uint8_t> file = buildX4Tile();
  wallet::KeySlot<std::mutex> slot;
  slot.set(kKey);
  GenCipher cipher;
  cipher.slot = &slot;
  // Read the way the receiver reads it at begin: the number, not a copy.
  cipher.begunUnder = slot.generation();
  cipher.swapBefore = 20;
  cipher.otherKey = other;
  std::vector<uint8_t> sink;
  wallet::AssetIngest ingest;
  wallet::AssetIngest::Callbacks cb;
  cb.cipher = genCipher;
  cb.cipherCtx = &cipher;
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.random = hostRandom;
  cb.writeCtx = &sink;
  ASSERT_TRUE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));
  size_t at = 0;
  wallet::IngestStatus status = wallet::IngestStatus::Ok;
  while (at < file.size() && status == wallet::IngestStatus::Ok) {
    const size_t take = std::min<size_t>(180, file.size() - at);
    status = ingest.feed(file.data() + at, take);
    at += take;
  }
  EXPECT_EQ(status, wallet::IngestStatus::CipherFailed);
  EXPECT_EQ(cipher.chunks, cipher.swapBefore + 1);
}

// --- which files get sealed at all -----------------------------------------

TEST(WalletIngest, OnlyWalletDatFilesAreSealed) {
  // The path is the signal, not a flag on the wire: a sender cannot ask for a
  // document to be stored in the clear, and cannot turn a map tile into one.
  EXPECT_TRUE(wallet::pathIsWalletAsset("/explorink/wallet/ab/abcdef0123456789.dat"));
  EXPECT_TRUE(wallet::pathIsWalletAsset("/explorink/wallet/00/0000000000000000.dat"));

  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/base/13/4482/2789.tib"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/manifest.enc"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/ab/abcdef0123456789.rle"));
  // A directory that merely starts with the same letters is not the wallet.
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/walletish/ab/abcdef0123456789.dat"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet"));
  EXPECT_FALSE(wallet::pathIsWalletAsset(nullptr));

  // **The shape is checked whole, not as a prefix and a suffix** (review,
  // 2026-11-27). A directory component the sender chose is how
  // `wallet/manifest.bak/x.dat` got itself treated as an asset, and the
  // directory creation that follows made `manifest.bak` undeletable.
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/manifest.bak/x.dat"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/ab/cd/abcdef0123456789.dat"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/abcdef0123456789.dat"));
  // The shard is the first two characters of the id, so a name that disagrees
  // with its own directory was never written by this device.
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/zz/abcdef0123456789.dat"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/ab/gbcdef0123456789.dat"));
}

TEST(WalletIngest, TheGateFoldsCaseBecauseTheFilesystemDoes) {
  // SdFat matches directory entries case-insensitively, so an exact-case gate
  // and the filesystem under it disagreed about what one name means. Pushing
  // `…abcdef.DAT` skipped the sealer -- no key needed, wallet locked -- and then
  // replaced the sealed `…abcdef.dat`, which the viewer drew as a genuine
  // document because the encrypted flag was clear. Found in review 2026-11-27.
  EXPECT_TRUE(wallet::pathIsWalletAsset("/explorink/wallet/ab/abcdef0123456789.DAT"));
  EXPECT_TRUE(wallet::pathIsWalletAsset("/explorink/wallet/AB/ABCDEF0123456789.Dat"));
  EXPECT_TRUE(wallet::pathIsWalletAsset("/EXPLORINK/WALLET/ab/abcdef0123456789.dat"));
  // Folding must not widen it past the wallet.
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/WALLETISH/ab/abcdef0123456789.dat"));
  EXPECT_FALSE(wallet::pathIsWalletAsset("/explorink/wallet/ab/abcdef0123456789.datx"));
}

// --- nothing the sender writes moves the keystream -------------------------

TEST(WalletIngest, TheSameFileSealedTwiceGetsTwoKeystreams) {
  // Same plaintext, same header, same key, same version: everything the sender
  // controls is identical, and the ciphertext must still differ. Under the
  // content IV it was identical, which is the property T-2114's attack rode.
  const std::vector<uint8_t> file = buildX4Tile(1);
  const SealRun a = seal(file, 180, crc32Of(file));
  const SealRun b = seal(file, 180, crc32Of(file));
  ASSERT_EQ(a.status, wallet::IngestStatus::Complete);
  ASSERT_EQ(b.status, wallet::IngestStatus::Complete);
  EXPECT_NE(0, std::memcmp(a.sealed.data() + wallet::kAssetNonceOffset, b.sealed.data() + wallet::kAssetNonceOffset,
                           wallet::kAssetNonceLen));
  const std::vector<uint8_t> aBody(a.sealed.begin() + wallet::kSealedAssetHeaderBytes, a.sealed.end());
  const std::vector<uint8_t> bBody(b.sealed.begin() + wallet::kSealedAssetHeaderBytes, b.sealed.end());
  EXPECT_NE(aBody, bBody);
}

TEST(WalletIngest, ASealedAssetPushedBackIsRefused) {
  // EWA2 is what this device writes, never what a sender sends. A sealed asset
  // pushed back would arrive carrying a nonce -- a sender choosing the IV
  // again, by another door.
  const std::vector<uint8_t> plain = buildX4Tile();
  const SealRun sealedOnce = seal(plain, 180, crc32Of(plain));
  ASSERT_EQ(sealedOnce.status, wallet::IngestStatus::Complete);
  const SealRun again = seal(sealedOnce.sealed, 180, crc32Of(sealedOnce.sealed));
  EXPECT_EQ(again.status, wallet::IngestStatus::Malformed);
  EXPECT_TRUE(again.sealed.empty()) << "nothing may reach the card";

  // And a plaintext EWA2 header -- flags clear, so no "already encrypted" to
  // catch it -- is refused before a byte is written too.
  std::vector<uint8_t> forged = plain;
  std::memcpy(forged.data(), wallet::kAssetMagicSealed, 4);
  const SealRun forgedRun = seal(forged, 180, crc32Of(forged));
  EXPECT_EQ(forgedRun.status, wallet::IngestStatus::Malformed);
  EXPECT_TRUE(forgedRun.sealed.empty());
}

TEST(WalletIngest, ASendersIvBitsDoNotReachTheCard) {
  // A sender that sets the content-IV bit on a cleartext asset gets the
  // device's IV anyway, and an EWA1 header claiming a nonce is not one any
  // writer produces.
  {
    std::vector<uint8_t> file = buildX4Tile();
    file[20] = wallet::kFlagContentIv;
    const SealRun run = seal(file, 180, crc32Of(file));
    ASSERT_EQ(run.status, wallet::IngestStatus::Complete);
    EXPECT_EQ(run.sealed[20], wallet::kFlagEncrypted | wallet::kFlagNonceIv);
  }
  {
    std::vector<uint8_t> file = buildX4Tile();
    file[20] = wallet::kFlagNonceIv;
    const SealRun run = seal(file, 180, crc32Of(file));
    EXPECT_EQ(run.status, wallet::IngestStatus::Malformed);
    EXPECT_TRUE(run.sealed.empty());
  }
}

TEST(WalletIngest, NoRandomSourceRefusesToBegin) {
  // The nonce is the fix. A sealer wired without one must not fall back to
  // anything the sender wrote.
  const std::vector<uint8_t> file = buildX4Tile();
  wallet::AssetIngest ingest;
  wallet::AssetIngest::Callbacks cb;
  std::vector<uint8_t> sink;
  cb.cipher = hostCipher;
  cb.cipherCtx = const_cast<uint8_t*>(kKey);
  cb.crc32 = crc32Bitwise;
  cb.write = hostSink;
  cb.writeCtx = &sink;
  EXPECT_FALSE(ingest.begin(static_cast<uint32_t>(file.size()), crc32Of(file), wallet::kPanelX4, cb));
}

}  // namespace

// --- T-2114: the sender must not choose a keystream ------------------------

namespace {

// The attack, run rather than argued. A victim asset is sealed honestly. The
// attacker has read its cleartext header off the card (it is cleartext by
// design), so it knows the prefix and the version. It pushes a KNOWN plaintext
// under a header carrying exactly those two values. Every payload block is
// encrypted and written before the hash check at the end refuses the transfer,
// so the sink -- the `.part`, whose clusters FAT frees without zeroing -- holds
// `known XOR victim keystream`. XOR that against the victim's ciphertext and
// the known plaintext, and out comes the victim document with no key.
//
// Returns the bytes that recovery yields. The test then demands they are NOT
// the victim's plaintext.
std::vector<uint8_t> recoverVictimByForgedPrefix(const std::vector<uint8_t>& victimFile) {
  const SealRun victim = seal(victimFile, 180, crc32Of(victimFile));
  EXPECT_EQ(victim.status, wallet::IngestStatus::Complete);

  // What the attacker reads off the card: the stored header.
  wallet::AssetHeader stored;
  EXPECT_TRUE(wallet::parseAssetHeader(victim.sealed.data(), victim.sealed.size(), stored));
  const size_t victimBody = stored.payloadOffset();

  // The attacker's known plaintext, under a forged plaintext header that
  // carries the victim's prefix and version.
  const std::vector<uint8_t> known = fakePayload(wallet::kPanelX4.bufferBytes, 99);
  std::vector<uint8_t> forged = buildPlainAsset(known, wallet::AssetType::Fit, wallet::kBitDepth1,
                                                wallet::kPanelX4.width, wallet::kPanelX4.height, stored.version);
  std::memcpy(forged.data() + 24, stored.sha256Prefix, wallet::kSha256PrefixBytes);

  const SealRun attack = seal(forged, 180, crc32Of(forged));
  // The transfer is refused at the end -- which is too late.
  EXPECT_EQ(attack.status, wallet::IngestStatus::HashMismatch);

  wallet::AssetHeader attackHeader;
  EXPECT_TRUE(wallet::parseAssetHeader(attack.sealed.data(), attack.sealed.size(), attackHeader));
  const size_t attackBody = attackHeader.payloadOffset();
  const size_t n = known.size();
  EXPECT_GE(attack.sealed.size(), attackBody + n);
  EXPECT_GE(victim.sealed.size(), victimBody + n);

  std::vector<uint8_t> recovered(n);
  for (size_t i = 0; i < n; ++i) {
    recovered[i] = static_cast<uint8_t>(victim.sealed[victimBody + i] ^ attack.sealed[attackBody + i] ^ known[i]);
  }
  return recovered;
}

}  // namespace

TEST(WalletIngest, AForgedPrefixDoesNotReplayTheVictimsKeystream) {
  const std::vector<uint8_t> victimFile = buildX4Tile(7, 42);
  const std::vector<uint8_t> victimPlain(victimFile.begin() + wallet::kAssetHeaderBytes, victimFile.end());
  const std::vector<uint8_t> recovered = recoverVictimByForgedPrefix(victimFile);
  // Before T-2114 this was equal: the whole document came back.
  EXPECT_NE(recovered, victimPlain);
  // Not even a stretch of it: any matching 16-byte block would be one CTR
  // block run under the victim's keystream.
  size_t matchingBlocks = 0;
  for (size_t at = 0; at + 16 <= victimPlain.size(); at += 16) {
    if (std::memcmp(recovered.data() + at, victimPlain.data() + at, 16) == 0) ++matchingBlocks;
  }
  EXPECT_EQ(matchingBlocks, 0u);
}

// --- the device-sealed fixture the laptop tool decrypts --------------------

// One X4 tile sealed by THIS sealer under the fixed test key and a fixed nonce
// seed, committed as test/wallet/fixtures/ewa2/sealed-x4-tile.dat. The parent
// repo's tools/tests/test_walletgen.py carries a byte-identical copy and
// decrypts it with walletgen.py's own reader -- so the two implementations are
// checked against each other's bytes, not each against its own copy of the
// rule. Both sides pin the file's sha256 (kEwa2FixtureSha256 here,
// EWA2_FIXTURE_SHA256 there), so regenerating it with WALLET_WRITE_EWA2_FIXTURE=1
// fails THIS test until the pin moves, and a pin moved here but not there fails
// the Python side: the copy cannot go stale in silence.
TEST(WalletIngest, TheDeviceSealedFixtureIsWhatThisSealerWrites) {
  const std::vector<uint8_t> file = buildX4Tile(3, 2114);
  const uint32_t seed = 2114;
  const SealRun run = seal(file, 180, crc32Of(file), wallet::kPanelX4, &seed);
  ASSERT_EQ(run.status, wallet::IngestStatus::Complete);

  const std::string path = std::string(WALLET_FIXTURES_DIR) + "/ewa2/sealed-x4-tile.dat";
  if (std::getenv("WALLET_WRITE_EWA2_FIXTURE") != nullptr) {
    FILE* out = std::fopen(path.c_str(), "wb");
    ASSERT_NE(out, nullptr);
    std::fwrite(run.sealed.data(), 1, run.sealed.size(), out);
    std::fclose(out);
  }
  FILE* in = std::fopen(path.c_str(), "rb");
  ASSERT_NE(in, nullptr) << path;
  std::vector<uint8_t> committed(run.sealed.size() + 1);
  const size_t got = std::fread(committed.data(), 1, committed.size(), in);
  std::fclose(in);
  committed.resize(got);
  EXPECT_EQ(committed, run.sealed);

  static const char* kEwa2FixtureSha256 = "7b59319470ab3e9fa32c0c140a1a7e2eac1c1a40bbeb6094f5b0986705c71689";
  wallet::Sha256 sha;
  sha.update(committed.data(), committed.size());
  uint8_t digest[wallet::kSha256Bytes];
  sha.finish(digest);
  char hex[wallet::kSha256Bytes * 2 + 1];
  for (size_t i = 0; i < wallet::kSha256Bytes; ++i) std::snprintf(hex + i * 2, 3, "%02x", digest[i]);
  EXPECT_STREQ(hex, kEwa2FixtureSha256)
      << "fixture regenerated: move the pin here AND in the parent's test_walletgen.py";
}

// T-185. The panel field the phone builds from: `INFO panel=` and the
// wrong-panel refusal carry the same text, so one parser on the phone reads
// both. The field order is the contract with tools/walletgen.py's PANELS and
// the app's Panels.kt.
TEST(WalletPanelField, NamesTheThreeKnownPanelsByTheirNumbers) {
  char field[wallet::kPanelFieldBufBytes];
  ASSERT_TRUE(wallet::formatPanelField(wallet::kPanelX4, field, sizeof(field)));
  EXPECT_STREQ(field, "x4,800,480,100,48000");
  ASSERT_TRUE(wallet::formatPanelField(wallet::kPanelX3, field, sizeof(field)));
  EXPECT_STREQ(field, "x3,792,528,99,52272");
  ASSERT_TRUE(wallet::formatPanelField(wallet::kPanelT5S3, field, sizeof(field)));
  EXPECT_STREQ(field, "t5s3,960,540,120,64800");
}

TEST(WalletPanelField, AnUnknownGeometryStillSendsItsNumbers) {
  // The numbers are the answer. A board none of the rows match is `other`, and
  // a phone that builds from the numbers can still serve it.
  const wallet::PanelGeometry odd = {1024, 600, 128, 76800};
  char field[wallet::kPanelFieldBufBytes];
  ASSERT_TRUE(wallet::formatPanelField(odd, field, sizeof(field)));
  EXPECT_STREQ(field, "other,1024,600,128,76800");
  // One number off a known row is not that row.
  wallet::PanelGeometry nearX4 = wallet::kPanelX4;
  nearX4.bufferBytes += 1;
  EXPECT_STREQ(wallet::panelName(nearX4), "other");
}

TEST(WalletPanelField, AZeroFromTheRendererSaysNothing) {
  // Zeros would read as a real panel to a phone that trusts the numbers.
  char field[wallet::kPanelFieldBufBytes] = "stale";
  EXPECT_FALSE(wallet::formatPanelField(wallet::PanelGeometry{}, field, sizeof(field)));
  EXPECT_STREQ(field, "");
  wallet::PanelGeometry noRow = wallet::kPanelT5S3;
  noRow.rowBytes = 0;
  EXPECT_FALSE(wallet::formatPanelField(noRow, field, sizeof(field)));
}

TEST(WalletPanelField, TheWidestFieldFitsAndAShortBufferRefuses) {
  const wallet::PanelGeometry widest = {65535, 65535, 65535, 4294967295u};
  char field[wallet::kPanelFieldBufBytes];
  ASSERT_TRUE(wallet::formatPanelField(widest, field, sizeof(field)));
  EXPECT_STREQ(field, "other,65535,65535,65535,4294967295");
  char tiny[8] = "x";
  EXPECT_FALSE(wallet::formatPanelField(wallet::kPanelT5S3, tiny, sizeof(tiny)));
  EXPECT_STREQ(tiny, "");
}

TEST(WalletPanelField, TheRefusalCarriesThePanelAndKeepsItsOldPrefix) {
  char reason[wallet::kWrongPanelReasonBufBytes];
  EXPECT_STREQ(wallet::wrongPanelReason(wallet::kPanelT5S3, reason, sizeof(reason)),
               "wrong panel t5s3,960,540,120,64800");
  // A renderer that answered zero sends the old bare reason.
  EXPECT_STREQ(wallet::wrongPanelReason(wallet::PanelGeometry{}, reason, sizeof(reason)), "wrong panel");
  // The worst case still fits the sealed status line (SyncChannel.h,
  // kMaxStatusLineLen 63) with "ERR " in front.
  const wallet::PanelGeometry widest = {65535, 65535, 65535, 4294967295u};
  const char* r = wallet::wrongPanelReason(widest, reason, sizeof(reason));
  EXPECT_STREQ(r, "wrong panel other,65535,65535,65535,4294967295");
  EXPECT_LE(std::strlen("ERR ") + std::strlen(r), 63u);
}

TEST(WalletPanelField, OnlyTheWrongPanelRefusalCarriesTheField) {
  // The choice the receiver makes for every refused asset. MapTransferReceiver
  // is not host-built, so this is where routing WrongPanel back to the bare
  // string would turn red.
  char reason[wallet::kWrongPanelReasonBufBytes];
  const wallet::PanelGeometry live = wallet::kPanelT5S3;
  EXPECT_STREQ(wallet::ingestRefusalReason(wallet::IngestStatus::WrongPanel, &live, reason, sizeof(reason)),
               "wrong panel t5s3,960,540,120,64800");
  // No renderer: the pre-T-185 text exactly.
  EXPECT_STREQ(wallet::ingestRefusalReason(wallet::IngestStatus::WrongPanel, nullptr, reason, sizeof(reason)),
               "wrong panel");
  // Every other refusal keeps its fixed string, and never the panel.
  for (const auto status :
       {wallet::IngestStatus::Malformed, wallet::IngestStatus::Encrypted, wallet::IngestStatus::BadLength,
        wallet::IngestStatus::HashMismatch, wallet::IngestStatus::CrcMismatch, wallet::IngestStatus::Overrun,
        wallet::IngestStatus::CipherFailed, wallet::IngestStatus::WriteFailed, wallet::IngestStatus::NotActive}) {
    EXPECT_STREQ(wallet::ingestRefusalReason(status, &live, reason, sizeof(reason)),
                 wallet::ingestStatusReason(status));
  }
}

// --- T-2103: what the card may hold, and what Wi-Fi may write --------------
//
// The defect these stand on, measured 2026-12-01 on an X3: the phone's own EWA1
// asset, copied over Wi-Fi past the sealer, opened under the DEVICE's key and
// drew a page of noise with every check passing. Three rules close it, and each
// has its own tests below: the card holds EWA2 or nothing (AssetSource::Card),
// a page's whole payload is checked before it is drawn (checkPayloadAgainstHeader),
// and Wi-Fi does not write the wallet at all (webPathReachesWallet).

namespace {

// The phone's key: any key that is not the device's.
const uint8_t kPhoneKey[wallet::kWalletKeyLen] = {0xde, 0xad, 0xbe, 0xef, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06,
                                                  0x07, 0x08, 0x09, 0x0a, 0x0b, 0x0c, 0x0d, 0x0e, 0x0f, 0x10, 0x11,
                                                  0x12, 0x13, 0x14, 0x15, 0x16, 0x17, 0x18, 0x19, 0x1a, 0x1b};

// The X3's FIT page image of the measured case: 792x528, 99 B/row, 52,272 B.
wallet::PageImageSpec x3FitPage() {
  wallet::PageImageSpec page;
  page.present = true;
  std::memcpy(page.assetId, "b02fd1071ca5887f", wallet::kAssetIdLen);
  page.nativeWidth = wallet::kPanelX3.width;
  page.nativeHeight = wallet::kPanelX3.height;
  page.rowBytes = wallet::kPanelX3.rowBytes;
  page.rawLen = wallet::kPanelX3.bufferBytes;
  return page;
}

std::vector<uint8_t> buildX3PageImage(uint32_t seed = 3) {
  return buildPlainAsset(fakePayload(wallet::kPanelX3.bufferBytes, seed), wallet::AssetType::PageImage,
                         wallet::kBitDepth1, wallet::kPanelX3.width, wallet::kPanelX3.height, 1);
}

// What the phone writes and what the Wi-Fi path put on the card verbatim: EWA1,
// encrypted under the phone's key with the content IV (android WalletCrypto.kt,
// FLAG_CONTENT_IV).
std::vector<uint8_t> encryptLikeThePhone(std::vector<uint8_t> file, const char* assetId) {
  file[20] = wallet::kFlagEncrypted | wallet::kFlagContentIv;
  wallet::AssetHeader header;
  EXPECT_TRUE(wallet::parseAssetHeader(file.data(), file.size(), header));
  uint8_t iv[wallet::kAssetIvLen];
  EXPECT_TRUE(wallet::buildAssetIvForAsset(header, assetId, iv));
  wallet::host::ctrXor(kPhoneKey, iv, 0, file.data() + header.payloadOffset(), file.size() - header.payloadOffset());
  return file;
}

// HalFile's read and seek, over bytes in memory.
struct SeekableMemFile {
  std::vector<uint8_t> bytes;
  size_t pos = 0;
  bool seekSet(uint32_t at) {
    if (at > bytes.size()) return false;
    pos = at;
    return true;
  }
  int read(void* buf, size_t count) {
    const size_t n = std::min(count, bytes.size() - pos);
    std::memcpy(buf, bytes.data() + pos, n);
    pos += n;
    return static_cast<int>(n);
  }
};

// The device's decrypt, bound to a key the test chooses.
wallet::Error hostDecrypt(void* ctx, const uint8_t iv[wallet::kAssetIvLen], uint32_t offset, uint8_t* data,
                          size_t len) {
  wallet::host::ctrXor(static_cast<const uint8_t*>(ctx), iv, offset, data, len);
  return wallet::Error::None;
}

// A key that goes away after `allowed` chunks: the wallet locking mid-check.
struct LockingKey {
  int allowed = 0;
};

wallet::Error lockingDecrypt(void* ctx, const uint8_t iv[wallet::kAssetIvLen], uint32_t offset, uint8_t* data,
                             size_t len) {
  auto* k = static_cast<LockingKey*>(ctx);
  if (k->allowed-- <= 0) return wallet::Error::Locked;
  wallet::host::ctrXor(kKey, iv, offset, data, len);
  return wallet::Error::None;
}

// The whole check the page readers run on open, against `deviceKey`.
wallet::Error verifyAsTheDeviceWould(const std::vector<uint8_t>& onCard, const uint8_t* deviceKey,
                                     size_t scratchBytes = 4096) {
  wallet::AssetHeader header;
  if (!wallet::parseAssetHeader(onCard.data(), onCard.size(), header)) return wallet::Error::BadAsset;
  const bool encrypted = (header.flags & wallet::kFlagEncrypted) != 0;
  uint8_t iv[wallet::kAssetIvLen] = {0};
  if (encrypted && !wallet::buildAssetIvForAsset(header, "b02fd1071ca5887f", iv)) return wallet::Error::BadAsset;
  SeekableMemFile file{onCard};
  std::vector<uint8_t> scratch(scratchBytes);
  return wallet::checkPayloadAgainstHeader(file, header, encrypted, iv, scratch.data(), scratch.size(), hostDecrypt,
                                           const_cast<uint8_t*>(deviceKey));
}

}  // namespace

TEST(WalletCardRule, ThePhonesEwa1CopiedOverWifiIsRefusedNotDrawn) {
  // The measured case, byte for byte in shape: a page image the phone
  // encrypted, sitting on the card under the name the manifest gives it.
  const wallet::PageImageSpec page = x3FitPage();
  const std::vector<uint8_t> onCard = encryptLikeThePhone(buildX3PageImage(), page.assetId);
  wallet::AssetHeader header;

  // What the reader used to do: the header is well formed, the key is held,
  // so the page opened...
  ASSERT_EQ(wallet::checkPageImage(onCard.data(), onCard.size(), page, wallet::kPanelX3, header, /*haveKey=*/true),
            wallet::AssetCheck::Ok);
  // ...and decrypted under the device's key to something that is not the
  // document. This is the noise on the X3's panel.
  EXPECT_EQ(verifyAsTheDeviceWould(onCard, kKey), wallet::Error::AssetDecrypt);

  // The card rule refuses it before a byte of payload is read, with an error
  // the panel names -- and the same refusal locked or unlocked, because no key
  // this device will ever hold opens it.
  EXPECT_EQ(wallet::checkPageImage(onCard.data(), onCard.size(), page, wallet::kPanelX3, header, true,
                                   wallet::AssetSource::Card),
            wallet::AssetCheck::NotSealed);
  EXPECT_EQ(wallet::checkPageImage(onCard.data(), onCard.size(), page, wallet::kPanelX3, header, false,
                                   wallet::AssetSource::Card),
            wallet::AssetCheck::NotSealed)
      << "a locked rider told 'unlock first' would unlock and still not get the page";
  EXPECT_FALSE(wallet::assetMayRestOnCard(header));
}

TEST(WalletCardRule, AClearEwa1OnTheCardIsRefusedToo) {
  // Nobody encrypted it, so it would draw -- as if it were the rider's document.
  // Every gate a reader uses, with and without a key.
  const std::vector<uint8_t> tile = buildX4Tile();
  const wallet::PageImageSpec page = x3FitPage();
  const std::vector<uint8_t> pageImage = buildX3PageImage();
  wallet::AssetHeader h;
  for (const bool key : {false, true}) {
    EXPECT_EQ(wallet::checkAssetForPanel(tile.data(), tile.size(), wallet::kPanelX4, h, key, wallet::AssetSource::Card),
              wallet::AssetCheck::NotSealed);
    EXPECT_EQ(wallet::checkCodeAsset(tile.data(), tile.size(), wallet::kPanelX4, h, key, wallet::AssetSource::Card),
              wallet::AssetCheck::NotSealed);
    EXPECT_EQ(wallet::checkPageImage(pageImage.data(), pageImage.size(), page, wallet::kPanelX3, h, key,
                                     wallet::AssetSource::Card),
              wallet::AssetCheck::NotSealed);
  }
  // The two grey gates take the same rule: grey is more rows of the same path.
  const std::vector<uint8_t> grey = buildPlainAsset(fakePayload(64), wallet::AssetType::GreyPlanes, wallet::kBitDepth2,
                                                    page.nativeWidth, page.nativeHeight, 1);
  const std::vector<uint8_t> grey2bpp = buildPlainAsset(fakePayload(64), wallet::AssetType::PageImageGrey,
                                                        wallet::kBitDepth2, page.nativeWidth, page.nativeHeight, 1);
  for (const bool key : {false, true}) {
    EXPECT_EQ(
        wallet::checkGreyPlanes(grey.data(), grey.size(), page, wallet::kPanelX3, h, key, wallet::AssetSource::Card),
        wallet::AssetCheck::NotSealed);
    EXPECT_EQ(wallet::checkGreyImage(grey2bpp.data(), grey2bpp.size(), page, wallet::kPanelX3, h, key,
                                     wallet::AssetSource::Card),
              wallet::AssetCheck::NotSealed);
  }
  // The laptop's tree is EWA1 in the clear by design, and the host preview and
  // the format tests read exactly that. The default is the generator's.
  EXPECT_EQ(wallet::checkAssetForPanel(tile.data(), tile.size(), wallet::kPanelX4, h), wallet::AssetCheck::Ok);
  EXPECT_EQ(wallet::checkPageImage(pageImage.data(), pageImage.size(), page, wallet::kPanelX3, h),
            wallet::AssetCheck::Ok);
}

TEST(WalletCardRule, WhatTheSealerWritesIsWhatTheCardRuleAccepts) {
  // The other half: the rule must not refuse what a board legitimately holds.
  // Sealed by the BLE path's own ingest, checked by the readers' own gates.
  const std::vector<uint8_t> tile = buildX4Tile();
  const SealRun run = seal(tile, 180, crc32Of(tile));
  ASSERT_EQ(run.status, wallet::IngestStatus::Complete);
  wallet::AssetHeader h;
  EXPECT_EQ(wallet::checkAssetForPanel(run.sealed.data(), run.sealed.size(), wallet::kPanelX4, h, true,
                                       wallet::AssetSource::Card),
            wallet::AssetCheck::Ok);
  EXPECT_TRUE(wallet::assetMayRestOnCard(h));
  // Locked, it is the key that is missing, not the asset that is wrong.
  EXPECT_EQ(wallet::checkAssetForPanel(run.sealed.data(), run.sealed.size(), wallet::kPanelX4, h, false,
                                       wallet::AssetSource::Card),
            wallet::AssetCheck::Encrypted);

  // A sealed page image, through the page gate and the whole-payload check.
  const wallet::PageImageSpec page = x3FitPage();
  const std::vector<uint8_t> image = buildX3PageImage();
  const SealRun pageRun = seal(image, 244, crc32Of(image), wallet::kPanelX3);
  ASSERT_EQ(pageRun.status, wallet::IngestStatus::Complete);
  EXPECT_EQ(wallet::checkPageImage(pageRun.sealed.data(), pageRun.sealed.size(), page, wallet::kPanelX3, h, true,
                                   wallet::AssetSource::Card),
            wallet::AssetCheck::Ok);
  // Every scratch size the device might settle for, including one that does not
  // divide the payload and the 512-byte floor.
  for (const size_t scratch : {4096u, 512u, 1000u, 52272u, 70000u}) {
    EXPECT_EQ(verifyAsTheDeviceWould(pageRun.sealed, kKey, scratch), wallet::Error::None) << scratch;
  }
}

TEST(WalletCardRule, AnEwa2TheDeviceCannotOpenSaysSoInsteadOfDrawing) {
  const std::vector<uint8_t> image = buildX3PageImage();
  const SealRun run = seal(image, 244, crc32Of(image), wallet::kPanelX3);
  ASSERT_EQ(run.status, wallet::IngestStatus::Complete);

  // Another device's key: a card moved between boards, or an EWA2 written onto
  // the card off the device. Passes every header gate; fails here.
  EXPECT_EQ(verifyAsTheDeviceWould(run.sealed, kPhoneKey), wallet::Error::AssetDecrypt);

  // One flipped payload byte anywhere -- first chunk, last byte.
  for (const size_t at : {size_t{wallet::kSealedAssetHeaderBytes}, run.sealed.size() - 1}) {
    std::vector<uint8_t> damaged = run.sealed;
    damaged[at] ^= 0x01;
    EXPECT_EQ(verifyAsTheDeviceWould(damaged, kKey), wallet::Error::AssetDecrypt) << at;
  }

  // Cut short: the file ends before rawLen.
  std::vector<uint8_t> cut(run.sealed.begin(), run.sealed.end() - 1);
  EXPECT_EQ(verifyAsTheDeviceWould(cut, kKey), wallet::Error::ShortRead);

  // The wallet locking part-way: Locked, never a verdict about the file.
  wallet::AssetHeader header;
  ASSERT_TRUE(wallet::parseAssetHeader(run.sealed.data(), run.sealed.size(), header));
  uint8_t iv[wallet::kAssetIvLen];
  ASSERT_TRUE(wallet::buildAssetIvForAsset(header, "b02fd1071ca5887f", iv));
  SeekableMemFile file{run.sealed};
  std::vector<uint8_t> scratch(4096, 0);
  LockingKey key{3};
  EXPECT_EQ(
      wallet::checkPayloadAgainstHeader(file, header, true, iv, scratch.data(), scratch.size(), lockingDecrypt, &key),
      wallet::Error::Locked);
  // And the scratch, which held the document in the clear, is wiped either way.
  EXPECT_TRUE(std::all_of(scratch.begin(), scratch.end(), [](uint8_t b) { return b == 0; }));

  // No scratch at all is the device's out-of-memory answer, not a verdict.
  EXPECT_EQ(
      wallet::checkPayloadAgainstHeader(file, header, true, iv, nullptr, 0, hostDecrypt, const_cast<uint8_t*>(kKey)),
      wallet::Error::NoMemory);
}

TEST(WalletWebGate, NoWalletPathIsWritableOverWifi) {
  // Every name the sealed install writes, the directory, and its ancestors.
  for (const char* path :
       {"/explorink/wallet", "/explorink/wallet/", "/explorink/wallet/index.enc", "/explorink/wallet/index.bak",
        "/explorink/wallet/l/0000000000000001.enc", "/explorink/wallet/m/0000000000000001.enc",
        "/explorink/wallet/b0/b02fd1071ca5887f.dat", "/explorink/wallet/b0", "/explorink", "/explorink/", "/", "",
        "explorink/wallet/index.enc"}) {
    EXPECT_TRUE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
}

TEST(WalletWebGate, EverySpellingFatResolvesToTheWalletIsRefused) {
  // The spellings the BLE receiver learned one review at a time
  // (MapTransferPath.h): case, FAT's trimming, dot components, and the 8.3
  // alias `explorink` answers to because it is nine characters long.
  for (const char* path : {
           "/EXPLORINK/WALLET/INDEX.ENC",
           "/ExplorInk/Wallet/b0/B02FD1071CA5887F.DAT",
           "/ explorink/wallet/index.enc",
           "/explorink/ wallet/index.enc",
           "/explorink./wallet/index.enc",
           "/explorink/wallet. /index.enc",
           "/explorink/wallet /index.enc",
           "/EXPLOR~1/wallet/index.enc",
           "/EXPLOR~2/WALLET/INDEX.BAK",
           "/EX1234~1/wallet",
           "/explorink/WALLET~1/index.enc",
           "/EXPLOR~1",
           "/explorink/./wallet/index.enc",
           "/x/../explorink/wallet/index.enc",
           "/explorink/wallet/../wallet/index.enc",
           "/a/.../b",
           "/a/ /b",
           "//explorink//wallet//index.enc",
       }) {
    EXPECT_TRUE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
}

TEST(WalletWebGate, EverythingElseStaysWritable) {
  // The rule is meant to be wider than the wallet, never wider than that: maps,
  // routes, books and the rest of /explorink are what Wi-Fi is for.
  for (const char* path :
       {"/explorink/tiles/12/2264/1416.tib", "/explorink/routes/ride.gpx", "/explorink/walletx", "/explorink/wallets/a",
        "/explorink/my wallet/a", "/books/a.epub", "/explorinkx/wallet/a", "/notes.txt", "/explorink/tiles/~tmp"}) {
    EXPECT_FALSE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
}

namespace {
void countYields(void* ctx) { ++*static_cast<int*>(ctx); }
}  // namespace

TEST(WalletCardRule, TheCheckHandsTheCpuBackBetweenChunks) {
  // A 1:1 grey page runs for seconds; without a call between chunks the loop
  // task starves the idle task the 5 s watchdog watches (review, 2026-12-02).
  const std::vector<uint8_t> image = buildX3PageImage();
  const SealRun run = seal(image, 244, crc32Of(image), wallet::kPanelX3);
  ASSERT_EQ(run.status, wallet::IngestStatus::Complete);
  wallet::AssetHeader header;
  ASSERT_TRUE(wallet::parseAssetHeader(run.sealed.data(), run.sealed.size(), header));
  uint8_t iv[wallet::kAssetIvLen];
  ASSERT_TRUE(wallet::buildAssetIvForAsset(header, "b02fd1071ca5887f", iv));
  SeekableMemFile file{run.sealed};
  std::vector<uint8_t> scratch(4096);
  int yields = 0;
  EXPECT_EQ(wallet::checkPayloadAgainstHeader(file, header, true, iv, scratch.data(), scratch.size(), hostDecrypt,
                                              const_cast<uint8_t*>(kKey), countYields, &yields),
            wallet::Error::None);
  EXPECT_EQ(yields, static_cast<int>((header.rawLen + 4095) / 4096));
}

TEST(WalletWebGate, OnlyTheAliasesOfTheCardRootCountAsIt) {
  // `explorink` is nine characters, so FAT gives it a short alias: EXPLOR~1,
  // EXPLO~10 after collisions, or Windows' hash form EX1A2B~1. Those are the
  // card root. Any other name with a `~` is somebody's file -- a card written on
  // Windows has plenty -- and stays writable.
  for (const char* path : {"/EXPLOR~1/wallet/index.enc", "/explo~12/wallet", "/EX1A2B~1/wallet/index.bak",
                           "/ex9f~3/WALLET", "/EXPLOR~1", "/explorink/WALLE~1/x"}) {
    EXPECT_TRUE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
  for (const char* path : {"/Book~1.epub", "/My~Docs/x~y.epub", "/notes~1.txt", "/EXPLOR~1.TXT", "/EXPLORE~X/wallet",
                           "/MAPS~1/wallet/index.enc", "/EXPLOR~/wallet", "/~1/wallet", "/explorink/tiles~1/a"}) {
    EXPECT_FALSE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
}

TEST(WalletWebGate, TheLegacyRootIsTheCardRootAfterTheNextBoot) {
  // CardRootMigration renames /trailink to /explorink when the latter is absent,
  // so a wallet planted under the old name is a wallet after a reboot.
  for (const char* path : {"/trailink/wallet/index.enc", "/TRAILINK/Wallet/b0/0123456789abcdef.dat", "/trailink"}) {
    EXPECT_TRUE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
  EXPECT_FALSE(wallet::webPathReachesWallet("/trailink/tiles/a.tib"));
}

TEST(WalletWebGate, AnEmbeddedNulIsRefused) {
  // The gate reads length() bytes and Storage reads to the first NUL, so the two
  // would answer about different strings.
  const char path[] = "/explorink/wallet\0x";
  EXPECT_TRUE(wallet::webPathReachesWallet(path, sizeof(path) - 1));
  const char benign[] = "/books/a\0b";
  EXPECT_TRUE(wallet::webPathReachesWallet(benign, sizeof(benign) - 1));
}

TEST(WalletWebGate, CreatingAMissingCardRootIsAllowed) {
  // mkdir / MKCOL of /explorink on a fresh card harms nothing. Moving, renaming
  // or deleting it would take the wallet along, so only creation is let through,
  // and never for the wallet itself or the card root `/`.
  using wallet::WebAncestor;
  EXPECT_FALSE(wallet::webPathReachesWallet("/explorink", WebAncestor::MayCreate));
  EXPECT_FALSE(wallet::webPathReachesWallet("/EXPLOR~1", WebAncestor::MayCreate));
  EXPECT_TRUE(wallet::webPathReachesWallet("/explorink", WebAncestor::Refuse));
  EXPECT_TRUE(wallet::webPathReachesWallet("/explorink/wallet", WebAncestor::MayCreate));
  EXPECT_TRUE(wallet::webPathReachesWallet("/explorink/wallet/l", WebAncestor::MayCreate));
  EXPECT_TRUE(wallet::webPathReachesWallet("/", WebAncestor::MayCreate));
  // Not the legacy root: a second root next to an unmigrated /trailink makes the
  // boot migration refuse, and the wallet under it is stranded.
  EXPECT_TRUE(wallet::webPathReachesWallet("/trailink", WebAncestor::MayCreate));
  EXPECT_TRUE(wallet::webPathReachesWallet("/TRAILINK", WebAncestor::MayCreate));
  // Nor through a child: mkdir creates missing parents, so /trailink/x makes
  // /trailink (review round 4). Writing a file there creates no parent.
  EXPECT_TRUE(wallet::webPathReachesWallet("/trailink/x", WebAncestor::MayCreate));
  EXPECT_TRUE(wallet::webPathReachesWallet("/trailink/x/y", WebAncestor::MayCreate));
  EXPECT_FALSE(wallet::webPathReachesWallet("/trailink/x.gpx", WebAncestor::Refuse));
  // A child of /explorink may be created, since making /explorink is harmless.
  EXPECT_FALSE(wallet::webPathReachesWallet("/explorink/routes", WebAncestor::MayCreate));
}

TEST(WalletWebGate, SdFatsOwnCollisionAliasIsTheCardRootToo) {
  // FatFile::makeUniqueSfn() (SdFat 2.3.1): three letters, `~`, four HEX digits
  // from millis(). The device makes it when it creates /explorink on a card whose
  // root already holds an EXPLOR~1 ("Explorations"). Review round 2 found the
  // gate accepting only decimal after the `~` (2026-12-02).
  for (const char* path : {"/EXP~1A2B/wallet/index.enc", "/exp~00ff/wallet", "/EXP~FFFF", "/EXP~1234/WALLET/l/x"}) {
    EXPECT_TRUE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
  // Linux vfat with `nonumtail`: the first eight letters, no `~` at all.
  EXPECT_TRUE(wallet::webPathReachesWallet("/EXPLORIN/wallet/index.enc"));
  EXPECT_TRUE(wallet::webPathReachesWallet("/explorin"));
  // And still not every `~`: a hash-form head must be hex, a tail must be hex.
  for (const char* path : {"/EXTRA~1/wallet", "/EXP~1G2B/wallet", "/EXPLORI/wallet", "/EXP~1A2B.TXT"}) {
    EXPECT_FALSE(wallet::webPathReachesWallet(path)) << "'" << path << "'";
  }
}

// --- T-2124 (a): the device says what it holds unsealed --------------------
//
// The phone resends an asset only when this board's ledger lacks it, and
// nothing ever took an asset back out of that ledger. So a card that holds a
// file the device will not draw stayed refused for ever, with the phone saying
// "Sent." (X3, 2026-12-02). The root's `OK` now carries a filter of what the
// phone has to send again (WalletUnsealed.h).

namespace {

std::string tailOf(const wallet::UnsealedFilter& f) {
  char out[64];
  wallet::formatUnsealedTail(f, out, sizeof(out));
  return out;
}

}  // namespace

TEST(WalletUnsealed, EveryFileTheCardRuleRefusesIsAskedForAgain) {
  // The measured case: the phone's own encrypted EWA1, copied over Wi-Fi.
  const wallet::PageImageSpec page = x3FitPage();
  const std::vector<uint8_t> phones = encryptLikeThePhone(buildX3PageImage(), page.assetId);
  EXPECT_TRUE(wallet::cardAssetNeedsResend(phones.data(), phones.size()));
  // A clear EWA1: a card in a reader, or walletgen's tree copied over.
  const std::vector<uint8_t> clear = buildX4Tile();
  EXPECT_TRUE(wallet::cardAssetNeedsResend(clear.data(), clear.size()));
  // Not an asset at all: overwritten, or cut short before its header.
  std::vector<uint8_t> junk(64, 0x5A);
  EXPECT_TRUE(wallet::cardAssetNeedsResend(junk.data(), junk.size()));
  EXPECT_TRUE(wallet::cardAssetNeedsResend(nullptr, 0)) << "a header that did not read";
}

TEST(WalletUnsealed, WhatTheSealerWroteIsNeverAskedForAgain) {
  // The other half, and the one that costs if it is wrong: a sealed file
  // flagged would be resent in every session for ever.
  const std::vector<uint8_t> tile = buildX4Tile();
  const SealRun run = seal(tile, 180, crc32Of(tile));
  ASSERT_EQ(run.status, wallet::IngestStatus::Complete);
  EXPECT_FALSE(wallet::cardAssetNeedsResend(run.sealed.data(), run.sealed.size()));
  // The same answer as the readers' own rule, from the same header.
  wallet::AssetHeader h;
  ASSERT_TRUE(wallet::parseAssetHeader(run.sealed.data(), run.sealed.size(), h));
  EXPECT_TRUE(wallet::assetMayRestOnCard(h));
}

TEST(WalletUnsealed, TheBinIsTheFirstByteLowSevenBits) {
  // The phone computes the same number from the same id
  // (WalletSyncQueue.unsealedBin); a drift here resends the wrong assets.
  EXPECT_EQ(wallet::unsealedBin("0c5901686dec30b8"), 0x0c);
  EXPECT_EQ(wallet::unsealedBin("b02fd1071ca5887f"), 0x30);
  EXPECT_EQ(wallet::unsealedBin("ffffffffffffffff"), 0x7f);
  EXPECT_EQ(wallet::unsealedBin("80aaaaaaaaaaaaaa"), 0x00);
  EXPECT_EQ(wallet::unsealedBin("B02FD1071CA5887F"), 0x30) << "case does not move a bin";
  EXPECT_EQ(wallet::unsealedBin("b02fd1071ca5887"), -1);
  EXPECT_EQ(wallet::unsealedBin("../../../etc/pwd"), -1);
}

TEST(WalletUnsealed, TheTailIsByteOrderedLowBitFirst) {
  wallet::UnsealedFilter f;
  EXPECT_EQ(tailOf(f), "") << "a clean card answers exactly the old OK";
  f.set(0);
  f.set(9);
  f.set(127);
  EXPECT_EQ(tailOf(f), " unsealed 01020000000000000000000000000080");
  EXPECT_TRUE(f.test(9));
  EXPECT_FALSE(f.test(8));
  f.set(128);  // out of range: ignored, not wrapped
  f.set(-1);
  EXPECT_EQ(tailOf(f), " unsealed 01020000000000000000000000000080");
}

TEST(WalletUnsealed, TheLongestRootOkFitsOneSealedLine) {
  // A sealed status line holds 63 characters (SyncChannel.h). The biggest root
  // is 8 KB, so "OK 8192"; a CRC is 8 hex digits.
  wallet::UnsealedFilter f;
  for (int b = 0; b < 128; ++b) f.set(b);
  char line[128];
  std::snprintf(line, sizeof(line), "OK %lu %08lx%s", 99999ul, 0xffffffffUL, tailOf(f).c_str());
  EXPECT_LE(std::strlen(line), 63u) << line;
  // And a buffer too small writes nothing rather than half a filter the phone
  // would read as a different set of bins.
  char small[20];
  EXPECT_EQ(wallet::formatUnsealedTail(f, small, sizeof(small)), 0u);
  EXPECT_STREQ(small, "");
}

TEST(WalletUnsealed, AFileNoDocumentNamesSetsNoBin) {
  // An EWA1 left behind by a deleted document is never swept (assets are out
  // of the sweep). Reported, it would resend the good assets sharing its bin in
  // every session for ever.
  wallet::UnsealedScan scan;
  scan.addNeedsResend("0c5901686dec30b8");  // still in a document
  scan.addNeedsResend("4500000000000001");  // orphan
  scan.noteNamed("0c5901686dec30b8");
  scan.noteNamed("7700000000000000");  // a good file, never flagged
  const wallet::UnsealedFilter f = scan.filter();
  EXPECT_TRUE(f.test(0x0c));
  EXPECT_FALSE(f.test(0x45)) << "the orphan";
  EXPECT_FALSE(f.test(0x77));
  EXPECT_EQ(scan.needResend, 2u);
}

TEST(WalletUnsealed, AWalkThatDidNotFinishReportsEveryBadFile) {
  // "No chunk named it" is unknown when a chunk did not read: a resend too many
  // beats a document refused for ever.
  wallet::UnsealedScan scan;
  scan.addNeedsResend("0c5901686dec30b8");
  scan.addNeedsResend("4500000000000001");
  scan.walkIncomplete = true;
  const wallet::UnsealedFilter f = scan.filter();
  EXPECT_TRUE(f.test(0x0c));
  EXPECT_TRUE(f.test(0x45));
}

TEST(WalletUnsealed, PastTheTrackedLimitEveryFileSetsItsBin) {
  wallet::UnsealedScan scan;
  char id[17];
  for (unsigned i = 0; i < wallet::kUnsealedTracked; ++i) {
    std::snprintf(id, sizeof(id), "00%014x", i);
    scan.addNeedsResend(id);
  }
  scan.addNeedsResend("6600000000000000");  // the 65th: not tracked
  EXPECT_EQ(scan.tracked, wallet::kUnsealedTracked);
  EXPECT_EQ(scan.needResend, wallet::kUnsealedTracked + 1);
  const wallet::UnsealedFilter f = scan.filter();
  EXPECT_TRUE(f.test(0x66)) << "set without the walk";
  EXPECT_FALSE(f.test(0x00)) << "tracked and named by nothing";
}

TEST(WalletUnsealed, TheChunkWalkSeesEveryAssetIdAChunkHolds) {
  // Tiles, both page images, grey planes, a code, at two levels and two pages
  // -- and a level this firmware does not know, which it cannot draw either.
  const char* chunk = R"({"pages":[
    {"item":"0000000000000001","page":0,"levels":{
      "fit":{"cols":1,"rows":1,"assets":[{"assetId":"1100000000000001","col":0,"row":0}],
             "pageImage":{"assetId":"1200000000000001","nativeWidth":800},
             "greyPlanes":{"assetId":"1300000000000001"}},
      "detail":{"cols":2,"rows":2,"greyPageImage":{"assetId":"1400000000000001"},
                "assets":[{"assetId":"1500000000000001"},{"assetId":"1500000000000002"}]},
      "future":{"pageImage":{"assetId":"1600000000000001"}}},
     "codes":[{"id":"c001","symbology":"qr","verified":true,"assetId":"1700000000000001"}]},
    {"item":"0000000000000002","page":3,"levels":{
      "fit":{"pageImage":{"assetId":"1800000000000001"}}},
     "codes":[{"id":"x","assetId":"19000000000000012"},{"id":"y","assetId":"zz00000000000001"}]}]})";
  struct Seen {
    std::vector<std::string> ids;
  } seen;
  wallet::ManifestParser parser;
  parser.beginChunkAssets(
      wallet::AssetIdSink{&seen, [](void* ctx, const char* id) { static_cast<Seen*>(ctx)->ids.emplace_back(id); }});
  // Fed in bites of 7, so an id is cut across feeds the way the card's 256 B
  // bites cut it.
  const size_t n = std::strlen(chunk);
  for (size_t at = 0; at < n; at += 7) parser.feed(chunk + at, std::min<size_t>(7, n - at));
  EXPECT_FALSE(parser.hasError());
  const std::vector<std::string> want = {"1100000000000001", "1200000000000001", "1300000000000001",
                                         "1400000000000001", "1500000000000001", "1500000000000002",
                                         "1700000000000001", "1800000000000001"};
  EXPECT_EQ(seen.ids, want) << "a 17-character id and a non-hex one are not ids";

  // Any other mode leaves the sink alone, even with the same chunk.
  seen.ids.clear();
  parser.beginChunkPage("0000000000000001", 0, wallet::Level::Fit, 0, 0);
  parser.feed(chunk, std::strlen(chunk));
  EXPECT_TRUE(seen.ids.empty());
}

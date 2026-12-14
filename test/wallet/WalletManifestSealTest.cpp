// The device sealing the wallet's list of documents as it arrives -- T-2096,
// one manifest v3 file at a time since T-2124.
//
// What these tests are for: **the size bound, the name and the order of the
// checks.** The sealer buffers a whole file, and the one failure that cannot be
// recovered from is writing a file this same device will later refuse to read.
// So the cap is asserted from both ends here -- the largest accepted file must
// seal to exactly the read path's own limit (8,192 B sealed, 8,150 B of
// plaintext), and one byte more must be refused before a byte is taken. A list
// page or chunk must also hash to the name it arrived under, or it would sit on
// the card authenticated and unreadable for ever (T-2124 review, B2).
//
// The second subject is that nothing reaches the card half-decided: a CRC
// mismatch, a body that is not a manifest file, or an overrun must leave no
// sealed bytes at all.
//
// The third is the reader's half of the envelope (parent repo
// docs/wallet-format.md, section 11): the AAD is built from the kind and the id
// the reader EXPECTS, so a renamed file, a file under the wrong directory, a
// file from another wallet key or a truncated file never opens. Those run
// against files this sealer wrote, read back through WalletTreeSource.h -- the
// host mirror of WalletStore.cpp's feedSealedFile(), which needs Storage and is
// not in this target.
//
// What they cannot reach is mbedtls, the RNG and the SD card -- the seal is
// bound to OpenSSL here and to mbedtls on the device, which is the same
// two-independent-primitives standard the rest of test/wallet holds
// (WalletCryptoHost.h). The install itself (write, verify, two renames, sweep)
// is Storage-bound and is covered by the hardware pass.

#include <gtest/gtest.h>
#include <stdlib.h>
#include <sys/stat.h>

#include <cstdio>
#include <cstring>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "../../src/activities/map/MapTransferDecide.h"
#include "../../src/activities/map/MapTransferPath.h"
#include "WalletCryptoHost.h"
#include "WalletKeySlot.h"
#include "WalletManifestIngest.h"
#include "WalletManifestParser.h"
#include "WalletManifestReader.h"
#include "WalletTreeSource.h"
#include "WalletV3Split.h"

namespace {

// CRC-32, zlib polynomial, bitwise on purpose -- the test's own instrument,
// pinned to the standard check value below so it cannot drift into agreeing
// with the code under test for the wrong reason.
uint32_t crc32Bitwise(uint32_t crc, const uint8_t* data, size_t len) {
  crc = ~crc;
  for (size_t i = 0; i < len; ++i) {
    crc ^= data[i];
    for (int bit = 0; bit < 8; ++bit) crc = (crc >> 1) ^ (0xEDB88320u & (~(crc & 1u) + 1u));
  }
  return ~crc;
}

const uint8_t kKey[wallet::kWalletKeyLen] = {0x00, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa,
                                             0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                                             0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10};
// A second wallet's key: one bit apart, which is as close as two keys get.
const uint8_t kOtherKey[wallet::kWalletKeyLen] = {0x80, 0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88, 0x99, 0xaa,
                                                  0xbb, 0xcc, 0xdd, 0xee, 0xff, 0x01, 0x23, 0x45, 0x67, 0x89, 0xab,
                                                  0xcd, 0xef, 0xfe, 0xdc, 0xba, 0x98, 0x76, 0x54, 0x32, 0x10};

// A counter, not a PRNG: a test must not depend on randomness, and what the
// sealer owes its caller is a nonce that *changes*, which a counter proves just
// as well as entropy would.
struct NonceSource {
  uint8_t next = 1;
};

void countingRandom(void* ctx, uint8_t* out, size_t len) {
  auto* source = static_cast<NonceSource*>(ctx);
  std::memset(out, 0, len);
  out[0] = source->next++;
}

bool hostSeal(void* ctx, const uint8_t* nonce, const uint8_t* aad, size_t aadLen, uint8_t* data, size_t len,
              uint8_t* tag) {
  return wallet::host::gcmEncrypt(static_cast<const uint8_t*>(ctx), nonce, wallet::kGcmNonceLen, data, len, data, tag,
                                  wallet::kGcmTagLen, aad, aadLen);
}

// The device's own inspection (MapTransferReceiver.cpp, walletInspectManifest),
// bound to the same parser in the same modes. Deliberately not a stub: "is this
// a manifest file" is answered by the code that will later have to open it, and
// a stub here would hide a disagreement between the two.
bool hostInspect(void*, wallet::ManifestKind kind, const char* json, size_t len, uint32_t& walletVersion,
                 bool& outOfMemory) {
  outOfMemory = false;
  walletVersion = 0;
  wallet::ManifestParser parser;
  if (kind == wallet::ManifestKind::Root) {
    parser.beginRoot(0, 0);
  } else if (kind == wallet::ManifestKind::List) {
    parser.beginListItems(nullptr, 0, 0);
  } else {
    parser.beginChunkPage("", 0, wallet::Level::Fit, 0, 0);
  }
  parser.feed(json, len);
  if (parser.hasError()) return false;
  if (kind == wallet::ManifestKind::Root) {
    if (parser.root().formatVersion != wallet::kSupportedFormatVersion) return false;
    walletVersion = parser.root().walletVersion;
  }
  if (kind == wallet::ManifestKind::List && parser.itemsSeen() == 0) return false;
  return true;
}

// A small but real root: one list page, and a `walletVersion` the envelope has
// to carry out in the clear and under the tag.
const char* kRoot = R"JSON({"formatVersion":3,"walletVersion":42,"lists":[["0123456789abcdef",1]]})JSON";

// One document, one page, as the v3 files a phone sends. Built by the split
// helper so the list page and chunk names are the sha256 prefixes they must be.
const char* kLegacyWallet =
    R"JSON({"walletVersion":42,"items":[{"title":"Passport","pages":[{"id":"p0","levels":{"fit":{"cols":1,)JSON"
    R"JSON("rows":1,"assets":[{"assetId":"0123456789abcdef","type":1,"col":0,"row":0,"rawLen":48000}]}},)JSON"
    R"JSON("codes":[]}]}]})JSON";

std::string hexId(const std::string& id, uint8_t raw[wallet::kManifestFileIdLen]) {
  EXPECT_TRUE(wallet::parseManifestFileId(id.c_str(), raw)) << id;
  return id;
}

struct SealRun {
  wallet::ManifestIngestStatus began = wallet::ManifestIngestStatus::NotActive;
  wallet::ManifestIngestStatus last = wallet::ManifestIngestStatus::NotActive;
  std::vector<uint8_t> sealed;
  uint32_t walletVersion = 0;
  uint32_t plaintextCrc = 0;
};

wallet::ManifestIngest::Callbacks callbacks(NonceSource& nonces, wallet::ManifestSeal seal = hostSeal,
                                            void* sealCtx = const_cast<uint8_t*>(kKey),
                                            wallet::ManifestInspect inspect = hostInspect) {
  wallet::ManifestIngest::Callbacks cb;
  cb.crc32 = crc32Bitwise;
  cb.inspect = inspect;
  cb.random = countingRandom;
  cb.randomCtx = &nonces;
  cb.seal = seal;
  cb.sealCtx = sealCtx;
  return cb;
}

// Pushes `json` through the sealer in `chunkBytes` bites, exactly as the BLE
// transfer does. `declaredCrc` is what the sender claimed; `fileId` is the
// 8-byte name the phone sent it under (null for the root).
SealRun sealFile(wallet::ManifestKind kind, const uint8_t* fileId, const std::string& json, size_t chunkBytes,
                 uint32_t declaredCrc, wallet::ManifestInspect inspect = hostInspect,
                 wallet::ManifestSeal seal = hostSeal, void* sealCtx = const_cast<uint8_t*>(kKey)) {
  SealRun run;
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces, seal, sealCtx, inspect);

  const size_t want = wallet::sealedManifestLen(json.size());
  auto buffer = std::unique_ptr<uint8_t[]>(new uint8_t[want]);
  run.began = ingest.begin(kind, fileId, static_cast<uint32_t>(json.size()), declaredCrc, std::move(buffer), want, cb);
  if (run.began != wallet::ManifestIngestStatus::Ok) return run;

  const auto* bytes = reinterpret_cast<const uint8_t*>(json.data());
  for (size_t at = 0; at < json.size(); at += chunkBytes) {
    const size_t take = (at + chunkBytes <= json.size()) ? chunkBytes : json.size() - at;
    run.last = ingest.feed(bytes + at, take);
    if (run.last != wallet::ManifestIngestStatus::Ok && run.last != wallet::ManifestIngestStatus::Complete) break;
  }
  run.plaintextCrc = ingest.plaintextCrc();
  if (run.last == wallet::ManifestIngestStatus::Complete) {
    run.sealed.assign(ingest.sealed(), ingest.sealed() + ingest.sealedLen());
    run.walletVersion = ingest.walletVersion();
  }
  return run;
}

uint32_t crcOf(const std::string& text) {
  return crc32Bitwise(0, reinterpret_cast<const uint8_t*>(text.data()), text.size());
}

SealRun sealRoot(const std::string& json, size_t chunkBytes = 256) {
  return sealFile(wallet::ManifestKind::Root, nullptr, json, chunkBytes, crcOf(json));
}

// Opens one sealed file the way the device's read path does: structural parse
// of the envelope **against the kind expected**, the AAD rebuilt from that kind
// and the expected name, GCM with the tag verified. Returns the plaintext, or an
// empty string when anything refused.
std::string openSealed(const std::vector<uint8_t>& sealed, wallet::ManifestKind kind = wallet::ManifestKind::Root,
                       const uint8_t* fileId = nullptr, const uint8_t* key = kKey) {
  wallet::ManifestEnvelope envelope;
  if (!wallet::parseManifestEnvelope(sealed.data(), sealed.size(), kind, envelope)) return {};
  uint8_t aad[wallet::kManifestAadLen];
  wallet::buildManifestAad(sealed.data(), fileId, aad);
  std::vector<uint8_t> plain(envelope.ciphertextLen, 0);
  if (!wallet::host::gcmDecrypt(key, envelope.nonce, wallet::kGcmNonceLen, sealed.data() + envelope.tagOffset,
                                wallet::kGcmTagLen, sealed.data() + envelope.ciphertextOffset, envelope.ciphertextLen,
                                plain.data(), aad, sizeof(aad))) {
    return {};
  }
  return std::string(reinterpret_cast<const char*>(plain.data()), plain.size());
}

// A root padded to exactly `bytes` with whitespace inside the object, so a size
// can be chosen without making the JSON invalid. The root because it has no
// name to hash to: padding a list page would rename it.
std::string rootOfSize(size_t bytes) {
  std::string json = kRoot;
  const std::string head = R"({"formatVersion":3,)";
  if (bytes <= json.size()) return json;
  json.insert(head.size(), std::string(bytes - json.size(), ' '));
  return json;
}

// --- A sealed tree on disk --------------------------------------------------

// A directory under the system temp dir, removed with everything in it.
struct TempDir {
  std::string path;
  TempDir() {
    char tmpl[] = "/tmp/wallet-v3-XXXXXX";
    const char* made = mkdtemp(tmpl);
    path = made != nullptr ? made : "";
  }
  ~TempDir() {
    if (!path.empty()) std::filesystem::remove_all(path);
  }
};

bool writeBytes(const std::string& path, const std::vector<uint8_t>& bytes) {
  FILE* fh = std::fopen(path.c_str(), "wb");
  if (fh == nullptr) return false;
  const bool ok = std::fwrite(bytes.data(), 1, bytes.size(), fh) == bytes.size();
  std::fclose(fh);
  return ok;
}

std::vector<uint8_t> readBytes(const std::string& path) {
  std::vector<uint8_t> out;
  wallet::host::readFile(path, out);
  return out;
}

std::string sealedPath(const std::string& dir, const std::string& key) {
  return key == "root" ? dir + "/index.enc" : dir + "/" + key + ".enc";
}

// Seals every file of `tree` through the device's own sealer and writes it
// where the card keeps it: index.enc, l/<id>.enc, m/<id>.enc.
bool sealTreeTo(const wallet::host::V3Tree& tree, const std::string& dir, const uint8_t* key = kKey) {
  ::mkdir((dir + "/l").c_str(), 0775);
  ::mkdir((dir + "/m").c_str(), 0775);
  for (const auto& kv : tree.files) {
    wallet::ManifestKind kind = wallet::ManifestKind::Root;
    uint8_t raw[wallet::kManifestFileIdLen] = {0};
    if (kv.first != "root") {
      kind = kv.first[0] == 'l' ? wallet::ManifestKind::List : wallet::ManifestKind::Chunk;
      if (!wallet::parseManifestFileId(kv.first.c_str() + 2, raw)) return false;
    }
    const SealRun run = sealFile(kind, kind == wallet::ManifestKind::Root ? nullptr : raw, kv.second, 200,
                                 crcOf(kv.second), hostInspect, hostSeal, const_cast<uint8_t*>(key));
    if (run.last != wallet::ManifestIngestStatus::Complete) return false;
    if (!writeBytes(sealedPath(dir, kv.first), run.sealed)) return false;
  }
  return true;
}

// Two documents on two list pages and in two chunks, so every kind has a
// sibling of the same kind to be confused with.
wallet::host::V3Tree twoDocTree() {
  const char* json = R"JSON({"walletVersion":5,"items":[)JSON"
                     R"JSON({"title":"Passport","pages":[{"levels":{"fit":{"cols":1,"rows":1,"assets":[)JSON"
                     R"JSON({"assetId":"0123456789abcdef","col":0,"row":0}]}},"codes":[]}]},)JSON"
                     R"JSON({"title":"Licence","pages":[{"levels":{"fit":{"cols":1,"rows":1,"assets":[)JSON"
                     R"JSON({"assetId":"fedcba9876543210","col":0,"row":0}]}},"codes":[]}]}]})JSON";
  wallet::host::SplitOptions opt;
  opt.itemsPerList = 1;
  opt.chunkPerItem = true;
  return wallet::host::splitLegacy(json, opt);
}

struct ListAnswer {
  bool ok = false;
  wallet::Error error = wallet::Error::None;
  uint16_t stored = 0;
  uint32_t total = 0;
  wallet::ItemEntry items[4];
};

ListAnswer listSealed(const std::string& dir, const uint8_t* key = kKey) {
  wallet::host::TreeSource tree;
  tree.dir = dir;
  tree.key = key;
  const wallet::ManifestSource source = wallet::host::treeSource(tree);
  wallet::ManifestParser parser;
  ListAnswer a;
  wallet::RootScan root;
  a.ok = wallet::listItems(source, parser, 0, a.items, 4, a.stored, a.total, root, a.error);
  return a;
}

struct PageAnswer {
  bool ok = false;
  wallet::Error error = wallet::Error::None;
  wallet::PageLookup page;
};

PageAnswer lookupSealed(const std::string& dir, uint32_t item, const uint8_t* key = kKey) {
  wallet::host::TreeSource tree;
  tree.dir = dir;
  tree.key = key;
  const wallet::ManifestSource source = wallet::host::treeSource(tree);
  wallet::ManifestParser parser;
  PageAnswer a;
  a.ok = wallet::lookupPage(source, parser, item, 0, wallet::Level::Fit, 0, 0, a.page, nullptr, a.error);
  return a;
}

TEST(WalletManifestSeal, Crc32KnownAnswer) {
  const char* kCheck = "123456789";
  EXPECT_EQ(crc32Bitwise(0, reinterpret_cast<const uint8_t*>(kCheck), 9), 0xCBF43926u);
}

// The device's walletSealManifest() shape: the key is borrowed from the slot at
// seal time, never held from begin (MapTransferReceiver.cpp).
bool slotSeal(void* ctx, const uint8_t* nonce, const uint8_t* aad, size_t aadLen, uint8_t* data, size_t len,
              uint8_t* tag) {
  const wallet::KeyCopy key(*static_cast<wallet::KeySlot<std::mutex>*>(ctx));
  if (!key) return false;
  return wallet::host::gcmEncrypt(key.bytes(), nonce, wallet::kGcmNonceLen, data, len, data, tag, wallet::kGcmTagLen,
                                  aad, aadLen);
}

TEST(WalletManifestSeal, AWalletLockedBeforeTheSealSealsNothing) {
  // T-2104, item 1. One pass with the slot set seals a root the read path
  // opens; a second pass with the slot cleared must refuse -- SealFailed, which
  // the receiver turns into abandon() -- rather than seal under a wiped key.
  // Clearing before the pass stands in for a lock landing mid-file, because
  // ManifestIngest touches the key only through the seal callback, at the end.
  wallet::KeySlot<std::mutex> slot;
  slot.set(kKey);
  const std::string json = kRoot;
  const SealRun good =
      sealFile(wallet::ManifestKind::Root, nullptr, json, 40, crcOf(json), hostInspect, slotSeal, &slot);
  ASSERT_EQ(good.last, wallet::ManifestIngestStatus::Complete);
  EXPECT_EQ(openSealed(good.sealed), json);

  slot.clear();
  const SealRun locked =
      sealFile(wallet::ManifestKind::Root, nullptr, json, 40, crcOf(json), hostInspect, slotSeal, &slot);
  EXPECT_EQ(locked.last, wallet::ManifestIngestStatus::SealFailed);
  EXPECT_TRUE(locked.sealed.empty());
}

// The round trip: what the device seals, the read path opens, byte for byte.
TEST(WalletManifestSeal, SealedRootOpensWithTheReadPath) {
  const std::string json = kRoot;
  const SealRun run = sealRoot(json, 180);
  ASSERT_EQ(run.began, wallet::ManifestIngestStatus::Ok);
  ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete);
  EXPECT_EQ(run.sealed.size(), wallet::sealedManifestLen(json.size()));
  EXPECT_EQ(openSealed(run.sealed), json);
  // In the clear, so a locked card can be diffed -- and since v3 under the tag
  // too, through the AAD (WalletManifestSeal.HeaderFieldsAreAuthenticated).
  EXPECT_EQ(run.walletVersion, 42u);
  wallet::ManifestEnvelope envelope;
  ASSERT_TRUE(
      wallet::parseManifestEnvelope(run.sealed.data(), run.sealed.size(), wallet::ManifestKind::Root, envelope));
  EXPECT_EQ(envelope.kind, wallet::ManifestKind::Root);
  EXPECT_EQ(envelope.walletVersion, 42u);
  EXPECT_EQ(envelope.plaintextLen, json.size());
}

// A list page and a chunk seal under their own names, open under those names,
// and carry no walletVersion: that is the root's alone.
TEST(WalletManifestSeal, AListPageAndAChunkSealUnderTheirOwnNames) {
  const wallet::host::V3Tree tree = wallet::host::splitLegacy(kLegacyWallet);
  ASSERT_TRUE(tree.ok);
  ASSERT_EQ(tree.lists.size(), 1u);
  ASSERT_EQ(tree.chunks.size(), 1u);
  for (const auto& kind : {wallet::ManifestKind::List, wallet::ManifestKind::Chunk}) {
    const std::string id = kind == wallet::ManifestKind::List ? tree.lists[0] : tree.chunks[0];
    const std::string& body = tree.files.at((kind == wallet::ManifestKind::List ? "l/" : "m/") + id);
    uint8_t raw[wallet::kManifestFileIdLen];
    hexId(id, raw);
    const SealRun run = sealFile(kind, raw, body, 33, crcOf(body));
    ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete) << id;
    EXPECT_EQ(run.walletVersion, 0u);
    EXPECT_EQ(run.sealed[4], static_cast<uint8_t>(kind));
    EXPECT_EQ(openSealed(run.sealed, kind, raw), body);
  }
}

// The chunking is the sender's, never the sealer's: a 23-byte MTU splits this
// document into dozens of pieces and must produce the identical file.
TEST(WalletManifestSeal, ChunkingDoesNotChangeTheResult) {
  const std::string json = kRoot;
  const SealRun big = sealRoot(json, 4096);
  const SealRun small = sealRoot(json, 7);
  ASSERT_EQ(big.last, wallet::ManifestIngestStatus::Complete);
  ASSERT_EQ(small.last, wallet::ManifestIngestStatus::Complete);
  // Same nonce (the counter starts at 1 for each run), so the bytes themselves
  // must match -- a stronger statement than "both decrypt to the same thing".
  EXPECT_EQ(big.sealed, small.sealed);
  EXPECT_EQ(openSealed(small.sealed), json);
}

// A flipped byte in the ciphertext or the tag must fail the tag.
TEST(WalletManifestSeal, FlippedCiphertextOrTagFailsTheTag) {
  const SealRun run = sealRoot(kRoot);
  ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete);

  std::vector<uint8_t> badCipher = run.sealed;
  badCipher[wallet::kManifestEnvelopeLen + 3] ^= 0x01;
  EXPECT_TRUE(openSealed(badCipher).empty());

  std::vector<uint8_t> badTag = run.sealed;
  badTag[badTag.size() - 1] ^= 0x01;
  EXPECT_TRUE(openSealed(badTag).empty());
}

// **Every header byte is covered**, one field at a time: either the structural
// parse refuses it or the tag does. v2 left the walletVersion outside the tag,
// so a card could be told it was a different version than the one sealed.
TEST(WalletManifestSeal, HeaderFieldsAreAuthenticated) {
  const SealRun root = sealRoot(kRoot);
  ASSERT_EQ(root.last, wallet::ManifestIngestStatus::Complete);
  ASSERT_FALSE(openSealed(root.sealed).empty());
  // magic 0..3, kind 4, flags 5, nonce 6..17, plaintextLen 18..21,
  // walletVersion 22..25. Two bytes per multi-byte field: its first and last.
  const size_t offsets[] = {0, 3, 4, 5, 6, 17, 18, 21, 22, 25};
  for (const size_t at : offsets) {
    std::vector<uint8_t> broken = root.sealed;
    broken[at] ^= 0x01;
    EXPECT_TRUE(openSealed(broken).empty()) << "root header byte " << at << " flipped and still opened";
  }
  // The two fields the structural parse lets through on a root -- flags (no
  // bit defined) and walletVersion (any value is legal) -- are refused by the
  // tag, not by the parse. Proved separately so a parse that grew a check could
  // not stand in for the AAD.
  for (const size_t at : {size_t{5}, size_t{22}}) {
    std::vector<uint8_t> broken = root.sealed;
    broken[at] ^= 0x01;
    wallet::ManifestEnvelope envelope;
    ASSERT_TRUE(wallet::parseManifestEnvelope(broken.data(), broken.size(), wallet::ManifestKind::Root, envelope))
        << "byte " << at << " should pass the parse and fail only the tag";
    EXPECT_TRUE(openSealed(broken).empty()) << "byte " << at;
  }

  // The id is the last 8 bytes of the AAD; it is never on the card, so a flip
  // there is a wrong name: a list page opened as another list page.
  const wallet::host::V3Tree tree = wallet::host::splitLegacy(kLegacyWallet);
  uint8_t raw[wallet::kManifestFileIdLen];
  hexId(tree.lists[0], raw);
  const std::string& body = tree.files.at("l/" + tree.lists[0]);
  const SealRun list = sealFile(wallet::ManifestKind::List, raw, body, 64, crcOf(body));
  ASSERT_EQ(list.last, wallet::ManifestIngestStatus::Complete);
  ASSERT_EQ(openSealed(list.sealed, wallet::ManifestKind::List, raw), body);
  for (size_t i = 0; i < wallet::kManifestFileIdLen; ++i) {
    uint8_t other[wallet::kManifestFileIdLen];
    std::memcpy(other, raw, sizeof(other));
    other[i] ^= 0x01;
    EXPECT_TRUE(openSealed(list.sealed, wallet::ManifestKind::List, other).empty()) << "id byte " << i;
  }
  // And a list page states walletVersion 0; anything else is refused on sight.
  std::vector<uint8_t> versioned = list.sealed;
  versioned[22] = 1;
  wallet::ManifestEnvelope envelope;
  EXPECT_FALSE(wallet::parseManifestEnvelope(versioned.data(), versioned.size(), wallet::ManifestKind::List, envelope));
}

// Each write gets its own nonce, so two seals of identical content differ. One
// key and one nonce over two different plaintexts breaks GCM outright, and the
// root is rewritten on every sync.
TEST(WalletManifestSeal, EachWriteGetsItsOwnNonce) {
  const std::string json = kRoot;
  NonceSource nonces;
  std::vector<std::vector<uint8_t>> files;
  for (int round = 0; round < 2; ++round) {
    wallet::ManifestIngest ingest;
    // `nonces` is shared across both rounds, as the device's RNG is.
    const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);
    const size_t want = wallet::sealedManifestLen(json.size());
    ASSERT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, static_cast<uint32_t>(json.size()), crcOf(json),
                           std::unique_ptr<uint8_t[]>(new uint8_t[want]), want, cb),
              wallet::ManifestIngestStatus::Ok);
    ASSERT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(json.data()), json.size()),
              wallet::ManifestIngestStatus::Complete);
    files.emplace_back(ingest.sealed(), ingest.sealed() + ingest.sealedLen());
  }
  EXPECT_NE(files[0], files[1]);
  EXPECT_EQ(openSealed(files[0]), json);
  EXPECT_EQ(openSealed(files[1]), json);
}

// **The size trap, from both ends.** The largest file this device accepts has
// to seal to exactly the cap the read path measures off the card -- not one
// byte over, which would be a wallet written successfully and never openable
// again.
TEST(WalletManifestSeal, TheLargestAcceptedFileFitsTheReadPathsCap) {
  // **The identity below is algebra, not evidence**: kMaxManifestPlaintextBytes
  // is *defined* as the cap minus the envelope and the tag, so this holds for
  // any values at all. A review proved it by changing the cap and watching it
  // stay green (2026-11-27). The literals are what actually pin it: the numbers
  // are a contract with the format, walletgen and the phone (parent repo
  // docs/wallet-format.md, section 8, "Budget").
  EXPECT_EQ(wallet::kMaxSealedManifestFileBytes, 8192u);
  EXPECT_EQ(wallet::kMaxManifestPlaintextBytes, 8150u);
  EXPECT_EQ(wallet::kManifestEnvelopeLen, 26u);
  EXPECT_EQ(wallet::sealedManifestLen(wallet::kMaxManifestPlaintextBytes), wallet::kMaxSealedManifestFileBytes);
  // The other end of the cap -- the device read path's size refusal in
  // WalletStore.cpp -- is **not reachable from this target** (the file needs
  // Storage). The host mirror (WalletTreeSource.h) and parseManifestEnvelope()
  // are, and the latter is asserted below.

  const std::string atCap = rootOfSize(wallet::kMaxManifestPlaintextBytes);
  ASSERT_EQ(atCap.size(), wallet::kMaxManifestPlaintextBytes);
  const SealRun run = sealRoot(atCap, 509);
  ASSERT_EQ(run.began, wallet::ManifestIngestStatus::Ok);
  ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete);
  EXPECT_EQ(run.sealed.size(), wallet::kMaxSealedManifestFileBytes);
  EXPECT_EQ(openSealed(run.sealed), atCap);

  // And a file one byte longer than the cap is refused by the read path's
  // envelope parse before anything is decrypted.
  std::vector<uint8_t> over = run.sealed;
  over.push_back(0);
  wallet::ManifestEnvelope envelope;
  EXPECT_FALSE(wallet::parseManifestEnvelope(over.data(), over.size(), wallet::ManifestKind::Root, envelope));
}

// One byte more is refused at begin -- before a byte is taken, because the begin
// frame already carries the length.
TEST(WalletManifestSeal, OneByteOverTheCapIsRefusedAtBegin) {
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);

  const uint32_t tooBig = static_cast<uint32_t>(wallet::kMaxManifestPlaintextBytes) + 1;
  ASSERT_EQ(tooBig, 8151u);
  for (const auto kind : {wallet::ManifestKind::Root, wallet::ManifestKind::List, wallet::ManifestKind::Chunk}) {
    const uint8_t id[wallet::kManifestFileIdLen] = {1, 2, 3, 4, 5, 6, 7, 8};
    const size_t want = wallet::sealedManifestLen(tooBig);
    EXPECT_EQ(ingest.begin(kind, kind == wallet::ManifestKind::Root ? nullptr : id, tooBig, 0,
                           std::unique_ptr<uint8_t[]>(new uint8_t[want]), want, cb),
              wallet::ManifestIngestStatus::TooBig)
        << static_cast<int>(kind);
    EXPECT_FALSE(ingest.active());
  }
  // And a refused begin leaves nothing a later feed could walk into.
  EXPECT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>("{"), 1), wallet::ManifestIngestStatus::NotActive);
  EXPECT_EQ(ingest.sealed(), nullptr);
}

TEST(WalletManifestSeal, ZeroLengthShortBufferAndAMissingNameAreRefused) {
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);

  EXPECT_EQ(
      ingest.begin(wallet::ManifestKind::Root, nullptr, 0, 0, std::unique_ptr<uint8_t[]>(new uint8_t[64]), 64, cb),
      wallet::ManifestIngestStatus::BadLength);
  // A buffer one byte short of the sealed size: the envelope and the tag are
  // part of the file, and a caller that sized for the plaintext alone would
  // otherwise write past it.
  const size_t justShort = wallet::sealedManifestLen(100) - 1;
  EXPECT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, 100, 0,
                         std::unique_ptr<uint8_t[]>(new uint8_t[justShort]), justShort, cb),
            wallet::ManifestIngestStatus::NoBuffer);
  // A list page or chunk with no name has nothing to be hashed against, and no
  // AAD id: it could only be sealed as a file no reader finds.
  const size_t want = wallet::sealedManifestLen(100);
  EXPECT_EQ(ingest.begin(wallet::ManifestKind::List, nullptr, 100, 0, std::unique_ptr<uint8_t[]>(new uint8_t[want]),
                         want, cb),
            wallet::ManifestIngestStatus::BadLength);
  EXPECT_EQ(ingest.begin(wallet::ManifestKind::Chunk, nullptr, 100, 0, std::unique_ptr<uint8_t[]>(new uint8_t[want]),
                         want, cb),
            wallet::ManifestIngestStatus::BadLength);
}

// **A list page or chunk that does not hash to its name is never sealed.** It
// would authenticate on every read and fail the reader's hash check, and every
// later sync would skip the name as already present (T-2124 review, B2).
TEST(WalletManifestSeal, ABodyThatDoesNotHashToItsNameIsRefused) {
  const wallet::host::V3Tree tree = twoDocTree();
  ASSERT_EQ(tree.lists.size(), 2u);
  ASSERT_EQ(tree.chunks.size(), 2u);
  // List page 0's bytes under list page 1's name, and the same for chunks: real
  // files, valid JSON, the right kind -- only the name is wrong.
  const struct {
    wallet::ManifestKind kind;
    std::string body;
    std::string wrongName;
    std::string rightName;
  } cases[] = {
      {wallet::ManifestKind::List, tree.files.at("l/" + tree.lists[0]), tree.lists[1], tree.lists[0]},
      {wallet::ManifestKind::Chunk, tree.files.at("m/" + tree.chunks[0]), tree.chunks[1], tree.chunks[0]},
  };
  for (const auto& c : cases) {
    uint8_t wrong[wallet::kManifestFileIdLen];
    hexId(c.wrongName, wrong);
    const SealRun bad = sealFile(c.kind, wrong, c.body, 50, crcOf(c.body));
    EXPECT_EQ(bad.last, wallet::ManifestIngestStatus::IdMismatch);
    EXPECT_STREQ(wallet::manifestIngestReason(bad.last), "id mismatch");
    EXPECT_TRUE(bad.sealed.empty());

    uint8_t right[wallet::kManifestFileIdLen];
    hexId(c.rightName, right);
    EXPECT_EQ(sealFile(c.kind, right, c.body, 50, crcOf(c.body)).last, wallet::ManifestIngestStatus::Complete);
  }
}

// The bytes the sender declared, before anything is sealed.
TEST(WalletManifestSeal, CrcMismatchSealsNothing) {
  const std::string json = kRoot;
  const SealRun run = sealFile(wallet::ManifestKind::Root, nullptr, json, 128, crcOf(json) ^ 0x1u);
  EXPECT_EQ(run.last, wallet::ManifestIngestStatus::CrcMismatch);
  EXPECT_TRUE(run.sealed.empty());
}

// A body that is not a manifest file is refused on its first chunk, not after
// 8 KB of it has been sent.
TEST(WalletManifestSeal, NonJsonIsRefusedOnTheFirstChunk) {
  // **The refusal has to land on the first chunk**, not merely somewhere. Feed
  // the whole body and the inspection at the end answers NotJson too, so the
  // test would pass with the early check deleted -- which it did, until a
  // review proved it by mutation (2026-11-27). Feeding four bytes of a much
  // longer declared body is what makes the early check the only thing that can
  // produce this verdict.
  const std::string notJson = "MTIL\x01\x02 this is a tile, not a list, and longer than one chunk of it";
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);
  const size_t want = wallet::sealedManifestLen(notJson.size());
  ASSERT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, static_cast<uint32_t>(notJson.size()), crcOf(notJson),
                         std::unique_ptr<uint8_t[]>(new uint8_t[want]), want, cb),
            wallet::ManifestIngestStatus::Ok);
  EXPECT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(notJson.data()), 4), wallet::ManifestIngestStatus::NotJson);
  EXPECT_EQ(ingest.sealed(), nullptr);
}

// Leading whitespace is not a verdict either way: the decision waits for the
// first byte that means something.
TEST(WalletManifestSeal, LeadingWhitespaceIsAllowed) {
  const std::string json = std::string("\n\t  ") + kRoot;
  const SealRun run = sealRoot(json, 2);
  ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete);
  EXPECT_EQ(openSealed(run.sealed), json);
}

// JSON that parses but is not a root this firmware can open: the inspection is
// the gate, and it is the read path's own parser. The pre-v3 whole-wallet shape
// (formatVersion 1) is refused like any other version: v3 is the only format
// (T-2124, decision 1).
TEST(WalletManifestSeal, AWrongFormatVersionSealsNothing) {
  for (const char* json :
       {R"JSON({"formatVersion":99,"lists":[]})JSON", R"JSON({"formatVersion":1,"walletVersion":7,"items":[]})JSON"}) {
    const SealRun run = sealRoot(json, 64);
    EXPECT_EQ(run.last, wallet::ManifestIngestStatus::NotJson) << json;
    EXPECT_TRUE(run.sealed.empty());
  }
}

// An empty wallet is a legitimate sync -- the rider deleted their last document
// -- and must not be refused, or the device keeps showing a list the phone no
// longer has. Its root names no list page; an empty list page is never written,
// so one that arrives is refused.
TEST(WalletManifestSeal, AnEmptyRootIsAcceptedAndAnEmptyListPageIsNot) {
  const std::string json = R"JSON({"formatVersion":3,"walletVersion":9,"lists":[]})JSON";
  const SealRun run = sealRoot(json, 16);
  ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete);
  EXPECT_EQ(openSealed(run.sealed), json);
  EXPECT_EQ(run.walletVersion, 9u);

  const std::string emptyList = R"JSON({"items":[]})JSON";
  uint8_t raw[wallet::kManifestFileIdLen];
  hexId(wallet::host::idOf(emptyList), raw);
  EXPECT_EQ(sealFile(wallet::ManifestKind::List, raw, emptyList, 16, crcOf(emptyList)).last,
            wallet::ManifestIngestStatus::NotJson);
}

// A root with no walletVersion seals with 0, which the format reads as "this
// card does not say". The cost is a resend, never a wrong sync.
TEST(WalletManifestSeal, AMissingWalletVersionSealsAsZero) {
  const std::string json = R"JSON({"formatVersion":3,"lists":[]})JSON";
  const SealRun run = sealRoot(json, 16);
  ASSERT_EQ(run.last, wallet::ManifestIngestStatus::Complete);
  EXPECT_EQ(run.walletVersion, 0u);
  wallet::ManifestEnvelope envelope;
  ASSERT_TRUE(
      wallet::parseManifestEnvelope(run.sealed.data(), run.sealed.size(), wallet::ManifestKind::Root, envelope));
  EXPECT_EQ(envelope.walletVersion, 0u);
}

TEST(WalletManifestSeal, MoreBytesThanDeclaredIsRefused) {
  const std::string json = kRoot;
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);

  // Declares ten bytes fewer than it sends.
  const uint32_t declaredLen = static_cast<uint32_t>(json.size()) - 10;
  const size_t want = wallet::sealedManifestLen(declaredLen);
  ASSERT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, declaredLen, crcOf(json),
                         std::unique_ptr<uint8_t[]>(new uint8_t[want]), want, cb),
            wallet::ManifestIngestStatus::Ok);
  EXPECT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(json.data()), json.size()),
            wallet::ManifestIngestStatus::Overrun);
  EXPECT_EQ(ingest.sealed(), nullptr);
}

// The envelope builder on its own: the layout is shared with the generator and
// the phone, so the byte offsets are pinned here rather than only exercised
// through a round trip.
TEST(WalletManifestSeal, EnvelopeLayoutIsPinned) {
  uint8_t nonce[wallet::kGcmNonceLen];
  for (size_t i = 0; i < sizeof(nonce); ++i) nonce[i] = static_cast<uint8_t>(0x30 + i);
  uint8_t out[wallet::kManifestEnvelopeLen] = {0};
  ASSERT_TRUE(wallet::buildManifestEnvelope(wallet::ManifestKind::Root, nonce, 0x1122u, 0x55667788u, out, sizeof(out)));

  EXPECT_EQ(std::memcmp(out, "EWM3", 4), 0);
  EXPECT_EQ(out[4], 1u);  // kind: root
  EXPECT_EQ(out[5], 0u);  // flags: none defined
  EXPECT_EQ(std::memcmp(out + 6, nonce, sizeof(nonce)), 0);
  EXPECT_EQ(wallet::readLe32(out + 18), 0x1122u);
  EXPECT_EQ(wallet::readLe32(out + 22), 0x55667788u);

  // A list page (2) and a chunk (3) carry no walletVersion, whatever is passed.
  ASSERT_TRUE(wallet::buildManifestEnvelope(wallet::ManifestKind::List, nonce, 10, 0x55667788u, out, sizeof(out)));
  EXPECT_EQ(out[4], 2u);
  EXPECT_EQ(wallet::readLe32(out + 22), 0u);
  ASSERT_TRUE(wallet::buildManifestEnvelope(wallet::ManifestKind::Chunk, nonce, 10, 7, out, sizeof(out)));
  EXPECT_EQ(out[4], 3u);
  EXPECT_EQ(wallet::readLe32(out + 22), 0u);

  // A zero-length or oversized file cannot be sealed: parseManifestEnvelope()
  // refuses to open either, so writing it would be writing an unreadable file.
  EXPECT_FALSE(wallet::buildManifestEnvelope(wallet::ManifestKind::Root, nonce, 0, 0, out, sizeof(out)));
  EXPECT_FALSE(wallet::buildManifestEnvelope(wallet::ManifestKind::Root, nonce, 8151, 0, out, sizeof(out)));
  EXPECT_TRUE(wallet::buildManifestEnvelope(wallet::ManifestKind::Root, nonce, 8150, 0, out, sizeof(out)));
  EXPECT_FALSE(wallet::buildManifestEnvelope(wallet::ManifestKind::Root, nonce, 10, 0, out, sizeof(out) - 1));
}

// The three names a phone sends, and nothing else. Case-folded, because SdFat
// compares names folded -- the same hole the asset gate had in review -- and
// the id comes back lower case, because the card name is rebuilt from it.
TEST(WalletManifestSeal, ManifestRelPathNamesTheThreeKindsAndNothingElse) {
  wallet::ManifestKind kind = wallet::ManifestKind::Chunk;
  char id[wallet::kFileIdBufBytes] = {0};

  ASSERT_TRUE(wallet::parseWalletManifestRelPath("wallet/index.json", kind, id, sizeof(id)));
  EXPECT_EQ(kind, wallet::ManifestKind::Root);
  EXPECT_STREQ(id, "");
  ASSERT_TRUE(wallet::parseWalletManifestRelPath("WALLET/INDEX.JSON", kind, id, sizeof(id)));
  EXPECT_EQ(kind, wallet::ManifestKind::Root);

  ASSERT_TRUE(wallet::parseWalletManifestRelPath("wallet/l/0123456789abcdef.json", kind, id, sizeof(id)));
  EXPECT_EQ(kind, wallet::ManifestKind::List);
  EXPECT_STREQ(id, "0123456789abcdef");
  ASSERT_TRUE(wallet::parseWalletManifestRelPath("Wallet/L/0123456789ABCDEF.Json", kind, id, sizeof(id)));
  EXPECT_EQ(kind, wallet::ManifestKind::List);
  EXPECT_STREQ(id, "0123456789abcdef") << "the id is lowercased, never kept as spelled";

  ASSERT_TRUE(wallet::parseWalletManifestRelPath("wallet/m/fedcba9876543210.json", kind, id, sizeof(id)));
  EXPECT_EQ(kind, wallet::ManifestKind::Chunk);
  EXPECT_STREQ(id, "fedcba9876543210");
  ASSERT_TRUE(wallet::parseWalletManifestRelPath("WALLET/M/FEDCBA9876543210.JSON", kind, id, sizeof(id)));
  EXPECT_EQ(kind, wallet::ManifestKind::Chunk);
  EXPECT_STREQ(id, "fedcba9876543210");

  for (const char* bad : {
           "wallet/manifest.json",                 // the pre-v3 name
           "wallet/index.enc",                     // the device's own output
           "wallet/index.bak",                     // the half-swap survivor
           "wallet/index.json.part",               //
           "wallet/INDEX~1.JSO",                   // FAT's alias for index.json
           "wallet/l/0123456789abcdef.enc",        // sealed form: only the device writes it
           "wallet/l/0123456789abcdef.json.part",  //
           "wallet/l/0123456789abcde.json",        // 15 hex
           "wallet/l/0123456789abcdef0.json",      // 17 hex
           "wallet/l/0123456789abcdeg.json",       // not hex
           "wallet/x/0123456789abcdef.json",       // no such kind
           "wallet/l/x/0123456789abcdef.json",     // a directory component
           "wallet/l0123456789abcdef.json",        //
           "wallet/01/0123456789abcdef.dat",       // an asset
           "base/l/0123456789abcdef.json",         // outside the wallet
           "wallet",
           "",
       }) {
    EXPECT_FALSE(wallet::parseWalletManifestRelPath(bad, kind, id, sizeof(id))) << bad;
  }
  EXPECT_FALSE(wallet::parseWalletManifestRelPath(nullptr, kind, id, sizeof(id)));
  // A buffer that cannot hold an id is refused rather than overrun.
  char tiny[8];
  EXPECT_FALSE(wallet::parseWalletManifestRelPath("wallet/l/0123456789abcdef.json", kind, tiny, sizeof(tiny)));
}

// **Everything under the wallet directory is sealed or refused, never stored as
// it arrived.** The name gates cannot be the whole defence, because FAT gives
// one file more than one name: SdFat writes an 8.3 alias for any name that is
// not 8.3 and its open() matches a query spelled with that alias against the
// same directory entry, so `INDEX~1.JSO` IS `index.json` on the card and is not
// `index.json` to a name gate.
TEST(WalletManifestSeal, EverythingElseUnderTheWalletDirIsRefused) {
  // **What the receiver actually computes**, on the RELATIVE path, which is
  // what it has when it decides (review, 2026-11-27).
  const auto refused = [](const char* rel) {
    char id[wallet::kAssetIdBufBytes] = {0};
    char fileId[wallet::kFileIdBufBytes] = {0};
    wallet::ManifestKind kind = wallet::ManifestKind::Root;
    return wallet::relPathTouchesWalletDir(rel) && !wallet::parseWalletAssetRelPath(rel, id, sizeof(id)) &&
           !wallet::parseWalletManifestRelPath(rel, kind, fileId, sizeof(fileId));
  };

  // FAT's own alias for index.json. Writing here would replace the root with
  // no key and nothing but BLE range.
  EXPECT_TRUE(refused("wallet/INDEX~1.JSO"));
  // The device's own outputs. `index.bak` is the half-swap survivor, so junk
  // written over it destroys the only root a half-installed card has.
  EXPECT_TRUE(refused("wallet/index.bak"));
  EXPECT_TRUE(refused("wallet/index.enc"));
  EXPECT_TRUE(refused("wallet/index.enc.part"));
  EXPECT_TRUE(refused("wallet/INDEX.BAK"));
  EXPECT_TRUE(refused("wallet/l/0123456789abcdef.enc"));
  EXPECT_TRUE(refused("wallet/m/0123456789abcdef.enc.part"));
  // The pre-v3 names: no reader opens them, and the install deletes them.
  EXPECT_TRUE(refused("wallet/manifest.json"));
  EXPECT_TRUE(refused("wallet/manifest.enc"));
  // A sidecar: the format writes these for cleartext trees only and this
  // firmware never reads one, so a device that seals its own tree has no use
  // for them either.
  EXPECT_TRUE(refused("wallet/01/0123456789abcdef.rle"));
  EXPECT_TRUE(refused("wallet/anything"));
  // **A directory component is not the sender's to choose.** These passed the
  // old asset gate -- prefix plus `.dat`, nothing checked in between -- and the
  // directory creation that runs next turned the name into a directory the
  // firmware can never delete.
  EXPECT_TRUE(refused("wallet/index.bak/0123456789abcdef.dat"));
  EXPECT_TRUE(refused("wallet/index.enc/0123456789abcdef.dat"));
  EXPECT_TRUE(refused("wallet/l/0123456789abcdef.dat"));
  EXPECT_TRUE(refused("wallet/01/cd/0123456789abcdef.dat"));
  // A name that disagrees with its own shard was never written by this device.
  EXPECT_TRUE(refused("wallet/zz/0123456789abcdef.dat"));
  EXPECT_TRUE(refused("wallet/ff/0123456789abcdef.dat"));
  EXPECT_TRUE(refused("wallet/01/x.dat"));
  EXPECT_TRUE(refused("wallet/01/0123456789abcdefff.dat"));
  // The two manifest directories themselves.
  EXPECT_TRUE(refused("wallet/l"));
  EXPECT_TRUE(refused("wallet/m"));

  // And the legitimate shapes are not refused.
  EXPECT_FALSE(refused("wallet/index.json"));
  EXPECT_FALSE(refused("wallet/INDEX.JSON"));
  EXPECT_FALSE(refused("wallet/l/0123456789abcdef.json"));
  EXPECT_FALSE(refused("wallet/m/0123456789abcdef.json"));
  EXPECT_FALSE(refused("wallet/01/0123456789abcdef.dat"));
  // Nor is anything outside the directory -- a tile must still take the plain
  // path.
  EXPECT_FALSE(refused("base/13/4482/2789.tib"));
  EXPECT_FALSE(refused("walletish/index.bak"));
  // The directory node itself: a push of the bare path `wallet` would make a
  // regular file where the directory has to be, and the wallet could then never
  // exist on that card.
  EXPECT_TRUE(refused("wallet"));
  EXPECT_FALSE(wallet::relPathTouchesWalletDir(nullptr));
  EXPECT_FALSE(wallet::relPathTouchesWalletDir("wall"));
}

// **One file, one spelling.** Every wallet gate compares a path as a string,
// so all of them rest on this: if two different strings can open one directory
// entry, a gate can be walked around. Three spellings have already been found
// the hard way -- `.DAT` against a case-folding filesystem, FAT's `~1` short
// name, and a leading space SdFat strips -- and the first two were closed in
// the gates while this function, which is where the question actually lives,
// had no test at all.
TEST(WalletManifestSeal, PathSafetyRejectsEverySpellingOfOneName) {
  const auto safe = [](const char* p) { return maptransfer::relPathIsSafe(p, std::strlen(p)); };

  // What an honest sender writes.
  EXPECT_TRUE(safe("wallet/01/0123456789abcdef.dat"));
  EXPECT_TRUE(safe("wallet/index.json"));
  EXPECT_TRUE(safe("wallet/l/0123456789abcdef.json"));
  EXPECT_TRUE(safe("base/13/4482/2789.tib"));
  EXPECT_TRUE(safe("a..b.tib"));  // `..` inside a name is not the `..` component

  // Escape.
  EXPECT_FALSE(safe("../secrets"));
  EXPECT_FALSE(safe("wallet/../wallet/index.json"));
  EXPECT_FALSE(safe("/explorink/wallet/index.json"));  // absolute
  EXPECT_FALSE(safe("wallet/"));
  EXPECT_FALSE(safe("wallet//index.json"));
  EXPECT_FALSE(safe(""));

  // Aliasing: FAT trims trailing dots and spaces, and SdFat's parsePathName
  // skips leading spaces, so each of these opens the entry on its right.
  EXPECT_FALSE(safe("wallet/./index.json"));
  EXPECT_FALSE(safe("wallet/index.json."));
  EXPECT_FALSE(safe("wallet/index.json "));
  EXPECT_FALSE(safe(" wallet/index.json"));
  EXPECT_FALSE(safe("  wallet/01/0123456789abcdef.dat"));
  EXPECT_FALSE(safe("wallet/ 01/0123456789abcdef.dat"));
  EXPECT_FALSE(safe("wallet/ index.json"));

  // The length is the contract. A caller passing a prefix of a longer buffer
  // must be answered about the prefix, not about whatever follows it.
  EXPECT_TRUE(maptransfer::relPathIsSafe("wallet/index.json/../../etc", 17));
  EXPECT_FALSE(maptransfer::relPathIsSafe("wallet/index.json ", 18));
  EXPECT_FALSE(maptransfer::relPathIsSafe("ok/path/..xx", 10));

  // Charset: a backslash is an ordinary filename character to SdFat, so it
  // makes names that look like directories and are not; control bytes and
  // high-bit bytes are refused outright.
  EXPECT_FALSE(safe("wallet\\ab\\x.dat"));
  EXPECT_FALSE(safe("wallet/ab/\x01.dat"));
  EXPECT_FALSE(safe("wallet/ab/\x80.dat"));
}

// **The sender's spelling is a lookup key, not an address.** What makes a
// wallet write safe is no longer that the gate's normalisation matches SdFat's
// -- four rounds showed that is not a fixed point we can reach -- but that the
// card path is built here, out of sixteen validated hex characters and
// firmware constants. Whatever the request spelled, this is what gets opened.
TEST(WalletManifestSeal, AWalletRequestIsParsedAndTheCardPathIsRebuilt) {
  char id[wallet::kAssetIdBufBytes] = {0};
  char path[128] = {0};

  // The canonical request.
  ASSERT_TRUE(wallet::parseWalletAssetRelPath("wallet/ab/abcdef0123456789.dat", id, sizeof(id)));
  EXPECT_STREQ(id, "abcdef0123456789");
  ASSERT_TRUE(wallet::buildAssetPath(id, path, sizeof(path)));
  EXPECT_STREQ(path, "/explorink/wallet/ab/abcdef0123456789.dat");

  // Upper case in: the id is folded, so the path built is the one the read
  // path builds, not a second spelling of it on the card.
  char upper[wallet::kAssetIdBufBytes] = {0};
  ASSERT_TRUE(wallet::parseWalletAssetRelPath("WALLET/AB/ABCDEF0123456789.DAT", upper, sizeof(upper)));
  EXPECT_STREQ(upper, "abcdef0123456789");
  char upperPath[128] = {0};
  ASSERT_TRUE(wallet::buildAssetPath(upper, upperPath, sizeof(upperPath)));
  EXPECT_STREQ(upperPath, path);

  // **The shard is derived, never taken.** This is what makes a directory
  // component unspellable: there is nowhere in the request for one to go.
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("wallet/index.bak/abcdef0123456789.dat", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("wallet/ab/cd/abcdef0123456789.dat", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("wallet/zz/abcdef0123456789.dat", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("wallet/ab/gbcdef0123456789.dat", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("wallet/ab/abcdef0123456789.rle", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("wallet/abcdef0123456789.dat", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath("", id, sizeof(id)));
  EXPECT_FALSE(wallet::parseWalletAssetRelPath(nullptr, id, sizeof(id)));

  // The same for a manifest file: the kind picks the directory, the folded id
  // the name, and `.enc` is the firmware's, never the sender's `.json`.
  wallet::ManifestKind kind = wallet::ManifestKind::Root;
  char fileId[wallet::kFileIdBufBytes] = {0};
  ASSERT_TRUE(wallet::parseWalletManifestRelPath("WALLET/M/ABCDEF0123456789.JSON", kind, fileId, sizeof(fileId)));
  char filePath[128] = {0};
  ASSERT_TRUE(wallet::buildManifestFilePath(kind, fileId, filePath, sizeof(filePath)));
  EXPECT_STREQ(filePath, "/explorink/wallet/m/abcdef0123456789.enc");
  ASSERT_TRUE(wallet::parseWalletManifestRelPath("wallet/l/abcdef0123456789.json", kind, fileId, sizeof(fileId)));
  ASSERT_TRUE(wallet::buildManifestFilePath(kind, fileId, filePath, sizeof(filePath)));
  EXPECT_STREQ(filePath, "/explorink/wallet/l/abcdef0123456789.enc");
  // The root has no id and no such path: its name is a constant.
  EXPECT_FALSE(
      wallet::buildManifestFilePath(wallet::ManifestKind::Root, "abcdef0123456789", filePath, sizeof(filePath)));
  EXPECT_FALSE(
      wallet::buildManifestFilePath(wallet::ManifestKind::List, "ABCDEF0123456789", filePath, sizeof(filePath)))
      << "an unfolded id is not a card name";

  // Everything else under the wallet is refused rather than written, because
  // the parsers above are the only way to address anything there.
  EXPECT_TRUE(wallet::relPathTouchesWalletDir("wallet"));
  EXPECT_TRUE(wallet::relPathTouchesWalletDir("wallet/index.bak"));
  EXPECT_TRUE(wallet::relPathTouchesWalletDir("WALLET/INDEX~1.JSO"));
  EXPECT_FALSE(wallet::relPathTouchesWalletDir("base/13/4482/2789.tib"));
  EXPECT_FALSE(wallet::relPathTouchesWalletDir("walletish/x"));
  EXPECT_FALSE(wallet::relPathTouchesWalletDir(nullptr));
}

// A manifest file from anything but a sealed sync session is refused before the
// size, the lock or the name is looked at (MapTransferDecide.h,
// decideWalletGates). test/map_transfer covers the same ladder; this pins the
// one rung the v3 install path relies on: an unlocked wallet and a small,
// well-formed begin still say "not paired".
TEST(WalletManifestSeal, AManifestFileOutsideASealedSessionIsNotPaired) {
  maptransfer::WalletGateFacts f;
  f.target = maptransfer::BeginTarget::WalletManifest;
  f.walletUnlocked = true;
  f.havePanel = true;
  f.declaredTotal = 100;
  f.manifestCapBytes = static_cast<uint32_t>(wallet::kMaxManifestPlaintextBytes);
  f.sealedSession = false;
  const maptransfer::WalletGateDecision d = maptransfer::decideWalletGates(f);
  EXPECT_EQ(d.gate, maptransfer::WalletGate::NotPaired);
  EXPECT_STREQ(d.reason, "not paired");

  f.sealedSession = true;
  EXPECT_EQ(maptransfer::decideWalletGates(f).gate, maptransfer::WalletGate::None);
  f.declaredTotal = static_cast<uint32_t>(wallet::kMaxManifestPlaintextBytes) + 1;
  EXPECT_EQ(maptransfer::decideWalletGates(f).gate, maptransfer::WalletGate::ManifestTooBig);
}

// A board that cannot allocate what the check needs must not answer with a
// verdict about the data. `ERR not a manifest` is permanent -- a phone stops --
// and the likely failure here is a transient heap condition on a C3 that is
// already holding the whole file.
TEST(WalletManifestSeal, AnInspectionThatRanOutOfMemoryIsNotCalledMalformed) {
  const std::string json = kRoot;
  const SealRun run = sealFile(wallet::ManifestKind::Root, nullptr, json, 128, crcOf(json),
                               [](void*, wallet::ManifestKind, const char*, size_t, uint32_t&, bool& oom) {
                                 oom = true;
                                 return false;
                               });
  EXPECT_EQ(run.last, wallet::ManifestIngestStatus::NoMemory);
  EXPECT_STREQ(wallet::manifestIngestReason(run.last), "oom");
  EXPECT_TRUE(run.sealed.empty());

  // And a body that really is not a manifest file still says so.
  const SealRun bad = sealFile(wallet::ManifestKind::Root, nullptr, json, 128, crcOf(json),
                               [](void*, wallet::ManifestKind, const char*, size_t, uint32_t&, bool& oom) {
                                 oom = false;
                                 return false;
                               });
  EXPECT_EQ(bad.last, wallet::ManifestIngestStatus::NotJson);
}

// A callback the sealer cannot work without is a programming error, and a phone
// told "oom" retries a condition retrying cannot fix.
TEST(WalletManifestSeal, MissingCallbacksAreNotReportedAsOom) {
  wallet::ManifestIngest ingest;
  wallet::ManifestIngest::Callbacks cb;  // all null
  EXPECT_EQ(
      ingest.begin(wallet::ManifestKind::Root, nullptr, 100, 0, std::unique_ptr<uint8_t[]>(new uint8_t[512]), 512, cb),
      wallet::ManifestIngestStatus::NotWired);
  EXPECT_STREQ(wallet::manifestIngestReason(wallet::ManifestIngestStatus::NotWired), "sealer not wired");
}

// The install gives the card's memory back before it reads the file off the
// card. What is checked here is the single-threaded half of that: after the
// handover the sealer owns nothing, says so, and survives the calls the other
// task can still make on it. **The cross-task half -- that exactly one of two
// tasks gets the buffer -- is a scheduling property this test cannot reach**;
// what makes it true is that both callers go through
// MapTransferReceiver::takeManifestBuffer() under g_mux.
TEST(WalletManifestSeal, TakeBufferLeavesTheObjectSafeToTouch) {
  const std::string json = kRoot;
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);
  const size_t want = wallet::sealedManifestLen(json.size());
  ASSERT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, static_cast<uint32_t>(json.size()), crcOf(json),
                         std::unique_ptr<uint8_t[]>(new uint8_t[want]), want, cb),
            wallet::ManifestIngestStatus::Ok);
  ASSERT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(json.data()), json.size()),
            wallet::ManifestIngestStatus::Complete);
  ASSERT_NE(ingest.sealed(), nullptr);

  size_t taken = 0;
  std::unique_ptr<uint8_t[]> buffer = ingest.takeBuffer(taken);
  EXPECT_NE(buffer, nullptr);
  EXPECT_EQ(taken, want);
  // And a second taker gets nothing -- which is the whole mechanism.
  size_t again = 1234;
  EXPECT_EQ(ingest.takeBuffer(again), nullptr);
  EXPECT_EQ(again, 0u);
  EXPECT_EQ(ingest.sealed(), nullptr);
  EXPECT_EQ(ingest.sealedLen(), 0u);
  EXPECT_FALSE(ingest.active());
  // The calls another task can still make on it, after the memory is gone.
  ingest.reset();
  EXPECT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>("{"), 1), wallet::ManifestIngestStatus::NotActive);
}

// A reused instance must not inherit the previous transfer's state: the `{`
// refusal would be skipped, and the previous file's titles would still be in
// RAM.
TEST(WalletManifestSeal, BeginDropsThePreviousRunsBufferAndFlags) {
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);

  const std::string json = kRoot;
  const size_t want = wallet::sealedManifestLen(json.size());
  // The buffer is watched from outside, because the wipe is the half this test
  // could not see. The raw pointer stays valid: the sealer keeps the
  // allocation until the next begin() replaces it.
  auto watched = std::unique_ptr<uint8_t[]>(new uint8_t[want]);
  const uint8_t* buffer = watched.get();
  ASSERT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, static_cast<uint32_t>(json.size()), crcOf(json),
                         std::move(watched), want, cb),
            wallet::ManifestIngestStatus::Ok);
  // One chunk in -- `openingChecked_` is now set and the buffer holds the
  // file -- and then the transfer dies without a terminal feed().
  ASSERT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(json.data()), 40), wallet::ManifestIngestStatus::Ok);
  ASSERT_EQ(std::memcmp(buffer + wallet::kManifestEnvelopeLen, json.data(), 40), 0)
      << "the file should be in the buffer at this point";

  // The next transfer is not JSON, and the refusal has to land on its **first
  // chunk** -- long before the whole body has arrived, so the inspection at the
  // end cannot be what refused it. That is the only way this test fails when
  // `openingChecked_` is left stale: with the flag stale the first chunk is
  // accepted as Ok and the verdict waits for the last one.
  const std::string notJson = "MTIL not a list at all, and rather longer than one chunk of it";
  const size_t want2 = wallet::sealedManifestLen(notJson.size());
  ASSERT_EQ(ingest.begin(wallet::ManifestKind::Root, nullptr, static_cast<uint32_t>(notJson.size()), crcOf(notJson),
                         std::unique_ptr<uint8_t[]>(new uint8_t[want2]), want2, cb),
            wallet::ManifestIngestStatus::Ok);
  // **The previous run's bytes are gone, not merely unreachable.** begin()
  // wipes the old buffer before it drops it; without that the plaintext of the
  // last file sits in a freed heap block. A reviewer deleted that wipe and the
  // whole suite stayed green (2026-11-27), which is why this is asserted
  // against the bytes rather than implied by the test's name.
  for (size_t i = 0; i < 40; ++i) {
    ASSERT_EQ(buffer[wallet::kManifestEnvelopeLen + i], 0) << "byte " << i << " of the previous file survived";
  }
  EXPECT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(notJson.data()), 4), wallet::ManifestIngestStatus::NotJson);
}

// ---------------------------------------------------------------------------
// The reader's half: a tree this sealer wrote, opened by name
//
// Every case below starts from a tree that opens, so a refusal is the change
// the case made and nothing else.
// ---------------------------------------------------------------------------

TEST(WalletManifestSealedTree, ATreeTheDeviceSealedOpensEndToEnd) {
  const wallet::host::V3Tree tree = twoDocTree();
  TempDir dir;
  ASSERT_FALSE(dir.path.empty());
  ASSERT_TRUE(sealTreeTo(tree, dir.path));
  const ListAnswer list = listSealed(dir.path);
  ASSERT_TRUE(list.ok) << static_cast<int>(list.error);
  EXPECT_EQ(list.total, 2u);
  ASSERT_EQ(list.stored, 2);
  EXPECT_STREQ(list.items[0].title, "Passport");
  EXPECT_STREQ(list.items[1].title, "Licence");
  const PageAnswer second = lookupSealed(dir.path, 1);
  ASSERT_TRUE(second.ok);
  EXPECT_STREQ(second.page.assetId, "fedcba9876543210");

  // And verifyTree, the install's proof, agrees.
  wallet::host::TreeSource source;
  source.dir = dir.path;
  source.key = kKey;
  wallet::ManifestParser parser;
  char missing[wallet::kFileIdBufBytes];
  wallet::Error error = wallet::Error::None;
  EXPECT_TRUE(wallet::verifyTree(wallet::host::treeSource(source), parser, missing, error));
}

// **A file renamed to another file's name fails its tag**: the id in the AAD is
// the name asked for, not anything the file says. Done for both kinds, by
// swapping two siblings' names, so each file sits under a name that exists in
// the tree and is valid hex.
TEST(WalletManifestSealedTree, ASwappedListPageOrChunkFailsTheTag) {
  const wallet::host::V3Tree tree = twoDocTree();
  for (const char* dirName : {"l", "m"}) {
    TempDir dir;
    ASSERT_TRUE(sealTreeTo(tree, dir.path));
    const std::vector<std::string>& ids = dirName[0] == 'l' ? tree.lists : tree.chunks;
    const std::string a = dir.path + "/" + dirName + "/" + ids[0] + ".enc";
    const std::string b = dir.path + "/" + dirName + "/" + ids[1] + ".enc";
    const std::string t = dir.path + "/swap";
    ASSERT_EQ(std::rename(a.c_str(), t.c_str()), 0);
    ASSERT_EQ(std::rename(b.c_str(), a.c_str()), 0);
    ASSERT_EQ(std::rename(t.c_str(), b.c_str()), 0);
    const PageAnswer first = lookupSealed(dir.path, 0);
    EXPECT_FALSE(first.ok) << dirName;
    EXPECT_EQ(first.error, wallet::Error::ManifestAuth) << dirName;
  }
}

// **A file of the wrong kind with a valid tag for its OWN header still fails.**
// A chunk sealed as a chunk, under the name a list page would have, then placed
// in `l/`: the kind byte is refused by the structural parse, and when the kind
// byte is forged to say "list page" the tag fails, because the reader built the
// AAD from the kind it expected.
TEST(WalletManifestSealedTree, AFileOfTheWrongKindFailsEvenWithAValidTag) {
  const wallet::host::V3Tree tree = twoDocTree();
  TempDir dir;
  ASSERT_TRUE(sealTreeTo(tree, dir.path));
  // Item 0's list page replaced by item 0's list page bytes sealed as a CHUNK
  // under the list page's own id. The body hashes to the name, so only the kind
  // is wrong.
  const std::string listId = tree.lists[0];
  const std::string& body = tree.files.at("l/" + listId);
  uint8_t raw[wallet::kManifestFileIdLen];
  hexId(listId, raw);
  NonceSource nonces;
  wallet::ManifestIngest ingest;
  // The chunk inspection accepts a list page's JSON (it finds no `pages`), so
  // the device's own sealer is what writes this file -- no hand-built seal.
  const wallet::ManifestIngest::Callbacks cb = callbacks(nonces);
  const size_t want = wallet::sealedManifestLen(body.size());
  ASSERT_EQ(ingest.begin(wallet::ManifestKind::Chunk, raw, static_cast<uint32_t>(body.size()), crcOf(body),
                         std::unique_ptr<uint8_t[]>(new uint8_t[want]), want, cb),
            wallet::ManifestIngestStatus::Ok);
  ASSERT_EQ(ingest.feed(reinterpret_cast<const uint8_t*>(body.data()), body.size()),
            wallet::ManifestIngestStatus::Complete);
  std::vector<uint8_t> asChunk(ingest.sealed(), ingest.sealed() + ingest.sealedLen());
  ASSERT_EQ(openSealed(asChunk, wallet::ManifestKind::Chunk, raw), body) << "valid for its own header";

  const std::string path = dir.path + "/l/" + listId + ".enc";
  ASSERT_TRUE(writeBytes(path, asChunk));
  PageAnswer a = lookupSealed(dir.path, 0);
  EXPECT_FALSE(a.ok);
  EXPECT_EQ(a.error, wallet::Error::ManifestAuth) << "kind byte 3 under l/";

  std::vector<uint8_t> forged = asChunk;
  forged[4] = static_cast<uint8_t>(wallet::ManifestKind::List);
  wallet::ManifestEnvelope envelope;
  ASSERT_TRUE(wallet::parseManifestEnvelope(forged.data(), forged.size(), wallet::ManifestKind::List, envelope))
      << "the forged header passes the structural check; only the AAD can refuse it";
  ASSERT_TRUE(writeBytes(path, forged));
  a = lookupSealed(dir.path, 0);
  EXPECT_FALSE(a.ok);
  EXPECT_EQ(a.error, wallet::Error::ManifestAuth) << "kind byte forged to 2";

  // And the same both ways: a list page copied into m/ under a chunk's name.
  TempDir dir2;
  ASSERT_TRUE(sealTreeTo(tree, dir2.path));
  const std::vector<uint8_t> list = readBytes(dir2.path + "/l/" + listId + ".enc");
  ASSERT_FALSE(list.empty());
  ASSERT_TRUE(writeBytes(dir2.path + "/m/" + tree.chunks[0] + ".enc", list));
  EXPECT_EQ(lookupSealed(dir2.path, 0).error, wallet::Error::ManifestAuth);
}

// A card carrying another wallet's files -- another board's K -- opens nothing.
TEST(WalletManifestSealedTree, AFileFromAnotherWalletKeyFails) {
  const wallet::host::V3Tree tree = twoDocTree();
  TempDir mine;
  TempDir theirs;
  ASSERT_TRUE(sealTreeTo(tree, mine.path, kKey));
  ASSERT_TRUE(sealTreeTo(tree, theirs.path, kOtherKey));
  // Their chunk, under its own correct name, in my tree.
  const std::string rel = "/m/" + tree.chunks[0] + ".enc";
  ASSERT_TRUE(writeBytes(mine.path + rel, readBytes(theirs.path + rel)));
  const PageAnswer a = lookupSealed(mine.path, 0);
  EXPECT_FALSE(a.ok);
  EXPECT_EQ(a.error, wallet::Error::ManifestAuth);
  // The sibling document, untouched, still opens: one bad file is one bad file.
  EXPECT_TRUE(lookupSealed(mine.path, 1).ok);
  // And their whole tree under my key does not even list.
  EXPECT_FALSE(listSealed(theirs.path, kKey).ok);
}

// A truncated file is refused by its shape before anything is decrypted; with
// the length field forged to match, by the tag.
TEST(WalletManifestSealedTree, ATruncatedFileFails) {
  const wallet::host::V3Tree tree = twoDocTree();
  TempDir dir;
  ASSERT_TRUE(sealTreeTo(tree, dir.path));
  const std::string path = dir.path + "/m/" + tree.chunks[0] + ".enc";
  const std::vector<uint8_t> whole = readBytes(path);
  ASSERT_GT(whole.size(), wallet::kManifestEnvelopeLen + wallet::kGcmTagLen + 1);

  std::vector<uint8_t> shorter(whole.begin(), whole.end() - 1);
  ASSERT_TRUE(writeBytes(path, shorter));
  EXPECT_EQ(lookupSealed(dir.path, 0).error, wallet::Error::ManifestAuth);

  wallet::writeLe32(shorter.data() + 18, wallet::readLe32(shorter.data() + 18) - 1);
  wallet::ManifestEnvelope envelope;
  ASSERT_TRUE(wallet::parseManifestEnvelope(shorter.data(), shorter.size(), wallet::ManifestKind::Chunk, envelope));
  ASSERT_TRUE(writeBytes(path, shorter));
  EXPECT_EQ(lookupSealed(dir.path, 0).error, wallet::Error::ManifestAuth);

  // Down to the header alone.
  std::vector<uint8_t> stub(whole.begin(), whole.begin() + wallet::kManifestEnvelopeLen);
  ASSERT_TRUE(writeBytes(path, stub));
  EXPECT_EQ(lookupSealed(dir.path, 0).error, wallet::Error::ManifestAuth);
}

// **A body that authenticates and does not hash to its own name is refused.**
// The device sealer never writes one (ABodyThatDoesNotHashToItsNameIsRefused),
// so this one is sealed by hand: a writer that skipped the check -- or a phone
// with the device's key, which no phone has -- is what the reader's check is
// for. The tag verifies; only the hash can refuse it.
TEST(WalletManifestSealedTree, APlaintextThatDoesNotHashToItsNameFails) {
  const wallet::host::V3Tree tree = twoDocTree();
  TempDir dir;
  ASSERT_TRUE(sealTreeTo(tree, dir.path));
  const std::string victim = tree.chunks[0];
  // Chunk 1's body, sealed with a valid tag under chunk 0's name.
  const std::string& body = tree.files.at("m/" + tree.chunks[1]);
  uint8_t raw[wallet::kManifestFileIdLen];
  hexId(victim, raw);
  std::vector<uint8_t> file(wallet::sealedManifestLen(body.size()));
  uint8_t nonce[wallet::kGcmNonceLen] = {9};
  ASSERT_TRUE(wallet::buildManifestEnvelope(wallet::ManifestKind::Chunk, nonce, static_cast<uint32_t>(body.size()), 0,
                                            file.data(), file.size()));
  uint8_t aad[wallet::kManifestAadLen];
  wallet::buildManifestAad(file.data(), raw, aad);
  ASSERT_TRUE(wallet::host::gcmEncrypt(kKey, nonce, wallet::kGcmNonceLen, reinterpret_cast<const uint8_t*>(body.data()),
                                       body.size(), file.data() + wallet::kManifestEnvelopeLen,
                                       file.data() + wallet::kManifestEnvelopeLen + body.size(), wallet::kGcmTagLen,
                                       aad, sizeof(aad)));
  ASSERT_EQ(openSealed(file, wallet::ManifestKind::Chunk, raw), body) << "the tag is valid";
  ASSERT_TRUE(writeBytes(dir.path + "/m/" + victim + ".enc", file));
  const PageAnswer a = lookupSealed(dir.path, 0);
  EXPECT_FALSE(a.ok);
  EXPECT_EQ(a.error, wallet::Error::ManifestAuth);
}

}  // namespace

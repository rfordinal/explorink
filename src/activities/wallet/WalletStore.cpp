#include "WalletStore.h"

#include <GfxRenderer.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Logging.h>
#include <Memory.h>

#include <algorithm>
#include <cstring>

#include "WalletCryptoDevice.h"
#include "WalletPayloadVerify.h"
#include "WalletSha256.h"

namespace wallet {

namespace {

constexpr const char* kLogTag = "WALLET";
// verifyPagePayload()'s scratch: the size it asks for, and the floor it settles
// for on a fragmented heap before refusing.
constexpr size_t kVerifyChunkBytes = 4096;
constexpr size_t kVerifyChunkMinBytes = 512;
// The manifest is read in small bites so nothing on this path scales with its
// size. 256 bytes is the same bite HalStorage::readFileToStream() defaults to.
constexpr size_t kFeedChunk = 256;

// A list page or chunk the card should hold and does not reads as this, not as
// "no wallet": the root said it would be there (WalletManifestReader.h).
Error missingFileError(const ManifestKind kind) {
  return kind == ManifestKind::Root ? Error::NoManifest : Error::ManifestPartMissing;
}

}  // namespace

// One clock for every caller, not one per loop (T-2127). A root install runs
// verifyTreeAt, then sweep() reads the live tree and the whole backup tree,
// then the unsealed walk -- all inside the NimBLE host task's write callback,
// and only the walk used to yield. On T5 S3 Pro A, 2026-12-02, the 5 s task
// watchdog (it watches the idle task) reset the board right after a root went
// in over a card whose backup was a 50-document wallet
// (docs/crashes/2026-12-02-t5s3pro-a-v3-root-install in the parent repo). That
// the unyielding install was the long part is read off the code, not measured. A clock per loop would also restart at every loop, so a long run of
// short loops never yields at all.
//
// Not synchronised: two tasks racing on a uint32_t can only make a yield come
// early or late, never skip the delay for good.
namespace {
uint32_t g_lastYieldMs = 0;
}  // namespace

void yieldIfDue() {
  const uint32_t now = millis();
  if (now - g_lastYieldMs < 100) return;
  g_lastYieldMs = now;
  vTaskDelay(1);
}

namespace {

// Opens one sealed v3 file, authenticates it and feeds its plaintext to the
// parser. The **one** reader of manifest files on this device: the browse path,
// the install's pre-check and the sweep all come through here, so "readable"
// means one thing (T-2096 made that rule, T-2124 kept it).
//
// **The whole file is in RAM before a byte of it is parsed.** GCM authenticates
// only once it has seen everything, and parsing unauthenticated JSON is the
// mistake this design exists to avoid, so there is no streaming path here and
// there must not be one. The size is capped at 8 KB rather than trusted, and the
// buffer is one allocation used twice: ciphertext in, plaintext out in place
// (mbedtls refuses only a partial overlap, gcm.c).
//
// **The AAD is built from what the caller asked for**: the kind from which
// directory it named, the id from the file name. A file renamed to another's
// name, or a list page copied into m/, fails the tag
// (WalletCrypto.h, buildManifestAad).
bool feedSealedFile(const char* path, const ManifestKind kind, const char* idHex, ManifestParser& parser,
                    Error& error) {
  // Every tree walk reads its files through here: the install's verify, the
  // sweep's live and backup trees, the unsealed walk (yieldIfDue, T-2127).
  yieldIfDue();
  uint8_t rawId[kManifestFileIdLen] = {0};
  if (kind != ManifestKind::Root && !parseManifestFileId(idHex, rawId)) {
    error = Error::ManifestUnreadable;
    return false;
  }
  if (!Storage.exists(path)) {
    error = missingFileError(kind);
    return false;
  }
  HalFile file;
  if (!Storage.openFileForRead(kLogTag, path, file)) {
    error = missingFileError(kind);
    return false;
  }
  const size_t fileSize = static_cast<size_t>(file.size());
  if (fileSize > kMaxSealedManifestFileBytes) {
    LOG_ERR(kLogTag, "%s is %u bytes, cap is %u", path, static_cast<unsigned>(fileSize),
            static_cast<unsigned>(kMaxSealedManifestFileBytes));
    error = Error::ManifestTooBig;
    return false;
  }
  if (fileSize < kManifestEnvelopeLen + kGcmTagLen) {
    error = Error::ManifestAuth;
    return false;
  }
  // A hint only, so a locked wallet costs no allocation and no read. The key
  // itself is borrowed below, after the read, right before the decrypt.
  if (!Session::instance().hasKey()) {
    error = Error::Locked;
    return false;
  }

  auto buffer = makeUniqueNoThrow<uint8_t[]>(fileSize);
  if (!buffer) {
    // The cap is what turns this from an OOM into a message, but the allocation
    // can still fail below the cap when BLE holds the big blocks.
    LOG_ERR(kLogTag, "OOM: %u bytes for %s", static_cast<unsigned>(fileSize), path);
    error = Error::ManifestTooBig;
    return false;
  }
  const int got = file.read(buffer.get(), fileSize);
  file.close();
  if (got != static_cast<int>(fileSize)) {
    LOG_ERR(kLogTag, "short read %d of %u from %s", got, static_cast<unsigned>(fileSize), path);
    // Unreadable, not ManifestAuth: the card did not hand the bytes over, which
    // says nothing about whether they are genuine -- and the sweep forgets a
    // backup only on an auth failure (sweepMayDropBackup). The install still
    // treats it as this file's fault, so the phone resends and the file is
    // replaced (manifestFileAtFault). Not ShortRead: that is an asset's message
    // on the panel ("page file is damaged").
    error = Error::ManifestUnreadable;
    return false;
  }

  ManifestEnvelope envelope;
  if (!parseManifestEnvelope(buffer.get(), fileSize, kind, envelope)) {
    LOG_ERR(kLogTag, "%s is not a v3 file of kind %u, or its lengths disagree", path, static_cast<unsigned>(kind));
    error = Error::ManifestAuth;
    return false;
  }
  uint8_t aad[kManifestAadLen];
  buildManifestAad(buffer.get(), kind == ManifestKind::Root ? nullptr : rawId, aad);
  uint8_t* cipher = buffer.get() + envelope.ciphertextOffset;
  // **Borrowed here, after the SD read, and for the decrypt alone.** On a C3 a
  // panic copies 1 KB of the faulting task's stack to the card in the clear
  // (lib/hal/HalSystem.cpp, checkPanic), and a destructor does not run on a
  // panic (security review, 2026-11-28).
  GcmResult decrypted = GcmResult::Failed;
  {
    const KeyCopy key(Session::instance());
    if (!key) {
      error = Error::Locked;
      return false;
    }
    decrypted = gcmDecryptInPlace(key.bytes(), envelope.nonce, kGcmNonceLen, aad, sizeof(aad),
                                  buffer.get() + envelope.tagOffset, kGcmTagLen, cipher, envelope.ciphertextLen);
  }
  if (decrypted != GcmResult::Ok) {
    // **Two different messages, because these are two different facts.** A tag
    // mismatch is wrong key, wrong name or an altered file. Anything else is the
    // primitive refusing -- on this chip almost always the AES DMA driver out of
    // memory, which must not read as "somebody changed your wallet"
    // (WalletCryptoDevice.h, GcmResult). Wiped either way: a primitive that
    // failed part-way may have left plaintext behind.
    secureWipe(buffer.get(), fileSize);
    error = decrypted == GcmResult::AuthFailed ? Error::ManifestAuth : Error::ManifestTooBig;
    return false;
  }

  // A list page or chunk must hash to its own name. The tag proved the device
  // sealed these bytes under this name; this proves the name is what the root
  // and the list pages mean by it, so an old chunk can never stand in for a new
  // one (parent repo docs/wallet-format.md, section 11).
  if (kind != ManifestKind::Root) {
    // Heap, not stack: this runs on the NimBLE host task during a root's install,
    // whose 5 KB stack this walk once overflowed (WalletManifestReader.cpp, the
    // IdWindow note).
    auto hash = makeUniqueNoThrow<Sha256>();
    if (!hash) {
      secureWipe(buffer.get(), fileSize);
      error = Error::ManifestTooBig;
      return false;
    }
    hash->update(cipher, envelope.ciphertextLen);
    uint8_t digest[kSha256Bytes];
    hash->finish(digest);
    const bool same = std::memcmp(digest, rawId, kManifestFileIdLen) == 0;
    secureWipe(digest, sizeof(digest));
    if (!same) {
      LOG_ERR(kLogTag, "%s does not hash to its name", path);
      secureWipe(buffer.get(), fileSize);
      error = Error::ManifestAuth;
      return false;
    }
  }

  // Only now, with the tag and the name verified, does the JSON exist as far as
  // this code is concerned. Fed in small bites so the parser sees no difference
  // between files.
  for (size_t at = 0; at < envelope.ciphertextLen && !parser.hasError(); at += kFeedChunk) {
    const size_t take = (at + kFeedChunk <= envelope.ciphertextLen) ? kFeedChunk : envelope.ciphertextLen - at;
    parser.feed(reinterpret_cast<const char*>(cipher + at), take);
  }
  // The plaintext held titles; it does not get to sit in a freed heap block.
  secureWipe(buffer.get(), fileSize);
  error = Error::None;
  return true;
}

// True while the list on screen came from `index.bak` rather than `index.enc`.
// Exactly one thing sets it (the browse read) and one thing asks (the browse
// screen's status line).
bool g_usingBackup = false;

// Which root the card's wallet is read from.
//
// **`index.bak` is the half-swap survivor, and that is its whole job.** A rename
// cannot be atomic on FAT, so an install is two renames and a power cut between
// them leaves no `index.enc`. Reading the backup turns that from "the wallet is
// empty" into "here is the list you had". It is a fallback and never a
// preference: `index.enc` wins whenever it exists. The backup's list pages and
// chunks are kept by the sweep for exactly this (T-2124, "Install and sweep").
const char* rootPath(bool* usingBackup) {
  if (usingBackup != nullptr) *usingBackup = false;
  if (Storage.exists(kWalletIndexPath)) return kWalletIndexPath;
  if (Storage.exists(kWalletIndexBakPath)) {
    LOG_ERR(kLogTag, "index.enc is missing; reading index.bak -- an install was interrupted");
    if (usingBackup != nullptr) *usingBackup = true;
    return kWalletIndexBakPath;
  }
  return nullptr;
}

// The card as a ManifestSource. `root` pins which root file is read -- the live
// one by default, or an install's `.part` being proved before it is swapped in.
struct CardSourceCtx {
  const char* root = nullptr;
  bool fromBackup = false;
};

bool cardFeed(void* ctx, const ManifestKind kind, const char* id, ManifestParser& parser, Error& error) {
  auto* card = static_cast<CardSourceCtx*>(ctx);
  if (kind == ManifestKind::Root) {
    const char* path = card->root;
    if (path == nullptr) path = rootPath(&card->fromBackup);
    if (path == nullptr) {
      error = cardHoldsOldWallet() ? Error::OldFormat : Error::NoManifest;
      return false;
    }
    return feedSealedFile(path, kind, nullptr, parser, error);
  }
  char path[64];
  if (!buildManifestFilePath(kind, id, path, sizeof(path))) {
    error = Error::ManifestUnreadable;
    return false;
  }
  return feedSealedFile(path, kind, id, parser, error);
}

// Which chunk holds the page the viewer has open, so a tile step opens one file
// instead of three. Keyed on the root's 26-byte header: its nonce is drawn fresh
// by the device on every seal, so an identical header is the identical root and
// any install, backup fallback or swap changes it. The header is read in the
// clear (26 bytes, no key); the chunk itself is still authenticated against the
// id this cache remembers.
struct PageCache {
  bool valid = false;
  uint8_t rootHeader[kManifestEnvelopeLen] = {0};
  uint32_t item = 0;
  uint16_t page = 0;
  EntryLookup entry;
};
PageCache g_pageCache;

bool readRootHeader(uint8_t out[kManifestEnvelopeLen]) {
  const char* path = rootPath(nullptr);
  if (path == nullptr) return false;
  HalFile file;
  if (!Storage.openFileForRead(kLogTag, path, file)) return false;
  return file.read(out, kManifestEnvelopeLen) == static_cast<int>(kManifestEnvelopeLen);
}

}  // namespace

const char* errorText(const Error error) {
  switch (error) {
    case Error::None:
      return "";
    case Error::NoManifest:
      return tr(STR_WALLET_NO_MANIFEST);
    case Error::ManifestUnreadable:
      return tr(STR_WALLET_BAD_MANIFEST);
    case Error::OldFormat:
      return tr(STR_WALLET_OLD_FORMAT);
    case Error::ManifestPartMissing:
      return tr(STR_WALLET_PART_MISSING);
    case Error::ManifestVersion:
      return tr(STR_WALLET_VERSION);
    case Error::NoItems:
      return tr(STR_WALLET_EMPTY);
    case Error::PanelMismatch:
      // The screen names both geometries itself; this is only the fallback.
      return tr(STR_WALLET_PANEL_OTHER);
    case Error::NoAsset:
    case Error::NotInManifest:
      return tr(STR_WALLET_ASSET_MISSING);
    case Error::BadAsset:
    case Error::ShortRead:
      return tr(STR_WALLET_ASSET_BAD);
    case Error::AssetEncrypted:
      return tr(STR_WALLET_ASSET_ENCRYPTED);
    case Error::AssetWrongSize:
      return tr(STR_WALLET_ASSET_SIZE);
    case Error::NoFrameBuffer:
      return tr(STR_WALLET_ASSET_BUSY);
    case Error::Locked:
      return tr(STR_WALLET_LOCKED);
    case Error::ManifestTooBig:
      return tr(STR_WALLET_TOO_BIG);
    case Error::ManifestAuth:
      return tr(STR_WALLET_BAD_KEY);
    case Error::AssetDecrypt:
      return tr(STR_WALLET_ASSET_DECRYPT);
    case Error::AssetNotSealed:
      // Under forty characters, the limit the list status line paid five
      // screenshots for (WalletActivity.cpp, the broken-files line). No
      // "page" in it: the code screen shows the same line for a code.
      return tr(STR_WALLET_ASSET_NOT_SEALED);
    case Error::NoMemory:
      return tr(STR_WALLET_NO_MEMORY);
    case Error::NoCodes:
      return tr(STR_WALLET_CODE_NONE);
    case Error::CodeNotACode:
      return tr(STR_WALLET_CODE_BAD);
    case Error::CodeHashMismatch:
      return tr(STR_WALLET_CODE_BAD_HASH);
    case Error::CodeUnmarked:
      return tr(STR_WALLET_CODE_UNMARKED);
  }
  return "";
}

bool treeIsEncrypted() {
  // The backup counts: a card whose install was cut between the two renames
  // still holds a wallet (rootPath()).
  return Storage.exists(kWalletIndexPath) || Storage.exists(kWalletIndexBakPath);
}

bool cardHoldsOldWallet() {
  // Every pre-v3 name, sealed or not. No reader opens them any more (T-2124,
  // decision 1); this exists so the panel says "send it again" instead of
  // "empty" about a card that holds documents in the old format.
  return Storage.exists("/explorink/wallet/manifest.enc") || Storage.exists("/explorink/wallet/manifest.bak") ||
         Storage.exists("/explorink/wallet/manifest.json");
}

bool readingBackupManifest() { return g_usingBackup; }

static ManifestSource cardSource(CardSourceCtx& ctx) {
  ManifestSource src;
  src.ctx = &ctx;
  src.feed = cardFeed;
  return src;
}

bool verifyTreeAt(const char* rootFile, char missingId[kFileIdBufBytes], Error& error) {
  error = Error::None;
  missingId[0] = '\0';
  auto parser = makeUniqueNoThrow<ManifestParser>();
  if (!parser) {
    // ManifestTooBig, not ManifestUnreadable: a heap failure on this board maps to
    // `ERR oom`, and a phone told "unreadable" re-sends the same bytes for ever.
    LOG_ERR(kLogTag, "OOM: manifest parser");
    error = Error::ManifestTooBig;
    return false;
  }
  CardSourceCtx ctx;
  ctx.root = rootFile;
  // A root naming no documents is accepted: it is what a rider who deleted their
  // last document syncs, and refusing it would leave the device showing a list
  // the phone no longer has.
  return verifyTree(cardSource(ctx), *parser, missingId, error);
}

bool verifySealedFileAt(const char* path, const ManifestKind kind, const char* idHex, Error& error) {
  error = Error::None;
  auto parser = makeUniqueNoThrow<ManifestParser>();
  if (!parser) {
    LOG_ERR(kLogTag, "OOM: manifest parser");
    error = Error::ManifestTooBig;
    return false;
  }
  // A walk with nothing wanted: the file is authenticated, hashed and parsed
  // whole, and no answer is kept.
  if (kind == ManifestKind::List) {
    parser->beginListItems(nullptr, 0, 0);
  } else {
    parser->beginChunkPage("", 0, Level::Fit, 0, 0);
  }
  if (!feedSealedFile(path, kind, idHex, *parser, error)) return false;
  if (parser->hasError()) {
    error = Error::ManifestUnreadable;
    return false;
  }
  return true;
}

bool forEachReachableAt(const char* rootFile, const RefSink visit, Error& error, bool* rootFailed) {
  error = Error::None;
  auto parser = makeUniqueNoThrow<ManifestParser>();
  if (!parser) {
    LOG_ERR(kLogTag, "OOM: manifest parser");
    error = Error::ManifestTooBig;
    return false;
  }
  CardSourceCtx ctx;
  ctx.root = rootFile;
  return forEachReachable(cardSource(ctx), *parser, visit, error, rootFailed);
}

void countCardAssets(uint16_t& assets, uint16_t& codes) {
  assets = 0;
  codes = 0;
  HalFile root;
  if (!Storage.openFileForRead(kLogTag, kWalletDir, root)) return;
  if (!root.isDirectory()) return;
  char nameBuf[64] = {0};
  for (auto shard = root.openNextFile(); shard; shard = root.openNextFile()) {
    if (!shard.isDirectory()) continue;
    for (auto entry = shard.openNextFile(); entry; entry = shard.openNextFile()) {
      if (entry.isDirectory()) continue;
      if (!entry.getName(nameBuf, sizeof(nameBuf))) continue;
      const size_t len = std::strlen(nameBuf);
      if (len < 5 || std::strcmp(nameBuf + len - 4, ".dat") != 0) continue;
      uint8_t head[kAssetHeaderMaxBytes] = {0};
      size_t headLen = 0;
      if (!readAssetHeaderBytes(entry, head, headLen)) continue;
      AssetHeader header;
      if (!parseAssetHeader(head, headLen, header)) continue;
      // "Your documents are still on the card" is the claim this count backs.
      // An EWA1 file is not one of them: no reader on this device draws it
      // (WalletAsset.h, assetMayRestOnCard).
      if (!assetMayRestOnCard(header)) continue;
      if (assets < 0xFFFF) ++assets;
      if (header.assetType == AssetType::MachineCode && codes < 0xFFFF) ++codes;
    }
  }
  LOG_INF(kLogTag, "card holds %u assets (%u codes) by header scan", static_cast<unsigned>(assets),
          static_cast<unsigned>(codes));
}

namespace {

// "<16 hex><suffix>" -> the 16 hex, or false.
bool idFromName(const char* name, const char* suffix, char out[kAssetIdBufBytes]) {
  const size_t len = std::strlen(name);
  const size_t sufLen = std::strlen(suffix);
  if (len != kAssetIdLen + sufLen || std::strcmp(name + kAssetIdLen, suffix) != 0) return false;
  std::memcpy(out, name, kAssetIdLen);
  out[kAssetIdLen] = '\0';
  return isValidAssetId(out);
}

// The ids one chunk names, collected while it is parsed and checked after:
// opening a file from inside the parser's callback would stack an SD open on
// top of the JSON parser on the NimBLE host task, whose margin is ~1.5 kB on a
// C3 (T-2124 stack review). Raw 8-byte ids; 256 is more than an 8 KB chunk can
// name (an asset entry is over 30 bytes of JSON).
constexpr size_t kNamedPerChunk = 256;

struct NamedIds {
  uint8_t (*ids)[kAssetIdLen / 2] = nullptr;
  size_t count = 0;
  bool overflowed = false;
};

void collectNamedAsset(void* ctx, const char* assetId) {
  auto* named = static_cast<NamedIds*>(ctx);
  if (named->count >= kNamedPerChunk) {
    named->overflowed = true;
    return;
  }
  uint8_t* raw = named->ids[named->count];
  for (size_t i = 0; i < kAssetIdLen / 2; ++i) {
    raw[i] = static_cast<uint8_t>((hexNibble(assetId[2 * i]) << 4) | hexNibble(assetId[2 * i + 1]));
  }
  ++named->count;
}

void checkNamedAsset(UnsealedScan& scan, const uint8_t raw[kAssetIdLen / 2]) {
  static constexpr char kHex[] = "0123456789abcdef";
  char assetId[kAssetIdBufBytes];
  for (size_t i = 0; i < kAssetIdLen / 2; ++i) {
    assetId[2 * i] = kHex[raw[i] >> 4];
    assetId[2 * i + 1] = kHex[raw[i] & 0x0F];
  }
  assetId[kAssetIdLen] = '\0';
  ++scan.named;
  char path[64];
  if (!buildAssetPath(assetId, path, sizeof(path))) return;
  HalFile file;
  const bool present = Storage.exists(path) && Storage.openFileForRead(kLogTag, path, file);
  uint8_t head[kAssetHeaderMaxBytes] = {0};
  size_t headLen = 0;
  if (present) {
    ++scan.opened;
    if (!readAssetHeaderBytes(file, head, headLen)) headLen = 0;
  }
  if (noteNamedAsset(scan.filter, assetId, present, head, headLen)) ++scan.needResend;
}

}  // namespace

bool cardUnsealedFilter(UnsealedScan& scan) {
  scan = UnsealedScan{};

  // The chunk names first, copied out: a chunk is fed with no directory
  // iterator open behind it.
  size_t count = 0;
  {
    HalFile dir;
    if (!Storage.openFileForRead(kLogTag, kWalletChunkDir, dir) || !dir.isDirectory()) return false;
    char name[40] = {0};
    char id[kAssetIdBufBytes];
    for (auto entry = dir.openNextFile(); entry; entry = dir.openNextFile()) {
      if (!entry.isDirectory() && entry.getName(name, sizeof(name)) && idFromName(name, ".enc", id)) ++count;
    }
  }
  if (count == 0) return false;
  auto chunkIds = makeUniqueNoThrow<char[]>(count * kAssetIdBufBytes);
  auto namedIds = makeUniqueNoThrow<uint8_t[]>(kNamedPerChunk * (kAssetIdLen / 2));
  auto parser = makeUniqueNoThrow<ManifestParser>();
  if (!chunkIds || !namedIds || !parser) {
    LOG_ERR(kLogTag, "OOM: unsealed walk over %u chunks", static_cast<unsigned>(count));
    scan.walkIncomplete = true;
    return false;
  }
  size_t listed = 0;
  {
    HalFile dir;
    if (!Storage.openFileForRead(kLogTag, kWalletChunkDir, dir) || !dir.isDirectory()) return false;
    char name[40] = {0};
    for (auto entry = dir.openNextFile(); entry && listed < count; entry = dir.openNextFile()) {
      if (entry.isDirectory() || !entry.getName(name, sizeof(name))) continue;
      if (idFromName(name, ".enc", chunkIds.get() + listed * kAssetIdBufBytes)) ++listed;
    }
  }
  NamedIds named;
  named.ids = reinterpret_cast<uint8_t (*)[kAssetIdLen / 2]>(namedIds.get());
  for (size_t i = 0; i < listed; ++i) {
    const char* id = chunkIds.get() + i * kAssetIdBufBytes;
    char path[64];
    Error error = Error::None;
    named.count = 0;
    named.overflowed = false;
    parser->beginChunkAssets(AssetIdSink{&named, collectNamedAsset});
    ++scan.chunks;
    if (!buildManifestFilePath(ManifestKind::Chunk, id, path, sizeof(path)) ||
        !feedSealedFile(path, ManifestKind::Chunk, id, *parser, error) || parser->hasError() || named.overflowed) {
      scan.walkIncomplete = true;
    }
    for (size_t n = 0; n < named.count; ++n) {
      checkNamedAsset(scan, named.ids[n]);
      yieldIfDue();
    }
    yieldIfDue();
  }
  return scan.filter.any();
}

bool readCardWalletVersion(uint32_t& out) {
  out = 0;
  // Only the root's cleartext header: 26 bytes, no key. This is what lets a
  // locked device answer "which version do I hold" so the phone can compute
  // pending work without a PIN (brief 23-26, 54). The same chooser as the read
  // path, so a card whose install was cut in half still answers.
  uint8_t head[kManifestEnvelopeLen] = {0};
  if (!readRootHeader(head)) return false;
  if (std::memcmp(head, kManifestMagic, sizeof(kManifestMagic)) != 0) return false;
  if (head[4] != static_cast<uint8_t>(ManifestKind::Root)) return false;
  out = readLe32(head + 22);
  return true;
}

PanelGeometry livePanel(const GfxRenderer& renderer) {
  PanelGeometry live;
  live.width = renderer.getDisplayWidth();
  live.height = renderer.getDisplayHeight();
  live.rowBytes = renderer.getDisplayWidthBytes();
  live.bufferBytes = static_cast<uint32_t>(renderer.getBufferSize());
  return live;
}

bool Store::listItems(const uint32_t first, ItemEntry* out, const uint16_t max, const GfxRenderer& renderer,
                      uint16_t& stored, uint32_t& total, DeclaredPanel& declared, Error& error) {
  stored = 0;
  total = 0;
  declared = DeclaredPanel{};
  error = Error::None;
  g_usingBackup = false;

  auto parser = makeUniqueNoThrow<ManifestParser>();
  // RootScan carries up to 24 list references: heap, not the main task's stack.
  auto root = makeUniqueNoThrow<RootScan>();
  if (!parser || !root) {
    LOG_ERR(kLogTag, "OOM: manifest parser");
    error = Error::ManifestTooBig;
    return false;
  }
  CardSourceCtx ctx;
  if (!wallet::listItems(cardSource(ctx), *parser, first, out, max, stored, total, *root, error)) return false;

  declared = root->panel;
  // Before anything else: one asset set per wallet, so a set built for another
  // panel cannot be shown at all and must not be half-opened.
  if (!panelMatches(declared, livePanel(renderer))) {
    LOG_ERR(kLogTag, "manifest panel %s %ux%u/%lu, device %ux%u/%u", declared.name,
            static_cast<unsigned>(declared.width), static_cast<unsigned>(declared.height),
            static_cast<unsigned long>(declared.assetBytes), static_cast<unsigned>(renderer.getDisplayWidth()),
            static_cast<unsigned>(renderer.getDisplayHeight()), static_cast<unsigned>(renderer.getBufferSize()));
    error = Error::PanelMismatch;
    return false;
  }
  LOG_INF(kLogTag, "wallet v%lu: %lu items (%u listed from row %lu)", static_cast<unsigned long>(root->walletVersion),
          static_cast<unsigned long>(total), static_cast<unsigned>(stored), static_cast<unsigned long>(first));
  if (total == 0) {
    error = Error::NoItems;
    return false;
  }
  // Last, past every failure: a list that did not read is not "one sync old".
  g_usingBackup = ctx.fromBackup;
  return true;
}

bool Store::lookupPage(const int itemIndex, const int pageIndex, const Level level, const uint8_t col,
                       const uint8_t row, PageLookup& out, Error& error) {
  out = PageLookup{};
  error = Error::None;
  if (itemIndex < 0 || pageIndex < 0) {
    error = Error::NotInManifest;
    return false;
  }

  auto parser = makeUniqueNoThrow<ManifestParser>();
  if (!parser) {
    LOG_ERR(kLogTag, "OOM: manifest parser");
    error = Error::ManifestTooBig;
    return false;
  }
  CardSourceCtx ctx;
  const ManifestSource source = cardSource(ctx);

  uint8_t head[kManifestEnvelopeLen] = {0};
  const bool haveHead = readRootHeader(head);
  const bool hit = haveHead && g_pageCache.valid && g_pageCache.item == static_cast<uint32_t>(itemIndex) &&
                   g_pageCache.page == static_cast<uint16_t>(pageIndex) &&
                   std::memcmp(g_pageCache.rootHeader, head, sizeof(head)) == 0;
  if (hit) {
    const EntryLookup& entry = g_pageCache.entry;
    out.itemFound = true;
    out.wantsGrey = entry.grey;
    out.pageCount = entry.pageCount;
    std::memcpy(out.title, entry.title, sizeof(out.title));
    if (!lookupPageInChunk(source, *parser, entry, static_cast<uint16_t>(pageIndex), level, col, row, out, error)) {
      // A chunk the cache points at that is gone or changed: forget it, so the
      // next step walks from the root again and answers truthfully.
      g_pageCache.valid = false;
      return false;
    }
  } else {
    g_pageCache.valid = false;
    EntryLookup entry;
    if (!wallet::lookupPage(source, *parser, static_cast<uint32_t>(itemIndex), static_cast<uint16_t>(pageIndex), level,
                            col, row, out, &entry, error)) {
      return false;
    }
    if (haveHead && out.pageFound) {
      g_pageCache.valid = true;
      std::memcpy(g_pageCache.rootHeader, head, sizeof(head));
      g_pageCache.item = static_cast<uint32_t>(itemIndex);
      g_pageCache.page = static_cast<uint16_t>(pageIndex);
      g_pageCache.entry = entry;
    }
  }

  if (!out.itemFound || !out.pageFound) {
    error = Error::NotInManifest;
    return false;
  }
  // Either source will do. A design-B level carries a page image and may carry no
  // tiles at all; a pre-design-B tree carries only tiles -- both must open.
  if (!out.assetFound && !out.pageImage.present) {
    LOG_ERR(kLogTag, "no %s source for item %d page %d (tile %u,%u)", levelName(level), itemIndex, pageIndex,
            static_cast<unsigned>(col), static_cast<unsigned>(row));
    error = Error::NotInManifest;
    return false;
  }
  return true;
}

bool Store::lookupCode(const int itemIndex, const int codeIndex, CodeLookup& out, Error& error) {
  out = CodeLookup{};
  error = Error::None;
  if (itemIndex < 0 || codeIndex < 0) {
    error = Error::NotInManifest;
    return false;
  }

  auto parser = makeUniqueNoThrow<ManifestParser>();
  if (!parser) {
    LOG_ERR(kLogTag, "OOM: manifest parser");
    error = Error::ManifestTooBig;
    return false;
  }
  CardSourceCtx ctx;
  if (!wallet::lookupCode(cardSource(ctx), *parser, static_cast<uint32_t>(itemIndex), static_cast<uint16_t>(codeIndex),
                          out, error)) {
    return false;
  }
  if (out.codeCount == 0) {
    // Not a fault: most documents have no code. The browse screen reads the count
    // and leaves LEFT/RIGHT idle.
    error = Error::NoCodes;
    return false;
  }
  if (!out.code.present) {
    LOG_ERR(kLogTag, "item %d has %u codes, none at index %d", itemIndex, static_cast<unsigned>(out.codeCount),
            codeIndex);
    error = Error::NotInManifest;
    return false;
  }
  LOG_INF(kLogTag, "item %d code %d/%u: %s %s %s", itemIndex, codeIndex, static_cast<unsigned>(out.codeCount),
          out.code.id, out.code.symbology, out.code.verified ? "verified" : "UNVERIFIED");
  return true;
}

bool readPlaneWindow(HalFile& file, const bool encrypted, const uint8_t iv[kAssetIvLen], const uint32_t headerBytes,
                     const uint32_t planeBase, const uint32_t srcRowBytes, const uint32_t xByte, const uint32_t y,
                     const uint32_t rows, uint8_t* const dest, const uint32_t destRowBytes, Error& error) {
  error = Error::None;
  for (uint32_t r = 0; r < rows; ++r) {
    // Two offsets, and they are not the same number: the file offset includes the
    // cleartext header (32 or 48 bytes), the CTR offset does not.
    const uint32_t payloadOffset = planeBase + (y + r) * srcRowBytes + xByte;
    const uint32_t offset = headerBytes + payloadOffset;
    uint8_t* const row = dest + r * destRowBytes;
    if (!file.seekSet(offset) || file.read(row, destRowBytes) != static_cast<int>(destRowBytes)) {
      LOG_ERR(kLogTag, "page-image row %lu short at offset %lu", static_cast<unsigned long>(r),
              static_cast<unsigned long>(offset));
      error = Error::ShortRead;
      return false;
    }
    if (encrypted) {
      // Borrowed per row, after that row's card read and for nothing but its
      // decrypt: a copy held across the read is one a C3 panic can write to
      // /crash_report.txt on the card (feedEncryptedManifestAt() has the
      // mechanism). A wallet locked between two rows ends the window here.
      const KeyCopy key(Session::instance());
      if (!key) {
        error = Error::Locked;
        return false;
      }
      if (!ctrDecryptInPlace(key.bytes(), iv, payloadOffset, row, destRowBytes)) {
        error = Error::AssetDecrypt;
        return false;
      }
    }
  }
  // This is the whole reason the format uses CTR. Every one of those rows starts at
  // an arbitrary, generally unaligned payload offset, and CTR reaches it by starting
  // the counter at offset / 16 and dropping offset % 16 bytes of keystream. Anything
  // chained would have forced a decrypt from byte zero per row -- up to 585 KB a row
  // (docs/wallet-crypto.md, "Why CTR").
  return true;
}

namespace {

// verifyPagePayload()'s decrypt: the key borrowed per chunk, after its read, as
// readPlaneWindow() does per row -- a key copy held across a card read is one a
// C3 panic can write to the card.
Error decryptChunkWithSessionKey(void* /*ctx*/, const uint8_t iv[kAssetIvLen], const uint32_t offset, uint8_t* data,
                                 const size_t len) {
  const KeyCopy key(Session::instance());
  if (!key) return Error::Locked;
  return ctrDecryptInPlace(key.bytes(), iv, offset, data, len) ? Error::None : Error::AssetDecrypt;
}

// Hands the CPU back every ~100 ms of checking (WalletPayloadVerify.h,
// PayloadYieldFn, has why). Time-based rather than per chunk: a tick per 4 KB
// would add a measurable fraction to every open, and 100 ms is far inside the
// 5 s watchdog.
struct VerifyYield {
  uint32_t lastMs = 0;
};

void yieldDuringVerify(void* ctx) {
  auto* y = static_cast<VerifyYield*>(ctx);
  const uint32_t now = millis();
  if (now - y->lastMs < 100) return;
  y->lastMs = now;
  vTaskDelay(1);
}

}  // namespace

bool verifyPagePayload(HalFile& file, const AssetHeader& header, const bool encrypted, const uint8_t iv[kAssetIvLen],
                       Error& error) {
  const uint32_t startUs = micros();
  // 4 KB: a C3 with a grey page open was measured at 28.5 KB free (WalletGreyPage.cpp,
  // the band comment), and this is freed before the first window is read. The
  // fallback keeps a fragmented heap from turning a readable page into a refusal.
  size_t chunk = kVerifyChunkBytes;
  auto buf = makeUniqueNoThrow<uint8_t[]>(chunk);
  if (!buf) {
    chunk = kVerifyChunkMinBytes;
    buf = makeUniqueNoThrow<uint8_t[]>(chunk);
  }
  if (!buf) {
    LOG_ERR(kLogTag, "OOM: no %u bytes to verify a page image", static_cast<unsigned>(chunk));
    error = Error::NoMemory;
    return false;
  }
  VerifyYield yield{millis()};
  error = checkPayloadAgainstHeader(file, header, encrypted, iv, buf.get(), chunk, decryptChunkWithSessionKey, nullptr,
                                    yieldDuringVerify, &yield);
  // One line per open, so what this check costs is a number in every capture and
  // not an estimate (docs/wallet-crypto.md, "A page is checked whole before it is
  // drawn").
  LOG_INF(kLogTag, "WALLETVERIFY bytes=%lu chunk=%u us=%lu %s", static_cast<unsigned long>(header.rawLen),
          static_cast<unsigned>(chunk), static_cast<unsigned long>(micros() - startUs),
          error == Error::None ? "ok" : (error == Error::AssetDecrypt ? "MISMATCH" : "error"));
  if (error == Error::AssetDecrypt) {
    LOG_ERR(kLogTag, "page payload does not hash to its header: wrong key, or altered off this device");
  }
  return error == Error::None;
}

bool PageReader::open(const PageImageSpec& page, const GfxRenderer& renderer, Error& error) {
  error = Error::None;
  if (!page.present || !isValidAssetId(page.assetId)) {
    error = Error::NotInManifest;
    return false;
  }
  // Already the right file: a pan must not pay for an open.
  if (open_ && std::strcmp(spec_.assetId, page.assetId) == 0) {
    spec_ = page;
    return true;
  }
  close();

  char path[kAssetPathBufBytes];
  if (!buildAssetPath(page.assetId, path, sizeof(path))) {
    error = Error::BadAsset;
    return false;
  }
  if (!Storage.openFileForRead(kLogTag, path, file_)) {
    LOG_ERR(kLogTag, "no page image %s", path);
    error = Error::NoAsset;
    return false;
  }

  uint8_t raw[kAssetHeaderMaxBytes];
  size_t rawLen = 0;
  if (!readAssetHeaderBytes(file_, raw, rawLen)) {
    LOG_ERR(kLogTag, "page-image header short or neither EWA1 nor EWA2: %s", path);
    file_.close();
    error = Error::BadAsset;
    return false;
  }

  const PanelGeometry live = livePanel(renderer);
  const bool haveKey = Session::instance().hasKey();
  switch (checkPageImage(raw, rawLen, page, live, header_, haveKey, AssetSource::Card)) {
    case AssetCheck::Ok:
      break;
    case AssetCheck::NotSealed:
      LOG_ERR(kLogTag, "page image %s is EWA1 on the card: not sealed by this device, refused", path);
      file_.close();
      error = Error::AssetNotSealed;
      return false;
    case AssetCheck::Encrypted:
      file_.close();
      error = Error::AssetEncrypted;
      return false;
    case AssetCheck::WrongPanel:
      // The page image is narrower or shorter than this panel, so no window can
      // fill the screen. A wrong-device problem, not a corrupt file.
      LOG_ERR(kLogTag, "page image %ux%u/%u B row is smaller than the %ux%u/%u panel",
              static_cast<unsigned>(page.nativeWidth), static_cast<unsigned>(page.nativeHeight),
              static_cast<unsigned>(page.rowBytes), static_cast<unsigned>(live.width),
              static_cast<unsigned>(live.height), static_cast<unsigned>(live.rowBytes));
      file_.close();
      error = Error::AssetWrongSize;
      return false;
    case AssetCheck::Malformed:
    case AssetCheck::BitDepth:
    case AssetCheck::NotACode:
    case AssetCheck::PageImageMismatch:
      LOG_ERR(kLogTag, "page image %s does not match the manifest", path);
      file_.close();
      error = Error::BadAsset;
      return false;
  }

  encrypted_ = (header_.flags & kFlagEncrypted) != 0;
  if (encrypted_ && !buildAssetIvForAsset(header_, page.assetId, iv_)) {
    LOG_ERR(kLogTag, "page image %s has no usable IV", page.assetId);
    file_.close();
    secureWipe(iv_, sizeof(iv_));
    encrypted_ = false;
    error = Error::BadAsset;
    return false;
  }
  if (!verifyPagePayload(file_, header_, encrypted_, iv_, error)) {
    file_.close();
    secureWipe(iv_, sizeof(iv_));
    encrypted_ = false;
    return false;
  }
  spec_ = page;
  open_ = true;
  LOG_INF(kLogTag, "page image open: %s %ux%u, %u B/row, step %u,%u", page.assetId,
          static_cast<unsigned>(page.nativeWidth), static_cast<unsigned>(page.nativeHeight),
          static_cast<unsigned>(page.rowBytes), static_cast<unsigned>(page.windowStepX),
          static_cast<unsigned>(page.windowStepY));
  return true;
}

void PageReader::close() {
  if (open_ || file_.isOpen()) file_.close();
  open_ = false;
  spec_ = PageImageSpec{};
  header_ = AssetHeader{};
  encrypted_ = false;
  secureWipe(iv_, sizeof(iv_));
}

bool PageReader::readWindow(const uint32_t x, const uint32_t y, GfxRenderer& renderer, Error& error) {
  error = Error::None;
  if (!open_) {
    error = Error::NotInManifest;
    return false;
  }
  if (!renderer.hasFrameBuffer()) {
    error = Error::NoFrameBuffer;
    return false;
  }
  if ((x % 8) != 0) {
    // The caller clamps against maxWindowX(), which is a byte count times 8 and
    // so cannot be unaligned. Reaching here means a caller invented an origin.
    LOG_ERR(kLogTag, "window x=%lu is not 8-aligned", static_cast<unsigned long>(x));
    error = Error::BadAsset;
    return false;
  }

  const uint32_t rowBytes = renderer.getDisplayWidthBytes();
  const uint32_t rows = renderer.getDisplayHeight();
  const uint32_t xByte = x / 8;
  if (xByte + rowBytes > spec_.rowBytes || y + rows > spec_.nativeHeight) {
    LOG_ERR(kLogTag, "window %lu,%lu does not fit %ux%u", static_cast<unsigned long>(x), static_cast<unsigned long>(y),
            static_cast<unsigned>(spec_.nativeWidth), static_cast<unsigned>(spec_.nativeHeight));
    error = Error::AssetWrongSize;
    return false;
  }

  // A hint, so a locked wallet is refused before the first seek. The key is
  // borrowed per row inside readPlaneWindow(); a cleartext asset borrows none, and
  // a locked wallet does not stop one from drawing.
  if (encrypted_ && !Session::instance().hasKey()) {
    error = Error::Locked;
    return false;
  }

  // One plane, so the payload base is 0. The seek, read and CTR arithmetic is
  // readPlaneWindow()'s, shared with the grey reader.
  //
  // No plaintext hash check here: a window is a fraction of the payload, so there is
  // nothing to check it against. open() checked the whole payload once instead
  // (verifyPagePayload). It used to say a wrong key could not get this far because
  // the manifest would not have authenticated -- true of the manifest, false of the
  // file behind it, and an X3 drew a wallet of noise on that reasoning (T-2103).
  return readPlaneWindow(file_, encrypted_, iv_, static_cast<uint32_t>(header_.payloadOffset()), /*planeBase=*/0,
                         spec_.rowBytes, xByte, y, rows, renderer.getFrameBuffer(), rowBytes, error);
}

namespace {

// Which gate a whole-screen read passes through. Same read either way; a code
// must additionally *say* it is a code (WalletAsset.h, checkCodeAsset).
enum class Gate : uint8_t { Tile, Code };

bool readWholeScreen(const char* assetId, const Gate gate, GfxRenderer& renderer, AssetHeader& header, Error& error) {
  header = AssetHeader{};
  error = Error::None;

  if (!renderer.hasFrameBuffer()) {
    // Someone is holding the framebuffer's bytes for a build phase
    // (GfxRenderer::FrameBufferLoan). Nothing in the wallet lends it, so this is
    // a guard, not a state the viewer can reach on its own.
    error = Error::NoFrameBuffer;
    return false;
  }

  char path[kAssetPathBufBytes];
  if (!buildAssetPath(assetId, path, sizeof(path))) {
    error = Error::BadAsset;
    return false;
  }

  HalFile file;
  if (!Storage.openFileForRead(kLogTag, path, file)) {
    LOG_ERR(kLogTag, "no asset file %s", path);
    error = Error::NoAsset;
    return false;
  }

  uint8_t raw[kAssetHeaderMaxBytes];
  size_t rawLen = 0;
  if (!readAssetHeaderBytes(file, raw, rawLen)) {
    LOG_ERR(kLogTag, "asset header short or neither EWA1 nor EWA2: %s", path);
    file.close();
    error = Error::BadAsset;
    return false;
  }

  // One gate, shared with the host preview and the tests, so a disagreement
  // about the header layout or the panel geometry cannot hide on one side
  // (WalletAsset.h, checkAssetForPanel).
  const PanelGeometry live = livePanel(renderer);
  // A key in hand is what lets an encrypted asset through the gate at all; without
  // one it is refused rather than drawn as noise.
  const bool haveKey = Session::instance().hasKey();
  const AssetCheck check = gate == Gate::Code
                               ? checkCodeAsset(raw, rawLen, live, header, haveKey, AssetSource::Card)
                               : checkAssetForPanel(raw, rawLen, live, header, haveKey, AssetSource::Card);
  switch (check) {
    case AssetCheck::Ok:
      break;
    case AssetCheck::NotSealed:
      LOG_ERR(kLogTag, "%s is EWA1 on the card: not sealed by this device, refused", path);
      file.close();
      error = Error::AssetNotSealed;
      return false;
    case AssetCheck::NotACode:
      // The manifest's codes array pointed at a document tile. Drawing page three
      // of an insurance policy where a boarding pass belongs is worse than
      // drawing nothing.
      LOG_ERR(kLogTag, "%s is assetType %u, not a machine code", path, static_cast<unsigned>(header.assetType));
      file.close();
      error = Error::CodeNotACode;
      return false;
    case AssetCheck::PageImageMismatch:
      // Only checkPageImage() produces this, and this is not that gate.
      LOG_ERR(kLogTag, "unexpected page-image verdict for %s", path);
      file.close();
      error = Error::BadAsset;
      return false;
    case AssetCheck::Malformed:
      LOG_ERR(kLogTag, "bad asset header %s", path);
      file.close();
      error = Error::BadAsset;
      return false;
    case AssetCheck::Encrypted:
      // P1 ships no crypto. Drawing the ciphertext would put noise on the panel
      // and look like a hardware fault, so it is refused with a message instead.
      file.close();
      error = Error::AssetEncrypted;
      return false;
    case AssetCheck::BitDepth:
      // bitDepth 2 is reserved in the format and not implemented here.
      LOG_ERR(kLogTag, "bitDepth %u unsupported", static_cast<unsigned>(header.bitDepth));
      file.close();
      error = Error::BadAsset;
      return false;
    case AssetCheck::WrongPanel:
      LOG_ERR(kLogTag, "asset %ux%u/%lu bytes, panel %ux%u/%lu", static_cast<unsigned>(header.width),
              static_cast<unsigned>(header.height), static_cast<unsigned long>(header.rawLen),
              static_cast<unsigned>(live.width), static_cast<unsigned>(live.height),
              static_cast<unsigned long>(live.bufferBytes));
      file.close();
      error = Error::AssetWrongSize;
      return false;
  }

  const size_t want = live.bufferBytes;

  // The one read that matters. Straight into the framebuffer: the payload is
  // already panel-native (row-major, panelWidthBytes per row, MSB first, bit 1 =
  // white), so there is nothing to transform and nowhere to stage it.
  // GfxRenderer.cpp:517-524 is the bit convention this relies on.
  const int got = file.read(renderer.getFrameBuffer(), want);
  file.close();
  if (got != static_cast<int>(want)) {
    LOG_ERR(kLogTag, "short read %d of %u from %s", got, static_cast<unsigned>(want), path);
    error = Error::ShortRead;
    return false;
  }

  if ((header.flags & kFlagEncrypted) != 0) {
    // Decrypted where it lies. The read already put the ciphertext in the
    // framebuffer and a second 48 KB buffer would not fit
    // (../../../docs/map-memory.md:57), so CTR runs over those bytes in place --
    // one screen, offset 0, one pass.
    uint8_t iv[kAssetIvLen];
    if (!buildAssetIvForAsset(header, assetId, iv)) {
      // Not Locked, which this said before T-2104: the wallet is unlocked and the
      // IV could not be built from the header, which is a decrypt that cannot
      // start (security review round 4, 2026-11-28).
      error = Error::AssetDecrypt;
      return false;
    }
    // Borrowed for the decrypt alone and wiped before the hash check below
    // (WalletKeySlot.h: never held longer than the crypto call).
    {
      const KeyCopy key(Session::instance());
      if (!key) {
        error = Error::Locked;
        return false;
      }
      if (!ctrDecryptInPlace(key.bytes(), iv, 0, renderer.getFrameBuffer(), want)) {
        error = Error::AssetDecrypt;
        return false;
      }
    }
    // The header's sha256 prefix covers the PLAINTEXT, so it is checked here and
    // nowhere earlier -- and on an encrypted asset it earns its keep twice: it
    // catches a corrupt payload as before, and it catches a wrong key, which would
    // otherwise put 48 KB of noise on the panel looking like a hardware fault. It
    // is not a MAC: an attacker who can rewrite the card rewrites this prefix with
    // it. Only the manifest is authenticated.
    const HashResult hash = checkPayloadHash(renderer.getFrameBuffer(), want, nullptr, header.sha256Prefix);
    if (!hash.ok) {
      LOG_ERR(kLogTag, "%s decrypted to something that is not its plaintext (wrong key, or corrupt)", path);
      error = Error::AssetDecrypt;
      return false;
    }
  }
  return true;
}

}  // namespace

bool Store::loadAssetIntoFrameBuffer(const char* assetId, GfxRenderer& renderer, AssetHeader& header, Error& error) {
  // A document tile's sha256 is parsed and ignored, deliberately: a wrong pixel on
  // a passport scan is cosmetic, and a page image is read a window at a time, so a
  // whole-file hash would cost more than the read it guards. The code path below
  // is the exception, and the only one (docs/wallet-viewer.md).
  return readWholeScreen(assetId, Gate::Tile, renderer, header, error);
}

bool Store::loadCodeIntoFrameBuffer(const CodeEntry& code, GfxRenderer& renderer, AssetHeader& header, Error& error) {
  if (!readWholeScreen(code.assetId, Gate::Code, renderer, header, error)) return false;

  // The payload IS the framebuffer, so the bytes to hash are already in RAM and
  // the second read the obvious design would need does not exist. The caller holds
  // a RenderLock across this, so nothing else can write those bytes in between.
  const HashResult hash = checkPayloadHash(renderer.getFrameBuffer(), header.rawLen, code.sha256, header.sha256Prefix);
  if (!hash.ok) {
    LOG_ERR(kLogTag, "code %s %s: sha256 mismatch against the %s", code.id, code.assetId,
            hash.authority == HashAuthority::Full ? "manifest" : "asset header");
    error = Error::CodeHashMismatch;
    return false;
  }
  LOG_INF(kLogTag, "code %s hash ok (%s)", code.id, hash.authority == HashAuthority::Full ? "manifest" : "prefix");
  return true;
}

}  // namespace wallet

#include "MapTransferReceiver.h"

#include <Arduino.h>
#include <BlePositionServer.h>
#include <Logging.h>
#include <Memory.h>
#include <esp_rom_crc.h>

#include <cassert>
#include <cstdio>
#include <cstring>

#include "MapByteFormat.h"
#include "MapTransferDecide.h"
#include "MapTransferPath.h"
#include "MapTransferReplace.h"
// Outside the flag on purpose: relPathTouchesWalletDir() guards the wallet
// directory in a build that has no wallet too (handleBegin). Pure header, no
// crypto, no Storage.
#include "../wallet/WalletAssetIngest.h"

#if defined(ENABLE_WALLET) && ENABLE_WALLET
#include "../wallet/WalletCryptoDevice.h"
#include "../wallet/WalletManifestInstall.h"
#include "../wallet/WalletStore.h"
#endif

namespace {

constexpr const char* kLogTag = "MAPXFER";

#if defined(ENABLE_WALLET) && ENABLE_WALLET
// After a root install: what on the card the phone has to send again, as the
// tail of the root's `OK` (wallet/WalletUnsealed.h). Run here and not inside
// the install, because a card that holds bad files has nothing wrong with its
// list -- the root installs either way, and only the answer changes.
//
// Every root, every session: the phone sends the root at the start of each
// Bluetooth sync, and the rider who most needs this answer -- one whose phone
// believes everything is delivered -- has no other moment the device speaks.
// The cost line below is what decides whether that stays affordable.
//
// The scan state is small but on the heap all the same: this is the NimBLE
// host task, and its stack was measured to the last kilobyte under T-2124.
void reportUnsealed(char* tail, const size_t cap) {
  tail[0] = '\0';
  auto scan = makeUniqueNoThrow<wallet::UnsealedScan>();
  if (!scan) {
    LOG_ERR(kLogTag, "OOM: unsealed scan skipped");
    return;
  }
  const uint32_t started = millis();
  if (wallet::cardUnsealedFilter(*scan)) wallet::formatUnsealedTail(scan->filter, tail, cap);
  LOG_INF(kLogTag, "unsealed walk: %u chunks, %lu named, %lu opened, %lu to resend, walk %s, %lu ms",
          static_cast<unsigned>(scan->chunks), static_cast<unsigned long>(scan->named),
          static_cast<unsigned long>(scan->opened), static_cast<unsigned long>(scan->needResend),
          scan->walkIncomplete ? "incomplete" : "ok", static_cast<unsigned long>(millis() - started));
}
#endif

// Read-back buffer for the completion CRC check. One-shot heap allocation,
// held only for the duration of computePartCrc32() (freed at scope exit,
// before the OK/ERR status line goes out) -- not a member, so it costs
// nothing for the rest of the transfer's lifetime.
//
// 4096 matches MapTileReader::streamBuffer_ (docs/map-memory.md:138), the
// buffer size the same HalStorage/SD path is already measured at: 550-608
// KB/s across every rung, tile and layer mix
// (firmware/explorink/docs/optimization/01-render-pipeline.md:175-187,
// "Card versus compute, measured 2026-08-06"). That is a different call site
// (MapTileReader's streamed layer reads, not this readback), so treat it as
// an informed estimate for this path, not a measurement of it -- open until
// someone times computePartCrc32() itself.
//
// Arithmetic against the 30 s ATT transaction budget (the final chunk's ATT
// write response is withheld for this whole completion pass -- ble-fix-plan.md
// T5.4): kMaxFileBytes (8,388,608 B) / 4096 B = 2048 reads, exact. At the
// conservative 550 KB/s bound that is 8,388,608 / (550 * 1024) ~= 14.9 s;
// at the measured upper bound (608 KB/s) ~= 13.5 s. Either way it fits inside
// the 30 s budget with roughly half the budget (~15 s) to spare, so
// kMaxFileBytes does not need to shrink. The old 128 B buffer needed 65,536
// reads for the same 8 MB file -- this removes 32x the mutex/SD-command round
// trips, which is the actual defect (docs/ble-review-2026-08.md, "CRC
// readback blocks the host task with a 128 B buffer").
constexpr size_t kCrcReadBufferBytes = 4096;

// Fallback path when the 4096 B heap allocation above fails (OOM). Kept
// compiled, not deleted -- ble-fix-plan.md T5.4 requires it stay reachable.
// Same size FontDownloadActivity uses for the same job -- 128 bytes of stack,
// well under CLAUDE.md's 256-byte cap on locals.
constexpr size_t kCrcFallbackReadBufferBytes = 128;

portMUX_TYPE g_mux = portMUX_INITIALIZER_UNLOCKED;

#if defined(ENABLE_WALLET) && ENABLE_WALLET
// --- The wallet's three primitives, bound to this device --------------------
//
// WalletAssetIngest.h is pure arithmetic and takes these as callbacks, for the
// same reason WalletCrypto.h's ctrXorInPlace does: the offset maths is the part
// that gets a windowed CTR read wrong, so it exists once and is host-tested
// once, against OpenSSL and zlib instead of mbedtls and the ROM.

// AES-256-CTR, which is symmetric -- the same call the read path decrypts with
// encrypts here.
//
// **The key is borrowed here, every chunk, and never captured at begin.** Two
// ways to get this wrong, both found in review:
//
// 1. A key taken once at begin outlives a lock. A rider pressing power calls
//    `clear("sleep")` several hundred milliseconds before the chip resets
//    (`main.cpp`), and `CMD:WALLETLOCK` clears it outright; the rest of the asset
//    would be enciphered under a key that no longer exists. 2026-11-27.
// 2. A pointer into the session, re-read per chunk, still raced the wipe. On a
//    dual-core board `clear()` runs on the other core and can land between the
//    null check and `mbedtls_aes_setkey_enc()`, or inside it, giving a
//    half-zeroed key. T-2104, item 1.
//
// Either way there is no error anywhere: both end-of-transfer checks are over the
// **plaintext**, so the hash and the CRC pass, and the half-good file is renamed
// over the previous good one. Permanently undecryptable, and the asset it
// replaced gone.
//
// `KeyCopy` takes the whole key or nothing under the lock `clear()` takes, and
// wipes it when this returns (WalletKeySlot.h). A lock that lands mid-transfer
// makes the *next* call refuse, the sealer ends with CipherFailed, and the
// receiver abandons without the rename (WalletAssetIngest.h). The host test
// `WalletIngest.AWalletLockedMidTransferEndsWithCipherFailed` drives the sealer
// with this same borrow against a slot cleared mid-transfer; it does not drive
// this function or the receiver's abandon, which rest on reading the code above
// and below.
//
// Called per sealer scratch block of at most 512 B (WalletAssetIngest.h). The
// largest BLE chunk at any MTU is 509 B, so in practice once per chunk. Cost per
// call is a 32-byte copy and a 32-byte wipe against AES over the same block. Not
// measured; a claim of "free" would need a timing.
//
// `ctx` is the generation the transfer began under, a uint32_t owned by the
// receiver. The host tests pass their own struct holding a host KeySlot; the one
// that covers a changed key (ADifferentKeyMidTransferEndsWithCipherFailed) also
// carries the starting generation and repeats this check.
bool walletCipher(void* ctx, const uint8_t* iv, uint32_t payloadOffset, uint8_t* data, size_t len) {
  const wallet::KeyCopy key(wallet::Session::instance());
  if (!key) return false;
  // `ctx` is the key generation the transfer began under (handleBegin). A key
  // that is present but different -- locked, re-provisioned and unlocked between
  // two chunks -- ends the transfer too: half a file under each of two keys is
  // the same loss as half under a wiped one.
  const uint32_t* const begunUnder = static_cast<const uint32_t*>(ctx);
  if (begunUnder == nullptr || key.generation() != *begunUnder) return false;
  return wallet::ctrDecryptInPlace(key.bytes(), iv, payloadOffset, data, len);
}

// The ROM's CRC-32, which is the one that has to produce the number the phone
// compares against (it computes zlib.crc32 over the same bytes).
uint32_t walletCrc32(uint32_t crc, const uint8_t* data, size_t len) { return esp_rom_crc32_le(crc, data, len); }

bool walletSink(void* ctx, const uint8_t* data, size_t len) {
  HalFile* file = static_cast<HalFile*>(ctx);
  return file != nullptr && file->write(data, len) == len;
}

// --- The manifest sealer's three primitives ---------------------------------

// A fresh nonce per write, off the hardware RNG. Fresh is the requirement, not
// unpredictable-looking: the manifest is written again on every sync, and one
// key with one nonce over two different plaintexts breaks GCM outright.
void walletRandom(void*, uint8_t* out, size_t len) { wallet::randomBytes(out, len); }

// The key is borrowed here, at the end of the transfer: a wallet locked while
// the manifest was arriving must end the transfer, not seal the list under a
// wiped key. Unlike walletCipher() there is no generation check, on purpose: the
// list is sealed once, whole, so a key that changed while it arrived seals all of
// it under the new key, which is the key the device then reads it with.
bool walletSealManifest(void*, const uint8_t* nonce, const uint8_t* aad, size_t aadLen, uint8_t* data, size_t len,
                        uint8_t* tag) {
  const wallet::KeyCopy key(wallet::Session::instance());
  if (!key) return false;
  return wallet::gcmEncryptInPlace(key.bytes(), nonce, wallet::kGcmNonceLen, aad, aadLen, data, len, tag,
                                   wallet::kGcmTagLen);
}

// "Is this a wallet manifest, and which version does it say it is?" -- asked
// with the parser the browse screen uses, so a body that passes here is a body
// that opens later. Anything stricter would be a second opinion about what a
// manifest is, and the two opinions would drift.
//
// Heap, not stack: ManifestParser carries StreamingJsonParser's 512-byte token
// buffer and this runs on the NimBLE host task's 4 KB stack.
bool walletInspectManifest(void*, const wallet::ManifestKind kind, const char* json, size_t len,
                           uint32_t& walletVersion, bool& outOfMemory) {
  outOfMemory = false;
  walletVersion = 0;
  auto parser = makeUniqueNoThrow<wallet::ManifestParser>();
  if (!parser) {
    LOG_ERR(kLogTag, "OOM: manifest parser");
    outOfMemory = true;
    return false;
  }
  // Walks with nothing wanted: the whole file is parsed the way its reader will
  // parse it, and no answer is kept.
  if (kind == wallet::ManifestKind::Root) {
    parser->beginRoot(0, 0);
  } else if (kind == wallet::ManifestKind::List) {
    parser->beginListItems(nullptr, 0, 0);
  } else {
    parser->beginChunkPage("", 0, wallet::Level::Fit, 0, 0);
  }
  parser->feed(json, len);
  if (parser->hasError()) return false;
  if (kind == wallet::ManifestKind::Root) {
    if (parser->root().formatVersion != wallet::kSupportedFormatVersion) return false;
    walletVersion = parser->root().walletVersion;
  }
  // A list page names at least one document: walletgen and the phone never
  // write an empty one (an empty wallet's root names no list page at all).
  if (kind == wallet::ManifestKind::List && parser->itemsSeen() == 0) return false;
  // A chunk holds at least one page record. Without this any JSON object passed
  // as a chunk -- a list page sent under an `m/` name included -- and was sealed;
  // only the hash-to-name check stood in its way (T-2124 test port review).
  if (kind == wallet::ManifestKind::Chunk && parser->pageRecordsSeen() == 0) return false;
  return true;
}
#endif

}  // namespace

#if defined(ENABLE_WALLET) && ENABLE_WALLET
// Takes the manifest buffer from the sealer, under the lock both tasks use, and
// wipes and frees it outside that lock.
//
// **The two tasks race for this buffer.** The host task gives it back part-way
// through the install, because the verification needs a buffer of its own and
// an X3 has no room for both; the activity task reaches abandon() on a Back
// press and wants the document titles gone. Whoever calls this first gets the
// memory and the other gets nothing, so the buffer is wiped once and freed
// once. The wipe is up to 8 KB, so it happens after the critical section, on
// memory that by then nobody else can reach.
// Clears both sealer pointers under the lock the activity task reads them
// through, and lets the objects die outside it.
//
// **A lock one side does not take is not a lock.** `takeManifestBuffer()` holds
// `g_mux` while it tests `manifestIngest_`, but every write to that pointer --
// all of them on the host task, at the top of a begin frame -- used to happen
// with no lock at all, so the activity task could be inside the critical
// section testing a pointer this task was in the middle of destroying. Found in
// review, 2026-11-27.
//
// The destructors run after the critical section: the manifest's buffer is
// taken first, so what dies inside the lock is a pointer swap and nothing more.
void MapTransferReceiver::clearSealers() {
  dropManifestBuffer();
  std::unique_ptr<wallet::AssetIngest> deadAsset;
  std::unique_ptr<wallet::ManifestIngest> deadManifest;
  portENTER_CRITICAL(&g_mux);
  deadAsset = std::move(walletIngest_);
  deadManifest = std::move(manifestIngest_);
  portEXIT_CRITICAL(&g_mux);
}

std::unique_ptr<uint8_t[]> MapTransferReceiver::takeManifestBuffer(size_t& length) {
  std::unique_ptr<uint8_t[]> buffer;
  length = 0;
  portENTER_CRITICAL(&g_mux);
  if (manifestIngest_) buffer = manifestIngest_->takeBuffer(length);
  portEXIT_CRITICAL(&g_mux);
  return buffer;
}

void MapTransferReceiver::dropManifestBuffer() {
  size_t length = 0;
  std::unique_ptr<uint8_t[]> buffer = takeManifestBuffer(length);
  if (buffer) wallet::secureWipe(buffer.get(), length);
}
#endif

MapTransferReceiver::MapTransferReceiver(const char* rootDir, const GfxRenderer* renderer)
    : rootDir_(rootDir), renderer_(renderer) {
  // **The gates inspect `finalPath_`, so it must hold every path they could be
  // asked about.** A longer root would truncate it inside `snprintf` and the
  // string a gate reads would not be the string the card opens -- the one
  // failure mode this whole family of checks cannot survive. Checked at
  // construction rather than asserted statically because the root is a
  // constructor argument (review, 2026-11-27).
  // ".part" is the longer suffix; the ".old" aside (MapTransferReplace.h) fits in
  // the same buffers because it is shorter.
  assert(std::strlen(rootDir_) + 1 + kMaxRelPathBytes + 5 /* ".part" */ < sizeof(finalPath_));
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // **The wallet lives at an absolute path, and this class refuses wallet
  // requests relative to its own root.** Those two have to be the same place.
  // Both owners pass `/explorink` and `kWalletDir` is `/explorink/wallet`, so
  // they are today; a third owner with another root would refuse `wallet/*`
  // relative to itself while `buildAssetPath()` wrote into somebody else's
  // tree, and nothing else would notice (review, 2026-11-27).
  assert(std::strncmp(wallet::kWalletDir, rootDir_, std::strlen(rootDir_)) == 0);
#endif
}

MapTransferReceiver::~MapTransferReceiver() {
  // detach() is the ordinary path; this is the backstop, and it goes through
  // detach() itself when the hooks are still ours, so a frame already inside is
  // waited out rather than abandoned under (T-2104, item 4).
  //
  // **It does not make destruction safe on its own.** BlePositionServer copies
  // the hooks under its lock and calls them after releasing it, so a frame
  // copied before detach() cleared the hooks, but not yet inside the gate when
  // close() looked, reaches this object after it is freed. Only the owner
  // stopping the host task (BlePositionServer::end()) before the receiver dies
  // closes that window -- end() waits for the host task without a bound, so any
  // dispatched hook has returned by then -- and both owners do today
  // (MapActivity, TileSyncActivity).
  //
  // Only when still attached: detach() clears the server's hooks, and once this
  // receiver is detached those may belong to another receiver. "Attached" is
  // this receiver's own gate, not proof the hooks are still its own: an owner
  // that attached a second receiver without detaching the first would have this
  // clear the second one's hooks. Both owners detach() first today.
  //
  // One behaviour differs from the old silent backstop: through detach(), a
  // transfer still in flight ends with `ERR screen closed` and counts in failed_.
  // Unreachable today -- both owners detach() first -- and the honest answer if
  // a future owner forgets: the screen did close.
  if (gate_.attached()) {
    detach();
  } else if (active_) {
    abandon(nullptr);
  }
}

bool MapTransferReceiver::resetCounters() {
  if (active_) return false;
  // g_mux is the actual synchronisation (MapTransferReceiver.h, above
  // completed_): it only excludes the host task's increments because those
  // increments take the same lock (handleChunk's completion path, abandon(),
  // refuse()). Without that on both sides, this critical section excluded
  // nothing -- the host task could still land ++completed_ between this
  // store and the next status() read.
  portENTER_CRITICAL(&g_mux);
  completed_ = 0;
  completedBytes_ = 0;
  failed_ = 0;
  portEXIT_CRITICAL(&g_mux);
  publish();
  return true;
}

void MapTransferReceiver::attach() {
  freeink::BlePositionServer::TransferHooks hooks;
  hooks.ctx = this;
  hooks.onFrame = &frameTrampoline;
  hooks.onDisconnect = &disconnectTrampoline;
  // Open before the hooks go in, so the first frame they deliver is accepted.
  gate_.open();
  freeink::BlePositionServer::getInstance().setTransferHooks(hooks);
}

void MapTransferReceiver::attachSealed(const StatusSink sink) {
  // No setTransferHooks(): WalletSyncLink holds the hooks and feeds this
  // receiver through deliverFrame(). detach() still clears the hooks, which is
  // harmless -- the link is closing too when it calls it.
  sealedOnly_ = true;
  statusSink_ = sink;
  gate_.open();
}

void MapTransferReceiver::sendStatus(const char* line) {
  if (sealedOnly_) {
    if (statusSink_.send != nullptr) statusSink_.send(statusSink_.ctx, line);
    return;
  }
  freeink::BlePositionServer::getInstance().sendTransferStatus(line);
}

void MapTransferReceiver::detach(const char* reason) {
  // Hooks off, then close the gate and wait. MapTransferGate.h has why the
  // order inside the gate is what makes this exclusive on two cores.
  //
  // Clearing the hooks does not stop a call already dispatched:
  // BlePositionServer copies the hooks under its lock and calls them after
  // releasing it (BlePositionServer.cpp, onCentralDisconnect), so a frame or a
  // disconnect can arrive after this line. The gate is what turns it away.
  //
  // A frame already *inside* is the one that matters, and it is the normal
  // case: a Back press mid-transfer lands here while the host task sits in
  // file_.write() on the card. abandon() below closes file_, deletes the .part
  // and zeroes active_/received_/declaredTotal_ -- all of it state that frame
  // reads and writes when its write returns. So wait the frame out.
  //
  // vTaskDelay, not a busy spin: this runs on the activity task, which is
  // priority 3 (kLoopTaskPriority, main.cpp) against the NimBLE host task's
  // configMAX_PRIORITIES - 4
  // (nimble_port_freertos.c:44). A busy spin would still be preempted, it
  // would just burn the CPU the frame needs to finish.
  //
  // **No bound (T-2112).** This used to give up after 500 ms and abandon with
  // the frame still inside -- two tasks in one transfer, which could remove the
  // previous good document while the frame was renaming over it. The bound was
  // meant to keep a stuck card from holding the screen, and it never did: both
  // owners call BlePositionServer::end() right after detach() (MapActivity,
  // TileSyncActivity), and end() reaches nimble_port_stop(), which waits with
  // BLE_NPL_TIME_FOREVER until the host task returns from that same frame
  // (NimBLE-Arduino src/nimble/porting/nimble/src/nimble_port.c). So waiting here
  // costs nothing end() did not already cost. A long wait is logged once.
  freeink::BlePositionServer::getInstance().setTransferHooks(freeink::BlePositionServer::TransferHooks{});
  const auto nowMs = [] { return static_cast<uint32_t>(millis()); };
  const auto yield = [] { vTaskDelay(1); };
  if (!gate_.close(kDetachLogAfterMs, nowMs, yield)) {
    LOG_ERR(kLogTag, "detach: frame still in flight after %lu ms, waiting it out",
            static_cast<unsigned long>(kDetachLogAfterMs));
    const uint32_t waitStart = nowMs();
    while (!gate_.close(kDetachLogAfterMs, nowMs, yield)) {
    }
    LOG_INF(kLogTag, "detach: frame left after a further %lu ms", static_cast<unsigned long>(nowMs() - waitStart));
  }

  if (active_) abandon(reason);
  // The screen reads status() off the snapshot, not off active_. abandon()
  // does not publish, so without this a begin frame that published active=true
  // just before the detach stays "active" in the snapshot -- and the map's
  // Observe switch (MapActivity, "radio off") reads that as a transfer in
  // flight and brings the radio back up at full clock until another frame or a
  // screen exit. The gate is closed here, so the host task cannot race it.
  publish();
}

void MapTransferReceiver::frameTrampoline(void* ctx, const uint8_t* data, size_t len) {
  static_cast<MapTransferReceiver*>(ctx)->onFrame(data, len);
}

void MapTransferReceiver::disconnectTrampoline(void* ctx) {
  auto* self = static_cast<MapTransferReceiver*>(ctx);
  // The same gate as a frame. This runs on the host task, so it never overlaps
  // a frame; it does overlap detach() on the activity task, and without the
  // gate both could run abandon() on one object at once -- two closes of one
  // file_, two removes of one .part, failed_ counted twice (T-2104, item 4).
  // detach() waits for this call to leave the gate before it abandons.
  const maptransfer::FrameGate::Ticket ticket(self->gate_);
  if (!ticket) return;
  if (self->active_) {
    LOG_ERR(kLogTag, "link dropped at %lu/%lu bytes, dropping %s", static_cast<unsigned long>(self->received_),
            static_cast<unsigned long>(self->declaredTotal_), self->partPath_);
    // No status line: the peer that would read it is the one that just went
    // away. Resuming across a reconnect is deliberately not built.
    self->abandon(nullptr);
    self->publish();
  }
}

void MapTransferReceiver::onFrame(const uint8_t* data, size_t len) {
  // What this frame is. The dispatch is arithmetic over one byte, so it lives
  // in MapTransferDecide.h with the rest of the decisions -- including the
  // `Ignore` that returns here rather than falling through to the shared tail
  // (T-2106).
  //
  // The gate comes first, before even the one-byte dispatch: a frame publishes
  // that it is inside and only then asks whether the receiver is still
  // attached. The old order -- read attached_, then publish inFrame_ -- let
  // detach() on the other core of an S3 see "no frame inside" while this frame
  // sat between the two lines, and abandon the transfer underneath it.
  // MapTransferGate.h has the orderings (T-2104, item 2).
  //
  // A Ticket, not a set/clear pair: a clear left behind by a later early
  // `return` would leave the gate marked "inside" for good, and since T-2112
  // detach() waits for that mark without a bound -- the screen would never
  // close.
  const maptransfer::FrameGate::Ticket ticket(gate_);
  const maptransfer::FrameAction action = maptransfer::decideFrame(static_cast<bool>(ticket), data, len);
  if (action == maptransfer::FrameAction::Ignore) return;

  switch (action) {
    case maptransfer::FrameAction::Begin:
      handleBegin(data + 1, len - 1);
      break;
    case maptransfer::FrameAction::Chunk:
      handleChunk(data + 1, len - 1);
      break;
    case maptransfer::FrameAction::Abort:
      // An abort with no transfer behind it does nothing, but it still stamps
      // lastFrameMs_ and publishes on the way out -- which is why this is a
      // case and not an early return.
      if (active_) {
        LOG_INF(kLogTag, "sender aborted at %lu/%lu bytes", static_cast<unsigned long>(received_),
                static_cast<unsigned long>(declaredTotal_));
        abandon("aborted");
      }
      break;
    case maptransfer::FrameAction::BadOpcode:
      refuse("bad opcode");
      break;
    case maptransfer::FrameAction::Ignore:
      break;  // returned above
  }

  lastFrameMs_ = millis();
  publish();
}

void MapTransferReceiver::handleBegin(const uint8_t* body, size_t len) {
  // The three refusals that need nothing but the frame itself: `short begin`,
  // `bad path length`, `bad length`. Parse and ladder both live in
  // MapTransferDecide.h, where a host test can drive them (T-2106).
  maptransfer::BeginHeader header;
  if (const char* malformed = maptransfer::parseBeginHeader(body, len, header); malformed != nullptr) {
    refuse(malformed);
    return;
  }
  const uint32_t total = header.total;
  const uint32_t crc = header.crc;

  // A multi-KB push at a 15 B (default MTU 23) payload runs at 1/25th the
  // airtime a negotiated MTU gives it (docs/ble-review-2026-08.md,
  // "Performance"). Accepted either way -- this is a diagnostic, not a
  // policy -- but silent until now, so a misconfigured sender looked like a
  // slow SD card instead of what it is.
  //
  // No LOG_WRN in this tree (Logging.h has only ERR/INF/DBG) -- LOG_ERR is
  // this file's existing choice for "worth a look but not a refusal" (see
  // the stale-transfer reclaim below).
  const uint16_t payloadBytes = freeink::BlePositionServer::getInstance().transferPayloadBytes();
  if (payloadBytes < 100 && total > 4096) {
    LOG_ERR(kLogTag, "large transfer (%lu B) on a %u B payload -- misconfigured sender (MTU not negotiated?)",
            static_cast<unsigned long>(total), static_cast<unsigned>(payloadBytes));
  }

  char rel[kMaxRelPathBytes + 1];
  memcpy(rel, header.path, header.pathLen);
  rel[header.pathLen] = '\0';

  // **A wallet request is parsed, not pasted.** For everything else the
  // sender's relative path is still the destination, as it always was; for the
  // wallet the sender's bytes are a lookup key and the card path is rebuilt
  // below out of validated hex and firmware constants.
  //
  // That is the answer to four review rounds that each found one more string a
  // gate read as one file and SdFat opened as another. A comparison between
  // our normalisation and the filesystem's is a fixed point we cannot reach by
  // inspection -- the rules are in a pinned dependency with a second
  // implementation for exFAT. An alias of a path we never hand to the
  // filesystem, on the other hand, is not reachable at all
  // (WalletAssetIngest.h, "what is this request for?"). 2026-11-27.
  //
  // **Resolved here, refused below.** These parsers are pure, so working the
  // answer out before the gates costs a few hundred nanoseconds in the `busy`
  // case and changes nothing observable -- the refusal a wallet path this
  // device does not write earns is still issued in its original place in the
  // ladder, after `busy` and before anything touches the card.
  maptransfer::BeginTarget target = maptransfer::BeginTarget::Plain;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  char assetId[wallet::kAssetIdBufBytes] = {0};
  wallet::ManifestKind manifestKind = wallet::ManifestKind::Root;
  char manifestId[wallet::kFileIdBufBytes] = {0};
  if (wallet::parseWalletAssetRelPath(rel, assetId, sizeof(assetId))) {
    target = maptransfer::BeginTarget::WalletAsset;
  } else if (wallet::parseWalletManifestRelPath(rel, manifestKind, manifestId, sizeof(manifestId))) {
    // One target for all three manifest v3 files -- root, list page, chunk -- so
    // every one of them is behind the sealed-only, unlocked and size gates by
    // construction. A target per kind would have to be added to each gate by
    // hand, and one forgotten is accepted from an unpaired phone (T-2124 review
    // by Fable, M5).
    target = maptransfer::BeginTarget::WalletManifest;
  } else if (wallet::relPathTouchesWalletDir(rel)) {
    target = maptransfer::BeginTarget::WalletForeign;
  }
#else
  // **No wallet in this build, and still no writes into its directory.** A card
  // moves between builds: one sealed by a dev build can sit in a release X3,
  // and a plain write of `wallet/index.enc` from an unpaired phone would replace
  // the sealed file with one the next flag-on build refuses to open -- the
  // wallet gone. Wi-Fi and WebDAV refuse that directory in every build
  // (WalletWebGate.h); this is the same door on the Bluetooth side. Develop had
  // it closed while ENABLE_WALLET sat in `base`; moving the flag out opened it,
  // and the pre-merge review of 2026-12-06 caught it.
  if (wallet::relPathTouchesWalletDir(rel)) target = maptransfer::BeginTarget::WalletForeign;
#endif

  maptransfer::BeginGateFacts facts;
  facts.pathSafe = relPathIsSafe(rel, header.pathLen);
  // The status channel is where every verdict goes. Both of these are const
  // getters on the server, so asking for them before the ladder rather than
  // inside it has no side effect of its own.
  facts.statusSubscribed = freeink::BlePositionServer::getInstance().isTransferSubscribed();
  facts.transferActive = active_;
  facts.msSinceLastFrame = millis() - lastFrameMs_;
  facts.staleAfterMs = kStaleTransferMs;
  facts.target = target;

  const maptransfer::BeginDecision decision = maptransfer::decideBeginGates(facts);
  if (decision.action == maptransfer::BeginAction::Refuse) {
    // Two of these name the offending path in the log, and the reason string
    // the rider reads cannot: `bad path` and `not a wallet file` are about one
    // spelling each. Switched on the gate rather than on the string, so a
    // reason two gates came to share could not silently mislabel a log line.
    if (decision.gate == maptransfer::BeginGate::UnsafePath) {
      LOG_ERR(kLogTag, "rejected path: %s", rel);
    } else if (decision.gate == maptransfer::BeginGate::ForeignWalletPath) {
      LOG_ERR(kLogTag, "refusing a wallet path this device does not write: %s", rel);
    }
    refuse(decision.reason);
    return;
  }
  if (decision.action == maptransfer::BeginAction::ReclaimStaleThenProceed) {
    LOG_ERR(kLogTag, "reclaiming stale transfer of %s at %lu bytes", partPath_, static_cast<unsigned long>(received_));
    abandon(nullptr);
  }

  // The destination, built from what the request resolved to above. Nothing
  // here reads the sender's bytes except for the plain case, where the relative
  // path is still the destination and always has been.
  //
  // **Below the ladder, where it has always been.** These two buffers are what
  // abandon() deletes and what the completion path renames, so writing them for
  // a request that is about to be refused would clobber a *live* transfer's
  // state -- the `busy` case refuses the new frame and leaves the old transfer
  // running. Said out loud here because the resolution that feeds this block
  // did move above the ladder (T-2106) and the build must not follow it.
  bool pathBuilt = false;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  if (target == maptransfer::BeginTarget::WalletAsset) {
    // Sixteen hex characters in, a canonical path out. The shard directory is
    // *derived* from the id rather than taken from the request, so a wallet
    // asset cannot name a directory at all -- which is what made
    // `wallet/manifest.bak/x.dat` able to create an undeletable one.
    // Unreachable as the code stands -- a parsed id is 16 characters of
    // [0-9a-f], which `isValidAssetId()` accepts, and the 42 bytes it needs fit
    // `finalPath_`'s 128. Kept because the alternative is a silent truncation
    // if either constant moves, and said here so it does not read as a live
    // branch somebody should be testing. That is also why it stays here rather
    // than in the decision layer: nothing can drive it from a test either.
    if (!wallet::buildAssetPath(assetId, finalPath_, sizeof(finalPath_))) {
      refuse("bad path");
      return;
    }
    pathBuilt = true;
  } else if (target == maptransfer::BeginTarget::WalletManifest) {
    // A manifest file is never written at the name it arrives under: it is
    // sealed in RAM and installed at a name derived from its kind and parsed id.
    // `finalPath_` is set so the rest of this function and the log name it.
    if (manifestKind == wallet::ManifestKind::Root) {
      snprintf(finalPath_, sizeof(finalPath_), "%s", wallet::kWalletIndexPath);
    } else if (!wallet::buildManifestFilePath(manifestKind, manifestId, finalPath_, sizeof(finalPath_))) {
      refuse("bad path");
      return;
    }
    pathBuilt = true;
  }
#endif
  if (!pathBuilt) snprintf(finalPath_, sizeof(finalPath_), "%s/%s", rootDir_, rel);
  snprintf(partPath_, sizeof(partPath_), "%s.part", finalPath_);
  snprintf(asidePath_, sizeof(asidePath_), "%s%s", finalPath_, transferreplace::kAsideSuffix);

#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // A wallet asset is sealed on the way in, and the decision is made here --
  // before a single byte is opened for write -- so every refusal below leaves
  // the card exactly as it was. The previous transfer's machine is dropped
  // whatever this one turns out to be, so a tile push can never inherit one.
  // Both of the previous transfer's sealers go here, under the lock the
  // activity task reads them through -- this is the one place they are freed,
  // and it is host-task only (see clearSealers()).
  clearSealers();

  // The wallet's own three refusals -- a locked wallet, a manifest over the cap
  // this device can seal in one shot, an asset with no panel to check its
  // geometry against. All of them before a single byte is opened for write, so
  // every one leaves the card exactly as it was.
  //
  // **Keyed on `target`, and so is the construction below it**, because a gate
  // and the thing it guards must answer the same question. They agree by
  // construction: `WalletManifest` derives `finalPath_` from the parsed kind
  // and id (`index.enc`, `l/<id>.enc`, `m/<id>.enc`) and `WalletAsset` has
  // `buildAssetPath()` write it, and nothing a `Plain` request can spell lands
  // there (`relPathTouchesWalletDir()` already took everything under
  // `/explorink/wallet` away from `Plain`, and the tile root is `/explorink`).
  const maptransfer::WalletGateDecision walletGate = maptransfer::decideWalletGates({
      target,
      wallet::Session::instance().hasKey(),
      renderer_ != nullptr,
      total,
      static_cast<uint32_t>(wallet::kMaxManifestPlaintextBytes),
      // True only on the wallet screen, where every frame reaching this
      // receiver came out of SyncChannel::onFrame as DeliverInner
      // (WalletSyncLink). On the map and tile sync it is false, so a wallet
      // document is refused "not paired" there -- T-2097's rule 1 for those
      // screens (docs/sync-channel.md, "Where the channel lives").
      sealedOnly_,
  });
  if (walletGate.gate != maptransfer::WalletGate::None) {
    if (walletGate.gate == maptransfer::WalletGate::ManifestTooBig) {
      // Said with both numbers, because the person reading it has to decide
      // what to drop from the wallet -- which the reason string alone cannot.
      LOG_ERR(kLogTag, "manifest is %lu bytes, this device can seal at most %u", static_cast<unsigned long>(total),
              static_cast<unsigned>(wallet::kMaxManifestPlaintextBytes));
    }
    if (target == maptransfer::BeginTarget::WalletManifest) noteListRefusal(walletGate.reason);
    refuse(walletGate.reason);
    return;
  }

  if (target == maptransfer::BeginTarget::WalletManifest) {
    // The list of documents. Buffered whole and sealed once, which is why every
    // refusal it can answer is answered above, before a byte is taken: the
    // begin frame carries the length, so an oversized manifest costs nothing on
    // the wire (WalletManifestIngest.h, "Why this one is buffered").
    auto ingest = makeUniqueNoThrow<wallet::ManifestIngest>();
    auto buffer = makeUniqueNoThrow<uint8_t[]>(wallet::sealedManifestLen(total));
    if (!ingest || !buffer) {
      // Under the cap and still no memory: BLE holds the big blocks, so this is
      // a message rather than a crash (WalletCrypto.h, the cap's comment).
      LOG_ERR(kLogTag, "OOM: %u bytes for the manifest", static_cast<unsigned>(wallet::sealedManifestLen(total)));
      refuse("oom");
      return;
    }
    wallet::ManifestIngest::Callbacks cb;
    cb.crc32 = walletCrc32;
    cb.inspect = walletInspectManifest;
    cb.random = walletRandom;
    cb.seal = walletSealManifest;
    uint8_t rawId[wallet::kManifestFileIdLen] = {0};
    const bool hasId = manifestKind != wallet::ManifestKind::Root && wallet::parseManifestFileId(manifestId, rawId);
    const wallet::ManifestIngestStatus started = ingest->begin(manifestKind, hasId ? rawId : nullptr, total, crc,
                                                               std::move(buffer), wallet::sealedManifestLen(total), cb);
    if (started != wallet::ManifestIngestStatus::Ok) {
      noteListRefusal(wallet::manifestIngestReason(started));
      refuse(wallet::manifestIngestReason(started));
      return;
    }
    manifestIngest_ = std::move(ingest);
    manifestKind_ = manifestKind;
    std::memcpy(manifestId_, manifestId, sizeof(manifestId_));
    // Everything below is shared with every other transfer. The two places this
    // one differs -- no `.part` file is opened, and the rename at the end is
    // replaced by the install -- are both written as a test of this pointer,
    // rather than as a second copy of the begin and completion tails that would
    // drift away from them.
  }
  if (target == maptransfer::BeginTarget::WalletAsset) {
    // The locked-wallet and no-panel refusals are both above: a locked wallet
    // gets a refusal rather than a half-written document, because storing the
    // plaintext "for now" is the one outcome this rung exists to prevent
    // (docs/wallet-provisioning.md), and the geometry gate needs a live panel
    // that only a screen can supply.
    auto ingest = makeUniqueNoThrow<wallet::AssetIngest>();
    if (!ingest) {
      LOG_ERR(kLogTag, "OOM: wallet ingest");
      refuse("oom");
      return;
    }
    wallet::AssetIngest::Callbacks cb;
    cb.cipher = walletCipher;
    // No key is carried: walletCipher() borrows a copy from the session on every
    // call, so a wallet locked mid-transfer ends the transfer instead of sealing
    // the rest of it under a wiped key. The `hasKey()` gate above is the "do not
    // even start" half of the same rule. What is carried is *which* key the
    // transfer starts under, so a different key later is refused as well. Read
    // as a number, not as a borrowed copy: a copy here would be key bytes on this
    // task's stack for nothing. A lock between the gate and this line needs no
    // test here either -- the first chunk's borrow refuses, because clear() moves
    // the generation and empties the slot.
    walletKeyGeneration_ = wallet::Session::instance().keyGeneration();
    cb.cipherCtx = &walletKeyGeneration_;
    cb.crc32 = walletCrc32;
    cb.write = walletSink;
    // Stable for the life of this object, and nothing is written through it
    // until the first chunk arrives -- by which time the file below is open.
    cb.writeCtx = &file_;
    // The asset's IV comes from here, never from the sender's header (T-2114).
    cb.random = walletRandom;
    if (!ingest->begin(total, crc, wallet::livePanel(*renderer_), cb)) {
      refuse("bad length");
      return;
    }
    walletIngest_ = std::move(ingest);
  }
#endif

  // `base/13/4482/2789.tib` needs /explorink/base/13/4482 to exist first.
  // ensureDirectoryExists creates parents (SdFat's mkdir defaults to pFlag).
  //
  // **Below every refusal, not above them.** It used to sit before the wallet
  // block, so a locked board still created `/explorink/wallet` and a shard
  // directory for any well-formed asset path before answering `ERR wallet
  // locked` -- empty, well-shaped directories, from BLE range with no key, and
  // a flat contradiction of the invariant the gate above is written to state.
  //
  // So nothing touches the card **on behalf of this request** until every
  // refusal has had its say. Not "nothing touches the card": the stale-transfer
  // reclaim above calls abandon(), which closes and removes the *previous*
  // transfer's `.part` -- a path that was authorised when that transfer began
  // (review, 2026-11-27, correcting this sentence's first version).
  //
  // Truncated in place and put back rather than copied into a second buffer:
  // this runs on the NimBLE host task, whose stack is 4 KB and which already
  // has a 512-byte VLA of NimBLE's own below this frame (NimBLEServer.cpp's
  // BLE_GATT_ACCESS_OP_WRITE_CHR case) before SdFat's write path is entered
  // on top.
  if (char* lastSlash = strrchr(finalPath_, '/'); lastSlash != nullptr && lastSlash != finalPath_) {
    *lastSlash = '\0';
    const bool dirReady = Storage.ensureDirectoryExists(finalPath_);
    *lastSlash = '/';
    if (!dirReady) {
      refuse("mkdir failed");
      return;
    }
  }

  // A leftover .part from an earlier killed transfer is not resumed -- the
  // whole file is coming again, from offset 0 (O_TRUNC does the rest).
  //
  // **A manifest opens nothing here.** Its bytes are buffered in RAM and the
  // card is touched once, at the end, by the install -- so there is no `.part`
  // for it to truncate and no handle for it to hold open across the transfer.
  bool needsPartFile = true;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  needsPartFile = !manifestIngest_;
#endif
  if (needsPartFile && !Storage.openFileForWrite("MAPXFER", partPath_, file_)) {
    // The sealer built above has no transfer behind it now; refuse() drops it,
    // so "a live sealer exists" and "a transfer is in flight" never disagree.
    refuse("open failed");
    return;
  }

  active_ = true;
  verifying_ = false;
  declaredTotal_ = total;
  declaredCrc_ = crc;
  received_ = 0;
  // Which tile this is, so a screen can put the byte counts above against one
  // row instead of a batch total. A non-tile push (route, style) parses false
  // and simply has no row to be about.
  activeTileValid_ = parseMapTilePath(finalPath_, activeTile_);

  char reply[48];
  snprintf(reply, sizeof(reply), "RDY %lu", static_cast<unsigned long>(total));
  sendStatus(reply);
  LOG_INF(kLogTag, "begin %s, %lu bytes, crc %08lx", finalPath_, static_cast<unsigned long>(total),
          static_cast<unsigned long>(crc));
}

void MapTransferReceiver::handleChunk(const uint8_t* body, size_t len) {
  maptransfer::ChunkFacts facts;
  facts.transferActive = active_;
  facts.bodyLen = len;
  // Read only when the frame is long enough to hold an offset at all -- four
  // bytes out of a shorter one is four bytes past the end of NimBLE's buffer.
  // A frame of exactly kChunkHeaderBytes is still a `short chunk`, so the value
  // read there is never used.
  facts.offset = len >= maptransfer::kChunkHeaderBytes ? maptransfer::readU32le(body) : 0;
  facts.received = received_;
  facts.declaredTotal = declaredTotal_;

  // The whole state machine -- no transfer, short chunk, repeat, gap, reorder,
  // overrun -- is arithmetic over those five numbers, so it lives in
  // MapTransferDecide.h where a host test can walk it (T-2106).
  const maptransfer::ChunkDecision chunk = maptransfer::decideChunk(facts);

  // Logged once per transfer, not once per chunk, which would itself eat into
  // the airtime this is diagnosing (docs/ble-review-2026-08.md, "Performance",
  // item 4). Before the verdict is acted on, because that is where it has
  // always been: after the offset check and before the overrun one.
  if (chunk.isFirst) {
    LOG_INF("MAPTX", "first chunk payload %u B (mtu %u)", static_cast<unsigned>(chunk.payloadLen),
            static_cast<unsigned>(freeink::BlePositionServer::getInstance().negotiatedMtu()));
  }

  if (chunk.action == maptransfer::ChunkAction::Refuse) {
    // Nothing is in flight to tear down, so the transfer state is untouched.
    refuse(chunk.reason);
    return;
  }
  if (chunk.action == maptransfer::ChunkAction::Abandon) {
    if (chunk.gate == maptransfer::ChunkGate::BadOffset) {
      // Both numbers, because the pair is the whole diagnosis: which of a
      // repeat, a gap and a reorder this was.
      LOG_ERR(kLogTag, "chunk offset %lu, expected %lu", static_cast<unsigned long>(facts.offset),
              static_cast<unsigned long>(received_));
    }
    abandon(chunk.reason);
    return;
  }

  const uint8_t* payload = body + maptransfer::kChunkHeaderBytes;
  const size_t payloadLen = chunk.payloadLen;

#if defined(ENABLE_WALLET) && ENABLE_WALLET
  if (manifestIngest_) {
    // Into RAM, nowhere near the card. The last chunk is the one that seals:
    // feed() answers Complete only after the CRC matched, the body inspected as
    // a manifest and the GCM call returned, so by the time the completion path
    // below runs there is a finished file to install or nothing at all.
    const wallet::ManifestIngestStatus fed = manifestIngest_->feed(payload, payloadLen);
    if (!active_) return;
    if (fed != wallet::ManifestIngestStatus::Ok && fed != wallet::ManifestIngestStatus::Complete) {
      LOG_ERR(kLogTag, "manifest refused: %s", wallet::manifestIngestReason(fed));
      noteListRefusal(wallet::manifestIngestReason(fed));
      abandon(wallet::manifestIngestReason(fed));
      return;
    }
  } else if (walletIngest_) {
    // A wallet asset is encrypted into a scratch copy and written from there,
    // so this one path does copy -- the arriving bytes are NimBLE's buffer and
    // are not ours to overwrite. Everything the sealer needs (the header, the
    // IV, the running plaintext hash and CRC) is inside it. The receiver's own
    // counters below keep counting the bytes **as sent**: the sealed file is 16
    // bytes longer (its EWA2 header is 48, the sender's is 32 -- WalletAsset.h,
    // kAssetMagicSealed), so nothing may compare the file's size with them. No
    // read-back does today; a wallet asset skips it (completion pass below).
    const wallet::IngestStatus fed = walletIngest_->feed(payload, payloadLen);
    // Same re-check, same reason as the plain path below.
    if (!active_) return;
    if (fed != wallet::IngestStatus::Ok && fed != wallet::IngestStatus::Complete) {
      LOG_ERR(kLogTag, "wallet ingest refused %s: %s", finalPath_, wallet::ingestStatusReason(fed));
      abandonIngest(fed);
      return;
    }
    // The commit below is keyed on the receiver's own byte count. Asked of the
    // sealer too, so "verified before rename" holds here rather than by an
    // argument that two counters fed the same total always agree: on the last
    // chunk only Complete -- hash and CRC checked -- may go on to the rename
    // (T-2104 security review, 2026-11-28).
    if (chunk.completesTransfer && fed != wallet::IngestStatus::Complete) {
      LOG_ERR(kLogTag, "wallet ingest not complete at the last chunk of %s", finalPath_);
      abandon("asset length");
      return;
    }
  } else
#endif
  {
    // Straight from the NimBLE attribute buffer to the card: no copy, no queue,
    // no buffer of our own. The ATT write response the stack sends when this
    // callback returns is therefore "the bytes are on the card", which is what
    // makes it usable as flow control (MapTransferReceiver.h, Threading).
    if (file_.write(payload, payloadLen) != payloadLen) {
      if (!active_) return;
      abandon("write failed");
      return;
    }
  }
  // These active_ re-checks after blocking calls guarded a detach() that gave
  // up waiting and abandoned under the frame. Since T-2112 it does not give up,
  // so they guard no reachable interleaving; they stay because a frame that
  // somehow resumed into an abandoned transfer must bail rather than run a
  // completion pass on a closed, deleted file.
  if (!active_) return;
  received_ += payloadLen;

  // The last transition the state machine owns. Same test as `received_ <
  // declaredTotal_` after the increment -- the overrun gate has already
  // excluded every case where the sum could exceed the total -- but asked of
  // the decision, so the walk from first chunk to completion is one thing a
  // host test can drive end to end (T-2106).
  if (!chunk.completesTransfer) return;

  // --- complete ---
  // Every byte is on the card and the verdict work starts. Published right
  // here, not at the end of the frame like everything else: what follows is a
  // close, a whole-file read-back and a rename, seconds of it on a megabyte
  // tile, and the frame's own publish() at the bottom of onFrame() only runs
  // once all of that is over. Without this the activity task sees the previous
  // chunk's counters for the whole pause and the panel reads as hung.
  verifying_ = true;
  publish();

  // Closed before the read-back: the same HalFile cannot be open for write
  // and reopened for read (firmware CLAUDE.md, DESTRUCTOR_CLOSES_FILE), and
  // the rename below needs the handle gone too.
  //
  // **Guarded, because a manifest transfer never opened one.** HalFile::close()
  // asserts on a handle that was never opened (HalStorage.cpp,
  // HAL_FILE_WRAPPED_CALL) -- isOpen() is the one accessor that tolerates it,
  // which is why abandon() has used this exact shape all along.
  // `closedHere` is true only when this task closed the file and the close
  // reported success. A handle closed by someone else is not a clean close and
  // must not open the way to the rename below (closing review, 2026-11-28).
  // Since T-2112 detach() cannot close it under a frame; the check does not
  // lean on that.
  const bool wasOpen = file_.isOpen();
  const bool closedHere = wasOpen && file_.close();
  if (!active_) return;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // **A wallet asset's close is checked; a tile's is left as it was.** A wallet
  // asset gets no read-back: its OK is computed over the plaintext, so a
  // truncated ciphertext would pass and be renamed over the good document
  // (T-2104 security review, 2026-11-28). A tile is read back and CRC-checked
  // below, but through SdFat's volume cache, so whether that catches a close
  // whose flush failed is not established (review round 11). Not changed here,
  // because T-2104 does not change tile behaviour.
  if (walletIngest_ && !closedHere) {
    LOG_ERR(kLogTag, "close failed on %s; not renaming", partPath_);
    abandon("write failed");
    return;
  }
#else
  (void)closedHere;
#endif

  uint32_t actualCrc = 0;
  // The root's `OK` grows " unsealed <32 hex>" when the card holds files the
  // phone has to send again (WalletUnsealed.h). Empty for everything else.
  char unsealedTail[48] = {0};
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  if (manifestIngest_) {
    // Same weaker guarantee as an asset, and for the same reason: the card
    // holds ciphertext, so the number the phone compares against is the CRC of
    // the plaintext as it arrived.
    actualCrc = manifestIngest_->plaintextCrc();
    const size_t sealedLen = manifestIngest_->sealedLen();
    LOG_INF(kLogTag, "manifest walletVersion %lu, %u bytes sealed",
            static_cast<unsigned long>(manifestIngest_->walletVersion()), static_cast<unsigned>(sealedLen));

    // **The buffer is taken before a byte of it is written, not after.**
    // `installSealedManifestFile()` blocks on the card for up to eight writes, and
    // handing it a raw pointer that still belonged to the sealer meant the
    // activity task could reach abandon(), win the handover, wipe and free
    // that memory, and leave this task reading a freed block and writing it to
    // the card. Taking ownership into this task's own stack first is what
    // makes the pointer safe for the whole loop -- nothing else can reach it.
    // Found in review, 2026-11-27; the two rounds before it fixed the double
    // wipe and missed the pointer already in flight.
    size_t bufferLen = 0;
    std::unique_ptr<uint8_t[]> sealed = takeManifestBuffer(bufferLen);
    if (!sealed) {
      // The activity task got there first, so this transfer is already being
      // torn down and the bytes are gone. Nothing to install and nothing to
      // say: abandon() owns the verdict.
      return;
    }
    // The sealed bytes are copied into the card file and then wiped, before the
    // verification allocates buffers of its own to read the card back -- an X3
    // with BLE up cannot hold both.
    char missing[wallet::kFileIdBufBytes] = {0};
    const wallet::ManifestInstallStatus installed = wallet::installSealedManifestFile(
        manifestKind_, manifestKind_ == wallet::ManifestKind::Root ? nullptr : manifestId_, sealed.get(), sealedLen,
        missing);
    wallet::secureWipe(sealed.get(), bufferLen);
    sealed.reset();
    if (!active_) return;
    if (installed != wallet::ManifestInstallStatus::Ok) {
      if (installed == wallet::ManifestInstallStatus::Missing && missing[0] != '\0') {
        // The phone drops this board's confirmations of every list page and
        // chunk and sends them again (docs/tasks/T-2124.md, "Phone sync").
        snprintf(missingReason_, sizeof(missingReason_), "missing %s", missing);
        noteListRefusal(missingReason_);
        abandon(missingReason_);
      } else {
        noteListRefusal(wallet::manifestInstallReason(installed));
        abandon(wallet::manifestInstallReason(installed));
      }
      return;
    }
    if (manifestKind_ == wallet::ManifestKind::Root) reportUnsealed(unsealedTail, sizeof(unsealedTail));
  } else if (walletIngest_) {
    // **The reply means something weaker for a wallet asset, on purpose.** The
    // card holds ciphertext, so reading it back would answer a question nobody
    // asked -- the phone compares this number with the CRC of the plaintext it
    // sent (android-wallet.md 14.5). So `OK` here is "these bytes arrived whole
    // and were written", not "the card holds these bytes". Said out loud in
    // WalletAssetIngest.h and in docs/wallet-crypto.md rather than left to look
    // like the tile guarantee.
    //
    // Both end-of-transfer checks already ran inside feed(), before it answered
    // Complete: the CRC against what the sender declared, and the plaintext
    // hash against the prefix the header declares and the card stores. Neither can be
    // deferred to here, because this code only runs if they passed.
    actualCrc = walletIngest_->plaintextCrc();
  } else
#endif
  {
    if (!computePartCrc32(actualCrc)) {
      // Checked before the verdict, not after: the readback failing *because*
      // detach() deleted the .part out from under it is exactly the spurious
      // `ERR readback failed` this whole change exists to stop.
      if (!active_) return;
      abandon("readback failed");
      return;
    }
    if (actualCrc != declaredCrc_) {
      LOG_ERR(kLogTag, "crc mismatch: got %08lx, declared %08lx", static_cast<unsigned long>(actualCrc),
              static_cast<unsigned long>(declaredCrc_));
      abandon("crc mismatch");
      return;
    }
  }

  // SdFat's rename fails onto an existing name, and re-pushing a tile that is
  // already there is the normal case for a corridor update.
  //
  // **A manifest has already landed by now** -- under another name, through
  // writeSealedManifestPart() and finishManifestInstall() above, which do their
  // own verified two-rename swap.
  // There is no `.part` here to move and `finalPath_` (`manifest.json`) is a
  // file this device deliberately does not keep.
  bool needsRename = true;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // A manifest file was installed above, under its own name, by its own
  // verified steps; there is no `.part` of this transfer to move.
  needsRename = !manifestIngest_;
#endif
  if (needsRename) {
    // Aside, into place, then delete the aside -- never delete first: a rename
    // that failed after a delete lost the previous good document (T-2113,
    // MapTransferReplace.h has the steps and the one window left).
    const transferreplace::Outcome placed =
        transferreplace::replaceWithPart(Storage, partPath_, finalPath_, asidePath_);
    switch (placed) {
      case transferreplace::Outcome::Replaced:
        break;
      case transferreplace::Outcome::ReplacedAsideLeft:
        LOG_ERR(kLogTag, "%s landed, but the old copy is still at %s", finalPath_, asidePath_);
        break;
      case transferreplace::Outcome::RenameFailedStranded:
        // Two failed renames in a row. Loud, and with the name, because this is
        // the one outcome where the rider's previous file is off its own name.
        LOG_ERR(kLogTag, "rename failed and the old %s could not be put back; it is at %s", finalPath_, asidePath_);
        [[fallthrough]];
      case transferreplace::Outcome::AsideFailed:
      case transferreplace::Outcome::RenameFailedRestored:
        if (!active_) return;
        abandon(transferreplace::failureReason(placed));
        return;
    }
  }
  // The rename succeeded, so a complete, CRC-checked file *is* on the card --
  // but if detach() ran, the counters below belong to a screen that is gone and
  // sendTransferStatus would indicate into a server about to be end()ed. Say
  // nothing; the phone times this tile out and asks again, which costs one
  // re-push and risks nothing.
  if (!active_) return;

  const uint32_t bytes = received_;
  active_ = false;
  verifying_ = false;
  received_ = 0;
  declaredTotal_ = 0;
  activeTileValid_ = false;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // **Wiped, not freed -- the memory goes back at the next begin, which is
  // host-task only.** That is the rule abandon() below has always stated, and
  // freeing here broke it: detach() gates only the *entry* to abandon(), so an
  // activity task already inside it holds these pointers while this task runs,
  // and a free under that is a use-after-free however narrow the window looks
  // (review, 2026-11-27 -- and on an S3 the two tasks are genuinely parallel).
  //
  // What that costs is one AssetIngest (a 512 B scratch and a SHA-256 state)
  // held until the next transfer starts. The manifest sealer's own buffer is
  // already gone by here, handed over above.
  if (walletIngest_) walletIngest_->reset();
  if (manifestIngest_) manifestIngest_->reset();
#endif
  // Same lock resetCounters() zeroes these under (MapTransferReceiver.h,
  // above completed_) -- otherwise its critical section excludes nothing.
  portENTER_CRITICAL(&g_mux);
  ++completed_;
  completedBytes_ += bytes;
  portEXIT_CRITICAL(&g_mux);

  // The path is the only place this class learns what the file *is*. A tile
  // path means a MissingTilesStore entry just became stale; the activity task
  // reads this and does the removal, because the store has exactly one writer
  // task (MapTransferReceiver.h, Status::lastTile). A non-tile push -- a route,
  // a style -- simply parses false and clears nothing.
  MapTileCoord landed;
  if (parseMapTilePath(finalPath_, landed)) {
    lastTile_ = landed;
    lastTileValid_ = true;
    ++tileSeq_;
  }

  // 64: a sealed status line holds 63 characters (SyncChannel.h,
  // kMaxStatusLineLen), and "OK 8192 0123abcd unsealed <32 hex>" is 58.
  char reply[64];
  snprintf(reply, sizeof(reply), "OK %lu %08lx%s", static_cast<unsigned long>(bytes),
           static_cast<unsigned long>(actualCrc), unsealedTail);
  sendStatus(reply);
  // The high-water mark is the measurement behind the decision to do SD I/O
  // on the NimBLE host task rather than hand chunks to a worker: if this ever
  // gets close to zero, that decision is the thing to revisit.
  LOG_INF(kLogTag, "done %s, %lu bytes, crc %08lx, host task stack free %u", finalPath_,
          static_cast<unsigned long>(bytes), static_cast<unsigned long>(actualCrc),
          static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
}

void MapTransferReceiver::abandon(const char* reason) {
  // isOpen() is the one HalFile accessor that tolerates a handle that was
  // never opened; close() itself asserts on one. The completion path also
  // reaches here after its own close(), so this must be safe twice.
  if (file_.isOpen()) file_.close();
  if (partPath_[0] != '\0') Storage.remove(partPath_);

  // Those two calls block on the storage mutex, and detach() is the one caller
  // that runs them on the activity task. So this is the mirror of handleChunk's
  // active_ re-checks: if the host task finished the transfer while the two
  // calls above were queued behind it, it has already sent its own `OK` and
  // cleared active_. Reporting `ERR screen closed` on top of that OK would be
  // a second verdict for one transfer and a failed_ count for a file that
  // landed. Every reason != nullptr caller holds active_ == true on entry
  // (each is behind an `if (active_)` or handleChunk's "no transfer" gate), so
  // false here can only mean somebody else ended it.
  const bool endedElsewhere = !active_;

  active_ = false;
  verifying_ = false;
  received_ = 0;
  declaredTotal_ = 0;
  activeTileValid_ = false;
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // Wiped, **not freed**. This is the one place a transfer ends on the activity
  // task (detach()). Since T-2112 detach() waits for every frame to leave first,
  // so the host task is not inside feed() here; the memory still goes back only
  // at the next begin, which is host-task only, so freeing stays single-task.
  //
  // **The manifest's buffer is taken rather than wiped in place**, because the
  // host task may be giving the same buffer back right now (the install hands
  // it over mid-way). takeManifestBuffer() settles that under the lock: one of
  // the two tasks gets the memory and wipes it, the other gets nothing.
  // The big buffer first and outside the lock: it is up to 8 KB and the
  // handover is what keeps the two tasks off each other's memory.
  dropManifestBuffer();
  // **Then the wipes themselves under the lock**, because the host task frees
  // these objects in clearSealers() and a bare `if (ptr) ptr->reset()` here is
  // a test on one task and a delete on the other. Bounded on purpose: with the
  // manifest's buffer already gone its reset() touches nothing, and the asset
  // sealer's is a ~650-byte scratch, which is microseconds with interrupts
  // off. Found in review, 2026-11-27 -- the round before this one guarded the
  // write to these pointers and left the read bare, which is the same "a lock
  // one side does not take" it was fixing.
  portENTER_CRITICAL(&g_mux);
  if (walletIngest_) walletIngest_->reset();
  if (manifestIngest_) manifestIngest_->reset();
  portEXIT_CRITICAL(&g_mux);
#endif

  if (reason == nullptr || endedElsewhere) return;

  // Same lock resetCounters() zeroes this under -- see the comment on
  // the completion path above.
  portENTER_CRITICAL(&g_mux);
  ++failed_;
  portEXIT_CRITICAL(&g_mux);
  char reply[64];
  snprintf(reply, sizeof(reply), "ERR %s", reason);
  sendStatus(reply);
  LOG_ERR(kLogTag, "transfer failed: %s", reason);
}

#if defined(ENABLE_WALLET) && ENABLE_WALLET
__attribute__((noinline)) void MapTransferReceiver::abandonIngest(wallet::IngestStatus status) {
  char reason[wallet::kWrongPanelReasonBufBytes];
  // renderer_ is non-null here: a wallet ingest only starts when it is
  // (handleBegin's livePanel(*renderer_) call), and this is that ingest's
  // refusal. Checked anyway -- a null would be a crash from radio range.
  wallet::PanelGeometry live;
  const wallet::PanelGeometry* livePtr = nullptr;
  if (renderer_ != nullptr) {
    live = wallet::livePanel(*renderer_);
    livePtr = &live;
  }
  abandon(wallet::ingestRefusalReason(status, livePtr, reason, sizeof(reason)));
}
#endif

void MapTransferReceiver::refuse(const char* reason) {
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // **A refusal drops the sealers only when it is refusing a transfer that
  // never started** -- `active_` false. Putting the cleanup at the call sites
  // failed twice (the `open failed` path had it, then moving the directory
  // creation below the sealer block created a `mkdir failed` return that did
  // not), so it lives here; but "a refusal always means nothing started" is
  // wrong, and the first version of this line assumed it.
  //
  // `refuse("busy")` answers a *second* begin frame while a transfer is live
  // and `refuse("bad opcode")` answers a malformed frame the same way. Both
  // refuse the new frame and leave the old transfer running. Clearing there
  // frees the live transfer's sealer with `active_` still true: the next chunk
  // of a manifest finds no sealer, falls into the plain file branch and calls
  // `file_.write()` on a handle a manifest never opens, which asserts and
  // panics the board -- from radio range, with no key, by sending one extra
  // begin frame. A wallet asset would instead have its remaining chunks
  // written in the clear on top of its own ciphertext, caught only by the
  // end-of-transfer CRC. Found in review, 2026-11-27, minutes after the line
  // that caused it was written.
  //
  // Every refuse() caller is on the host task -- onFrame, handleBegin,
  // handleChunk -- which is what clearSealers() requires.
  if (!active_) clearSealers();
#endif
  // Same lock resetCounters() zeroes this under -- see the comment on the
  // completion path above.
  portENTER_CRITICAL(&g_mux);
  ++failed_;
  portEXIT_CRITICAL(&g_mux);
  char reply[64];
  snprintf(reply, sizeof(reply), "ERR %s", reason);
  sendStatus(reply);
  LOG_ERR(kLogTag, "refused: %s", reason);
}

bool MapTransferReceiver::relPathIsSafe(const char* path, const size_t len) {
  // The rules themselves are in MapTransferPath.h, where a host test can reach
  // them -- this stays as the class's own entry point so every call site is
  // unchanged.
  return maptransfer::relPathIsSafe(path, len);
}

bool MapTransferReceiver::computePartCrc32(uint32_t& outCrc) const {
  // Read back off the card rather than accumulate over the arriving chunks:
  // this checks what MapTileReader will open, which is the thing that has to
  // be right. It also catches a card that accepted a write and lost it.
  HalFile file;
  if (!Storage.openFileForRead("MAPXFER", partPath_, file)) return false;

  // One-shot 4096 B heap buffer for this read loop only -- see the arithmetic
  // above kCrcReadBufferBytes. makeUniqueNoThrow, not bare new (firmware
  // CLAUDE.md, heap-discipline skill): this runs on the NimBLE host task,
  // inside onFrame's gate_ window that detach() waits on, and an OOM here
  // must degrade, not abort() the firmware. `heapBuffer` frees itself at this
  // function's return, well before the caller sends the OK/ERR status line.
  auto heapBuffer = makeUniqueNoThrow<uint8_t[]>(kCrcReadBufferBytes);
  uint8_t fallbackBuffer[kCrcFallbackReadBufferBytes];
  uint8_t* buffer = heapBuffer.get();
  size_t bufferBytes = kCrcReadBufferBytes;
  if (buffer == nullptr) {
    // Falls back to the old 128 B stack path rather than failing the whole
    // readback -- correct but slow is better than refusing a transfer for
    // one failed allocation. kept compiled per ble-fix-plan.md T5.4.
    LOG_ERR(kLogTag, "OOM: %u B crc readback buffer, falling back to %u B stack buffer",
            static_cast<unsigned>(kCrcReadBufferBytes), static_cast<unsigned>(kCrcFallbackReadBufferBytes));
    buffer = fallbackBuffer;
    bufferBytes = kCrcFallbackReadBufferBytes;
  }

  uint32_t crc = 0;
  size_t total = 0;
  while (file.available()) {
    const int read = file.read(buffer, bufferBytes);
    if (read <= 0) break;
    crc = esp_rom_crc32_le(crc, buffer, static_cast<uint32_t>(read));
    total += static_cast<size_t>(read);
  }
  if (total != received_) {
    LOG_ERR(kLogTag, "read back %lu bytes of %lu written", static_cast<unsigned long>(total),
            static_cast<unsigned long>(received_));
    return false;
  }
  outCrc = crc;
  return true;
}

void MapTransferReceiver::publish() {
  Status next;
  next.active = active_;
  next.received = received_;
  next.total = declaredTotal_;
  next.completed = completed_;
  next.completedBytes = completedBytes_;
  next.failed = failed_;
  next.lastTileValid = lastTileValid_;
  next.lastTile = lastTile_;
  next.tileSeq = tileSeq_;
  next.activeTileValid = activeTileValid_;
  next.activeTile = activeTile_;
  next.verifying = verifying_;
  next.listRefusalSeq = listRefusalSeq_;
  std::memcpy(next.listRefusal, listRefusal_, sizeof(next.listRefusal));

  portENTER_CRITICAL(&g_mux);
  snapshot_ = next;
  portEXIT_CRITICAL(&g_mux);
}

void MapTransferReceiver::noteListRefusal(const char* reason) {
  if (reason == nullptr) return;
  snprintf(listRefusal_, sizeof(listRefusal_), "%s", reason);
  ++listRefusalSeq_;
}

MapTransferReceiver::Status MapTransferReceiver::status() const {
  portENTER_CRITICAL(&g_mux);
  const Status copy = snapshot_;
  portEXIT_CRITICAL(&g_mux);
  return copy;
}

void MapTransferReceiver::formatStatus(char* out, size_t outSize) const {
  if (out == nullptr || outSize == 0) return;
  out[0] = '\0';

  const Status snapshot = status();
  if (snapshot.active) {
    // kB and a percent, not two raw byte counts. "xfer 18432/27648" is arithmetic
    // homework at a glance on a handlebar; the sync screen has always stated the
    // same transfer in kB, and the two readouts have to agree
    // (MapByteFormat.h).
    char got[16];
    char want[16];
    mapfmt::formatBytes(snapshot.received, got, sizeof(got));
    mapfmt::formatBytes(snapshot.total, want, sizeof(want));
    const uint32_t pct = snapshot.total > 0 ? snapshot.received * 100 / snapshot.total : 0;
    snprintf(out, outSize, "xfer %s / %s %lu%%", got, want, static_cast<unsigned long>(pct));
    return;
  }
  // Nothing in flight and nothing has happened: the readout stays two lines,
  // as it was before this channel existed.
  if (snapshot.completed == 0 && snapshot.failed == 0) return;
  snprintf(out, outSize, "xfer %lu ok %lu err", static_cast<unsigned long>(snapshot.completed),
           static_cast<unsigned long>(snapshot.failed));
}

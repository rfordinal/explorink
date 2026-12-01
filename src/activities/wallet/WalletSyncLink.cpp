#include "WalletSyncLink.h"

#include <Arduino.h>
#include <BlePositionServer.h>
#include <HalPowerManager.h>
#include <Logging.h>

#include <algorithm>
#include <cstring>

#if defined(ESP_PLATFORM)
#include <esp_memory_utils.h>
#endif

#include "SyncCryptoDevice.h"
#include "SyncPairingStore.h"
#include "WalletAcceptDecide.h"
#include "WalletCryptoDevice.h"
#include "activities/map/MapTransferDecide.h"

namespace {

constexpr const char* kLogTag = "WALLETLINK";
// The receiver's root, the same one the map and tile sync use: the wallet paths
// it rebuilds all sit under /explorink/wallet (MapTransferReceiver.cpp, its
// constructor's assert).
constexpr const char* kRoot = "/explorink";

}  // namespace

WalletSyncLink::WalletSyncLink(const GfxRenderer* renderer) : receiver_(kRoot, renderer) {}

WalletSyncLink::~WalletSyncLink() { stop(); }

bool WalletSyncLink::start() {
  if (running_) return true;
  lock_ = xSemaphoreCreateMutex();
  if (lock_ == nullptr) {
    LOG_ERR(kLogTag, "OOM: channel lock");
    return false;
  }
  uint8_t key[syncnoise::kDhLen];
  syncchannel::PairedPhones table;
  syncstore::loadTable(table);
  const bool keyed =
      syncstore::loadOrCreateStaticKey(key) && channel_.begin(&syncdevice::crypto(), key, table, syncstore::sink());
  syncnoise::wipe(key, sizeof(key));
  if (!keyed) {
    LOG_ERR(kLogTag, "channel did not start");
    vSemaphoreDelete(lock_);
    lock_ = nullptr;
    return false;
  }

  // NimBLEDevice::init() hangs at a low clock, and the wallet can be entered
  // from a throttled Home (TileSyncActivity::onEnter has the measurement).
  powerManager.setPowerSaving(false);
  auto& ble = freeink::BlePositionServer::getInstance();
  if (!ble.begin()) {
    LOG_ERR(kLogTag, "BlePositionServer.begin() failed");
    channel_.shutdown();
    vSemaphoreDelete(lock_);
    lock_ = nullptr;
    return false;
  }
  stackLogged_ = UINT32_MAX;
  frameCount_ = 0;
  receiver_.attachSealed({this, &sealTrampoline});
  freeink::BlePositionServer::TransferHooks hooks;
  hooks.ctx = this;
  hooks.onFrame = &frameTrampoline;
  hooks.onDisconnect = &disconnectTrampoline;
  ble.setTransferHooks(hooks);
  running_ = true;
  LOG_INF(kLogTag, "wallet link up, %u paired phones; heap %lu free, %lu largest block",
          static_cast<unsigned>(table.count), static_cast<unsigned long>(ESP.getFreeHeap()),
          static_cast<unsigned long>(ESP.getMaxAllocHeap()));
  return true;
}

void WalletSyncLink::stop() {
  if (!running_) return;
  running_ = false;
  // Hooks off and the receiver's gate closed first (it waits out a frame
  // inside), then end(), which waits for the host task to return from any
  // callback already dispatched (MapTransferReceiver::detach, the T-2112
  // comment). Only after that can nothing reach the channel, so only then is
  // it wiped and its lock freed.
  receiver_.detach();
  freeink::BlePositionServer::getInstance().end();
  {
    Lock l(lock_);
    channel_.shutdown();
  }
  vSemaphoreDelete(lock_);
  lock_ = nullptr;
  syncnoise::wipe(inner_, sizeof(inner_));
  LOG_INF(kLogTag, "wallet link down");
}

void WalletSyncLink::service() {
  if (!running_) return;
  auto& ble = freeink::BlePositionServer::getInstance();
  const bool active = receiver_.status().active;
  // A transfer in flight counts as use: the idle lock must not drop the key
  // between two chunks of a document a paired phone is sending. Here, not in
  // each screen, because every screen that calls service() needs it -- the
  // pairing screen did not, and on an X3 2026-11-28 a 585 KB push died with
  // the key when the 120 s ran out under it.
  //
  // Only while the session that carries it is alive. Closing the accept ends
  // the session but leaves the receiver active until the phone disconnects or
  // sends another frame (onFrame abandons it then); a phone that does neither
  // would otherwise keep the wallet unlocked for as long as it stays connected
  // (review, 2026-11-28).
  if (active && sessionLive_) wallet::Session::instance().touch();
  ble.serviceAdvertising(active);
  ble.flushTransferStatus();

  // The bound on an accept the sender keeps open. Read under the lock so the
  // decision and the close see one admittedSync_; the frame clock is the host
  // task's and is read as it stands -- a frame that starts right after this
  // check is refused by the closed accept, as any frame after a close is.
  char out[syncchannel::kMaxOutLineLen + 1];
  out[0] = '\0';
  {
    Lock l(lock_);
    if (!acceptOpen_) return;
    // The host task's fields first, the clock last, so a frame that ends in
    // between moves its anchor forward of nothing we hold; elapsedMs() covers
    // what ordering alone cannot (an S3 runs both tasks at once).
    walletaccept::AcceptClock c;
    c.acceptOpen = true;
    c.admittedSync = admittedSync_;
    c.transferActive = active;
    c.frameInProgress = frameInProgress_;
    const uint32_t lastFrameEnd = lastFrameEndMs_;
    const uint32_t riderInput = riderInputMs_;
    const uint32_t now = millis();
    c.msSinceRiderInput = walletaccept::elapsedMs(now, riderInput);
    c.msSinceLastFrame = walletaccept::elapsedMs(now, lastFrameEnd);
    const walletaccept::Expiry e = walletaccept::checkExpiry(c);
    if (e == walletaccept::Expiry::Keep) return;
    LOG_INF(kLogTag, "accept expiry: %lu ms since the rider, %lu ms since the last frame, transfer %s",
            static_cast<unsigned long>(c.msSinceRiderInput), static_cast<unsigned long>(c.msSinceLastFrame),
            active ? "running" : "idle");
    // Tell the sender why, sealed, while the session still exists. Not while
    // the host task is inside a frame: the receiver may have sealed a status
    // line it has not sent yet, and a notice sealed after it but indicated
    // before it would reach the phone out of nonce order. Only the absolute
    // ceiling can close mid-frame, and it then closes without a notice. A line
    // the host task sealed earlier and PARKED (indication slot busy) is the
    // other half of that order: sendTransferStatus() queues behind it.
    if (!c.frameInProgress && channel_.sessionOpen() && channel_.sealLine(walletaccept::expiryLine(e))) {
      std::strncpy(out, channel_.line(), sizeof(out) - 1);
      out[sizeof(out) - 1] = '\0';
    }
    closeAcceptLocked(walletaccept::expiryReason(e));
  }
  // Outside the lock, like sealTrampoline: indicate() reaches into NimBLE's
  // own locking. flushTransferStatus() above already indicates from this task.
  if (out[0] != '\0') ble.sendTransferStatus(out);
}

void WalletSyncLink::noteRiderInput(const uint32_t nowMs) {
  // Unconditional: openAccept() sets it again, so a press before the accept
  // opened anchors nothing it should not.
  riderInputMs_ = nowMs;
}

void WalletSyncLink::frameTrampoline(void* ctx, const uint8_t* data, const size_t len) {
  static_cast<WalletSyncLink*>(ctx)->onFrame(data, len);
}

void WalletSyncLink::disconnectTrampoline(void* ctx) {
  auto* self = static_cast<WalletSyncLink*>(ctx);
  {
    Lock l(self->lock_);
    self->channel_.onDisconnect();
    self->pairAwaitingProof_ = false;
    if (walletaccept::closesOnDisconnect(self->acceptOpen_, self->admittedSync_)) {
      self->acceptOpen_ = false;
      LOG_INF(kLogTag, "accept closed: the sync it admitted ended");
    }
    self->admittedSync_ = false;
    self->sessionLive_ = false;
  }
  self->receiver_.linkDown();
}

void WalletSyncLink::sealTrampoline(void* ctx, const char* line) {
  auto* self = static_cast<WalletSyncLink*>(ctx);
  char out[syncchannel::kMaxOutLineLen + 1];
  {
    Lock l(self->lock_);
    // No session means the line is dropped, never sent plain: a sealed
    // transfer's status is part of the session (SyncChannel::sealLine).
    if (!self->channel_.sealLine(line)) {
      LOG_ERR(kLogTag, "status line dropped, no session: %s", line);
      return;
    }
    std::strncpy(out, self->channel_.line(), sizeof(out) - 1);
    out[sizeof(out) - 1] = '\0';
  }
  freeink::BlePositionServer::getInstance().sendTransferStatus(out);
}

void WalletSyncLink::probeHostStack(const char* step, const uint8_t op, const uint8_t innerOp) {
#if LOG_LEVEL >= 2
  // The high-water mark is a lifetime minimum, so one number at the end of a
  // transfer (MapTransferReceiver's "done" line) cannot say which step spent
  // the stack. Logging each new minimum with the step that set it can: the
  // connect and MTU exchange show up as the "frame in" baseline, the Noise
  // handshake and each GCM open as "channel", the chunk's SD and ingest work as
  // "receiver" (T-2116). A few lines per link: only a new low prints.
  //
  // Debug builds only (LOG_LEVEL 2): its own frame and the log calls below sit
  // on the very stack it measures, on chips where that stack is tight, so a
  // release build carries none of it.
  const uint32_t free = uxTaskGetStackHighWaterMark(nullptr);
  if (free >= stackLogged_) return;
#if defined(ESP_PLATFORM) && defined(CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE)
  // Which frames were live at that low: the words just above the high-water
  // boundary are what the deepest call left behind, and the code addresses
  // among them are its callers' return addresses, deepest first. Symbolise
  // them with nm against this build's ELF, 0x400xxxxx against the chip's ROM
  // ELF. Stale words: anything that ran since the low may have overwritten
  // some, so it is a lead, not a backtrace.
  //
  // Read BEFORE anything is logged and formatted by hand: vsnprintf from here
  // could reach down into the very words being read and overwrite them. This
  // frame and esp_ptr_executable()'s still sit below the caller, so when the
  // low is less than about 1 KB under the calling step the top of the window
  // holds the probe's own live callers, not the deepest call's leftovers. The
  // scan stops at the top of this task's stack (the NimBLE host task, sized by
  // CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE in bytes).
  char line[16 * 9 + 1];
  size_t at = 0;
  if (const uint8_t* base = pxTaskGetStackStart(nullptr); base != nullptr) {
    const uint32_t from = (free + 3u) & ~3u;
    const uint32_t to = std::min<uint32_t>(from + 1024u, CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE) & ~3u;
    unsigned found = 0;
    for (uint32_t off = from; off + 4u <= to && found < 16; off += 4u) {
      uint32_t v;
      std::memcpy(&v, base + off, sizeof(v));
#if defined(__XTENSA__)
      // A windowed call stores its return address with the window size in the
      // top two bits (01, 10, 11). A word whose top bits are 00 is a length, a
      // counter or a zero; masking it to 0x4... would read as a ROM address.
      if ((v >> 30) == 0u) continue;
      const uint32_t pc = (v & 0x3FFFFFFFu) | 0x40000000u;
#else
      const uint32_t pc = v;
#endif
      if (!esp_ptr_executable(reinterpret_cast<const void*>(pc))) continue;
      line[at++] = ' ';
      for (int nib = 7; nib >= 0; --nib) line[at++] = "0123456789abcdef"[(pc >> (nib * 4)) & 0xFu];
      ++found;
    }
  }
  line[at] = '\0';
#endif
  LOG_INF(kLogTag, "host stack min %lu B after %s, frame #%lu op 0x%02x inner 0x%02x", static_cast<unsigned long>(free),
          step, static_cast<unsigned long>(frameCount_), static_cast<unsigned>(op), static_cast<unsigned>(innerOp));
#if defined(ESP_PLATFORM) && defined(CONFIG_BT_NIMBLE_HOST_TASK_STACK_SIZE)
  LOG_INF(kLogTag, "host stack low trace (deepest first):%s", line);
#endif
  // This call and its two log lines sit deeper than the step that called it.
  // If they set a new low themselves, the next probe would blame its own step
  // for it -- so take whatever they spent as already reported.
  stackLogged_ = uxTaskGetStackHighWaterMark(nullptr);
#else
  (void)step;
  (void)op;
  (void)innerOp;
#endif
}

void WalletSyncLink::onFrame(const uint8_t* data, const size_t len) {
  ++frameCount_;
  probeHostStack("frame in", len > 0 ? data[0] : 0, 0);
  // Bracketed for the sender-quiet close: a frame being handled -- the last
  // chunk's CRC pass can hold the host task for seconds -- is never quiet, and
  // quiet is counted from when its handling ended.
  frameInProgress_ = true;
  handleFrame(data, len);
  lastFrameEndMs_ = millis();
  frameInProgress_ = false;
}

void WalletSyncLink::handleFrame(const uint8_t* data, const size_t len) {
  if (data == nullptr || len == 0) return;
  auto& ble = freeink::BlePositionServer::getInstance();
  const uint8_t op = data[0];
  if (op != syncchannel::kOpPair && op != syncchannel::kOpOpen && op != syncchannel::kOpSealed) {
    // A tile push, or an old app's plaintext wallet push. Neither belongs here.
    ble.sendTransferStatus("ERR sealed frames only");
    return;
  }

  char out[syncchannel::kMaxOutLineLen + 1];
  out[0] = '\0';
  size_t innerLen = 0;
  {
    Lock l(lock_);
    // Under the lock, so closeAccept() on the activity task cannot land between
    // this check and the session it would have refused.
    const walletaccept::FrameGate g =
        walletaccept::gateFrame(op == syncchannel::kOpOpen, covered_, acceptOpen_, admittedSync_);
    if (g != walletaccept::FrameGate::Pass) {
      const char* why = walletaccept::refusalLine(g);
      LOG_INF(kLogTag, "frame 0x%02x refused: %s", static_cast<unsigned>(op), why);
      std::strncpy(out, why, sizeof(out) - 1);
      out[sizeof(out) - 1] = '\0';
    } else {
      const uint32_t t0 = micros();
      const syncchannel::Outcome o = channel_.onFrame(data, len, millis());
      const uint32_t took = micros() - t0;
      probeHostStack("channel", op,
                     o == syncchannel::Outcome::DeliverInner && channel_.innerLen() > 0 ? channel_.inner()[0] : 0);
      if (op != syncchannel::kOpSealed) {
        LOG_INF(kLogTag, "%s handshake: %s (%lu us)", op == syncchannel::kOpPair ? "pairing" : "sync",
                channel_.line()[0] == 'N' ? "ok" : channel_.line(), static_cast<unsigned long>(took));
      }
      if (op == syncchannel::kOpOpen && channel_.sessionOpen()) admittedSync_ = true;
      // Bookkeeping for the pairing screen only (pairingsLanded()); nothing
      // here decides whether a frame is accepted.
      if (op == syncchannel::kOpSealed && pairAwaitingProof_ && o == syncchannel::Outcome::Reply &&
          std::strncmp(channel_.line(), "NXS ", 4) == 0) {
        pairingsLanded_.fetch_add(1);
        LOG_INF(kLogTag, "pairing landed");
      }
      // Time first, flag second: the main task reads the two without the lock,
      // and a flag seen before its time would read as already expired.
      const bool armed = op == syncchannel::kOpPair && o == syncchannel::Outcome::Reply &&
                         std::strncmp(channel_.line(), "NX2 ", 4) == 0;
      if (armed) pairArmedMs_ = millis();
      pairAwaitingProof_ = armed;
      // The cap refuses a NEW transfer, never one in flight: a BEGIN past it is
      // answered sealed and the accept closes, which ends the session. Checked
      // here, after the frame opened, because the opcode is inside the seal.
      bool capRefused = false;
      if (o == syncchannel::Outcome::DeliverInner && channel_.inner()[0] == maptransfer::kOpBegin &&
          !walletaccept::newTransferAllowed(walletaccept::elapsedMs(millis(), riderInputMs_))) {
        capRefused = true;
        if (channel_.sealLine(walletaccept::kCapRefusalLine)) {
          std::strncpy(out, channel_.line(), sizeof(out) - 1);
          out[sizeof(out) - 1] = '\0';
        }
        closeAcceptLocked("the cap ran out; a new transfer refused");
      }
      sessionLive_ = channel_.sessionOpen();
      if (walletaccept::closesOnSessionEnd(acceptOpen_, admittedSync_, sessionLive_)) {
        acceptOpen_ = false;
        admittedSync_ = false;
        LOG_INF(kLogTag, "accept closed: %s",
                channel_.endedByDone() ? "the sender said done" : "the sync it admitted ended on a live link");
      }
      if (capRefused) {
        // Nothing to deliver; `out` already holds the sealed refusal.
      } else if (o == syncchannel::Outcome::Reply) {
        std::strncpy(out, channel_.line(), sizeof(out) - 1);
        out[sizeof(out) - 1] = '\0';
      } else if (o == syncchannel::Outcome::DeliverInner) {
        innerLen = channel_.innerLen();
        std::memcpy(inner_, channel_.inner(), innerLen);
      }
    }
  }
  if (out[0] != '\0') {
    if (std::strncmp(out, "ERR ", 4) == 0) LOG_ERR(kLogTag, "channel refused: %s", out + 4);
    ble.sendTransferStatus(out);
    probeHostStack("reply sent", op, 0);
  }
  if (innerLen > 0) {
    receiver_.deliverFrame(inner_, innerLen);
    probeHostStack("receiver", op, inner_[0]);
  } else if (!sessionLive_ && receiver_.status().active) {
    // The session is gone (the accept closed, or a bad frame ended it) and a
    // transfer was still in flight. Drop it now, on this task -- the receiver's
    // link-down belongs to the host task (MapTransferReceiver.cpp,
    // disconnectTrampoline) -- rather than leave it active until the phone
    // disconnects or the 30 s stale reclaim.
    LOG_INF(kLogTag, "session ended under a transfer; dropping it");
    receiver_.linkDown();
  }
}

void WalletSyncLink::setCovered(const bool covered) {
  // Covered first, then the close: a frame in between must already read busy.
  covered_ = covered;
  if (covered) closeAccept("a screen covers the list");
}

void WalletSyncLink::endPairing() {
  if (!running_) return;
  Lock l(lock_);
  channel_.killCode();
  if (!channel_.sessionOpen()) channel_.onDisconnect();
  pairAwaitingProof_ = false;
}

bool WalletSyncLink::openAccept() {
  if (!running_) return false;
  Lock l(lock_);
  if (!walletaccept::canOpen(true, channel_.table().count)) {
    LOG_INF(kLogTag, "accept not opened: no paired phone");
    return false;
  }
  acceptOpen_ = true;
  admittedSync_ = false;
  riderInputMs_ = millis();
  // No frame yet under this accept; quiet only counts once a sync is admitted,
  // and the OPEN that admits one sets this again.
  lastFrameEndMs_ = millis();
  // The numbers in the log, so a capture says which cap ran -- a bench build
  // can shorten it (WalletAcceptDecide.h, WALLET_ACCEPT_CAP_MS).
  LOG_INF(kLogTag, "accept open: cap %lu s, grace %lu s, sender quiet %lu s",
          static_cast<unsigned long>(walletaccept::kCapMs / 1000u),
          static_cast<unsigned long>(walletaccept::kCapGraceMs / 1000u),
          static_cast<unsigned long>(walletaccept::kSenderQuietMs / 1000u));
  return true;
}

void WalletSyncLink::closeAccept(const char* why) {
  if (!running_) return;
  Lock l(lock_);
  closeAcceptLocked(why);
}

void WalletSyncLink::closeAcceptLocked(const char* why) {
  if (!acceptOpen_) return;
  acceptOpen_ = false;
  admittedSync_ = false;
  // A sync session running now ends here: its next sealed frame reads "no
  // session". Only a sync session -- a pairing in progress is not the accept's
  // to end. The receiver is not touched from this task: its link-down runs on
  // the host task, on the phone's next frame (onFrame, "session ended under a
  // transfer") or on its disconnect (MapTransferReceiver::disconnectTrampoline).
  if (channel_.sessionOpen()) channel_.onDisconnect();
  sessionLive_ = false;
  LOG_INF(kLogTag, "accept closed: %s", why);
}

bool WalletSyncLink::issueCode(const uint32_t nowMs) {
  if (!running_) return false;
  Lock l(lock_);
  // A pairing still waiting for its PAIRED belongs to the old code. Ended here,
  // so it cannot land after the screen has re-based its "landed" count on the new
  // code and be shown as that code's success (review, 2026-12-01).
  if (!channel_.sessionOpen()) channel_.onDisconnect();
  pairAwaitingProof_ = false;
  return channel_.issueCode(nowMs);
}

bool WalletSyncLink::codeAlive(const uint32_t nowMs) {
  if (!running_) return false;
  Lock l(lock_);
  return channel_.codeAlive(nowMs);
}

bool WalletSyncLink::qrText(const uint32_t nowMs, char* out, const size_t cap) {
  if (!running_) return false;
  Lock l(lock_);
  return channel_.qrText(nowMs, out, cap);
}

bool WalletSyncLink::pairingInProgress() const {
  return pairAwaitingProof_.load() && millis() - pairArmedMs_.load() < syncchannel::kCodeLifetimeMs;
}

void WalletSyncLink::killCode() {
  if (!running_) return;
  Lock l(lock_);
  channel_.killCode();
  pairAwaitingProof_ = false;
}

uint8_t WalletSyncLink::pairedCount() {
  if (!running_) {
    syncchannel::PairedPhones table;
    syncstore::loadTable(table);
    return table.count;
  }
  Lock l(lock_);
  return channel_.table().count;
}

bool WalletSyncLink::forgetAllPhones() {
  if (!running_) return false;
  Lock l(lock_);
  while (channel_.table().count > 0) channel_.forgetPhone(0);
  pairAwaitingProof_ = false;  // forgetPhone() ended any pending pairing session
  // forgetPhone() ends any session. Only reachable from the pairing screen,
  // which closed the accept on the way in; kept consistent anyway so moving
  // the forget elsewhere cannot leave a stale mirror behind.
  sessionLive_ = false;
  acceptOpen_ = false;
  admittedSync_ = false;
  return syncstore::saveTable(channel_.table());
}

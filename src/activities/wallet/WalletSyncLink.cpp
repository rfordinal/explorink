#include "WalletSyncLink.h"

#include <Arduino.h>
#include <BlePositionServer.h>
#include <HalPowerManager.h>
#include <Logging.h>

#include <cstring>

#include "SyncCryptoDevice.h"
#include "SyncPairingStore.h"
#include "WalletAcceptDecide.h"
#include "WalletCryptoDevice.h"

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
  if (active) wallet::Session::instance().touch();
  ble.serviceAdvertising(active);
  ble.flushTransferStatus();
}

void WalletSyncLink::frameTrampoline(void* ctx, const uint8_t* data, const size_t len) {
  static_cast<WalletSyncLink*>(ctx)->onFrame(data, len);
}

void WalletSyncLink::disconnectTrampoline(void* ctx) {
  auto* self = static_cast<WalletSyncLink*>(ctx);
  {
    Lock l(self->lock_);
    self->channel_.onDisconnect();
    if (walletaccept::closesOnDisconnect(self->acceptOpen_, self->admittedSync_)) {
      self->acceptOpen_ = false;
      LOG_INF(kLogTag, "accept closed: the sync it admitted ended");
    }
    self->admittedSync_ = false;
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

void WalletSyncLink::onFrame(const uint8_t* data, const size_t len) {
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
    const walletaccept::FrameGate g = walletaccept::gateFrame(op == syncchannel::kOpOpen, covered_, acceptOpen_);
    if (g != walletaccept::FrameGate::Pass) {
      const char* why = walletaccept::refusalLine(g);
      LOG_INF(kLogTag, "frame 0x%02x refused: %s", static_cast<unsigned>(op), why);
      std::strncpy(out, why, sizeof(out) - 1);
      out[sizeof(out) - 1] = '\0';
    } else {
      const uint32_t t0 = micros();
      const syncchannel::Outcome o = channel_.onFrame(data, len, millis());
      const uint32_t took = micros() - t0;
      if (op != syncchannel::kOpSealed) {
        LOG_INF(kLogTag, "%s handshake: %s (%lu us)", op == syncchannel::kOpPair ? "pairing" : "sync",
                channel_.line()[0] == 'N' ? "ok" : channel_.line(), static_cast<unsigned long>(took));
      }
      if (op == syncchannel::kOpOpen && channel_.sessionOpen()) admittedSync_ = true;
      if (o == syncchannel::Outcome::Reply) {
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
  }
  if (innerLen > 0) receiver_.deliverFrame(inner_, innerLen);
}

void WalletSyncLink::setCovered(const bool covered) {
  if (covered) closeAccept("a screen covers the list");
  covered_ = covered;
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
  LOG_INF(kLogTag, "accept open");
  return true;
}

void WalletSyncLink::closeAccept(const char* why) {
  if (!running_) return;
  Lock l(lock_);
  if (!acceptOpen_) return;
  acceptOpen_ = false;
  admittedSync_ = false;
  // A sync session running now ends here: its next sealed frame reads "no
  // session". Only a sync session -- a pairing in progress is not the accept's
  // to end. The receiver is not touched from this task: its link-down runs on
  // the host task (MapTransferReceiver::disconnectTrampoline), and the phone
  // disconnects once its frames are refused.
  if (channel_.sessionOpen()) channel_.onDisconnect();
  LOG_INF(kLogTag, "accept closed: %s", why);
}

bool WalletSyncLink::issueCode(const uint32_t nowMs) {
  if (!running_) return false;
  Lock l(lock_);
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

void WalletSyncLink::killCode() {
  if (!running_) return;
  Lock l(lock_);
  channel_.killCode();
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
  return syncstore::saveTable(channel_.table());
}

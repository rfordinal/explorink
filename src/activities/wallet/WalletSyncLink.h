#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>

#include <atomic>
#include <cstdint>

#include "SyncChannel.h"
#include "activities/map/MapTransferReceiver.h"

class GfxRenderer;

// The wallet screen's BLE link: the server, the sync channel, and a transfer
// receiver that only ever sees sealed frames (T-2098).
//
// The map and tile sync screens run the BLE server for tiles and position, and
// refuse wallet documents ("not paired"). This is the other owner: while the
// wallet list is up, the server runs here instead, every frame goes through
// SyncChannel first, and only a frame that opened inside a paired phone's
// session reaches the receiver (docs/sync-channel.md, "Where the channel
// lives"). Plain transfer frames are refused here -- tiles have their own
// screens.
//
// ## Threads
//
// Frames and disconnects arrive on the NimBLE host task. Codes, the QR text,
// forgetting and service() run on the activity task. The channel is guarded by
// one FreeRTOS mutex; the receiver has its own gate (MapTransferGate.h). The
// lock is never held across a call into the receiver, because the receiver
// answers through sealTrampoline(), which takes the lock again.
//
// ## Not here yet: the explicit accept
//
// T-2097 rule 1 says a document lands only after the rider accepts it on this
// screen. That act is T-2097's. Until it exists, a paired phone may push while
// the unlocked wallet list (or the pairing screen) is open, and the 120 s idle
// lock ends that by leaving the screen.
class WalletSyncLink {
 public:
  explicit WalletSyncLink(const GfxRenderer* renderer);
  ~WalletSyncLink();

  WalletSyncLink(const WalletSyncLink&) = delete;
  WalletSyncLink& operator=(const WalletSyncLink&) = delete;

  // Brings BLE up and loads the device key and the paired phones. False leaves
  // nothing running.
  bool start();
  void stop();
  bool running() const { return running_; }

  // Once per activity loop: advertising restarts and parked status lines.
  void service();

  // A viewer or code screen covers the list: refuse new handshakes and frames
  // until it is back, so nothing rewrites the manifest under a document being
  // read.
  void setAccepting(bool accepting) { accepting_ = accepting; }

  bool issueCode(uint32_t nowMs);
  bool codeAlive(uint32_t nowMs);
  bool qrText(uint32_t nowMs, char* out, size_t cap);
  void killCode();
  uint8_t pairedCount();
  bool forgetAllPhones();

  MapTransferReceiver::Status transferStatus() const { return receiver_.status(); }

 private:
  static void frameTrampoline(void* ctx, const uint8_t* data, size_t len);
  static void disconnectTrampoline(void* ctx);
  static void sealTrampoline(void* ctx, const char* line);

  void onFrame(const uint8_t* data, size_t len);

  struct Lock {
    explicit Lock(SemaphoreHandle_t m) : m_(m) { xSemaphoreTake(m_, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(m_); }
    SemaphoreHandle_t m_;
  };

  MapTransferReceiver receiver_;
  syncchannel::Channel channel_;
  SemaphoreHandle_t lock_ = nullptr;
  bool running_ = false;
  std::atomic<bool> accepting_{true};
  // The opened inner frame, copied out of the channel so the lock can be
  // released before the receiver runs. Host task only.
  uint8_t inner_[syncchannel::kMaxInnerLen] = {};
};

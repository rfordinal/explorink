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
// ## The explicit accept (T-2097)
//
// A paired phone gets a sync session only while the rider has opened the
// accept on the wallet list: off at start, opened by a deliberate Select,
// closed by the end of the sync it admitted (the phone's DONE, or the session
// ending any other way), by any screen covering the list, by the screen going
// away -- and, for a sender that never ends it, by a cap measured from the
// rider's last button press and by a short sender-quiet close. WalletAcceptDecide.h
// has the rules and the numbers. Pairing needs no accept -- it is its own act.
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

  // Once per activity loop: advertising restarts, parked status lines, and the
  // accept's cap and sender-quiet close (WalletAcceptDecide.h, checkExpiry).
  void service();

  // A button press on the wallet list. Restarts the accept's cap: the cap
  // measures how long ago the rider was last there, and only the rider moves it.
  void noteRiderInput(uint32_t nowMs);

  // A viewer or code screen covers the list: refuse new handshakes and frames
  // ("wallet busy") until it is back, so nothing rewrites the manifest under a
  // document being read. Covering also closes the accept: coming back is not a
  // new "yes".
  void setCovered(bool covered);

  // The rider's "receiving now". openAccept() is the only way a sync session
  // can start (WalletAcceptDecide.h). closeAccept() also ends a sync session
  // already running, so no sealed frame outlives the accept; the receiver then
  // drops its .part on the phone's next frame or its disconnect, whichever
  // comes first, as for any cut link.
  bool openAccept();
  void closeAccept(const char* why);
  bool acceptOpen() const { return acceptOpen_; }

  // Leaving the pairing screen: a pairing whose handshake finished but whose
  // PAIRED frame has not arrived must not complete from the list. Ends any
  // session that is not a sync session.
  void endPairing();

  bool issueCode(uint32_t nowMs);
  bool codeAlive(uint32_t nowMs);
  bool qrText(uint32_t nowMs, char* out, size_t cap);
  void killCode();
  uint8_t pairedCount();
  bool forgetAllPhones();
  // How many pairings have completed on this link since start(): the phone's
  // sealed PAIRED was answered "OK paired". The pairing screen compares it with
  // the value it saw when it issued its code. The paired count cannot answer
  // that question, because a phone that pairs again leaves the count where it
  // was (PairedPhones::add, "Already there is success"), and the screen then
  // read a success as "Code expired" (T-2119).
  uint32_t pairingsLanded() const { return pairingsLanded_.load(); }
  // Between the handshake (which spends the code) and the phone's PAIRED. Without
  // it the screen showed "Code expired" for that moment, the same false failure.
  // Bounded by the code's own lifetime: a stranger may send a valid first
  // handshake message with no psk, take the NX2 and then say nothing, and the
  // rider's screen must not read "Checking" for as long as that link stays up
  // (review, 2026-12-01). After that it reads as the spent code it is.
  bool pairingInProgress() const;

  MapTransferReceiver::Status transferStatus() const { return receiver_.status(); }

 private:
  static void frameTrampoline(void* ctx, const uint8_t* data, size_t len);
  static void disconnectTrampoline(void* ctx);
  static void sealTrampoline(void* ctx, const char* line);

  void onFrame(const uint8_t* data, size_t len);
  void handleFrame(const uint8_t* data, size_t len);
  // closeAccept()'s body, with lock_ already held.
  void closeAcceptLocked(const char* why);
  // T-2116: log the host task's stack high-water mark whenever it has dropped
  // since the last call, naming the step that dropped it. Host task only.
  void probeHostStack(const char* step, uint8_t op, uint8_t innerOp);

  struct Lock {
    explicit Lock(SemaphoreHandle_t m) : m_(m) { xSemaphoreTake(m_, portMAX_DELAY); }
    ~Lock() { xSemaphoreGive(m_); }
    SemaphoreHandle_t m_;
  };

  MapTransferReceiver receiver_;
  syncchannel::Channel channel_;
  SemaphoreHandle_t lock_ = nullptr;
  bool running_ = false;
  std::atomic<bool> covered_{false};
  // Written under lock_ only, so a frame's gate check and the channel step it
  // guards see one value. Atomic because the activity reads it unlocked to
  // repaint the row.
  std::atomic<bool> acceptOpen_{false};
  // An OPEN went through while the accept was open: the end of that session --
  // a disconnect, or the session dying on a live link -- closes the accept, and
  // a second OPEN under the same accept is refused. Under lock_.
  bool admittedSync_ = false;
  // Mirror of channel_.sessionOpen(), written under lock_ after every channel
  // step, read unlocked by service(): a receiver left "active" by a session
  // that already ended must not hold the idle lock off.
  std::atomic<bool> sessionLive_{false};
  // The cap's anchor: millis() of the Select that opened the accept, or of the
  // rider's last press after it. Written on the activity task only. No frame
  // ever writes it -- that is the whole point of the cap.
  std::atomic<uint32_t> riderInputMs_{0};
  // When the host task last finished handling a frame, and whether it is in
  // one now. The sender-quiet close reads both from the activity task.
  std::atomic<uint32_t> lastFrameEndMs_{0};
  std::atomic<bool> frameInProgress_{false};
  // The opened inner frame, copied out of the channel so the lock can be
  // released before the receiver runs. Host task only.
  uint8_t inner_[syncchannel::kMaxInnerLen] = {};
  // probeHostStack()'s state. Host task only. UINT32_MAX = nothing logged yet
  // in this link's life, so the first call always prints the baseline.
  uint32_t stackLogged_ = UINT32_MAX;
  uint32_t frameCount_ = 0;
  // A PAIR handshake was answered (NX2) and its sealed PAIRED is the next frame.
  // Under lock_. Inferred from the channel's public replies, not its private
  // state: a sealed answer (NXS) to that next frame is "OK paired" and every
  // refusal on that path is plain "ERR" (SyncChannel.h, onSealed, PairPending).
  // Atomic because the pairing screen reads it unlocked to say "checking".
  std::atomic<bool> pairAwaitingProof_{false};
  std::atomic<uint32_t> pairArmedMs_{0};
  std::atomic<uint32_t> pairingsLanded_{0};
};

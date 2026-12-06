#pragma once

#include <cstdint>

// The rider's "receiving now" (T-2097): which sync-channel frames the wallet
// screen lets through, and when the accept closes on its own. Lifted out of
// WalletSyncLink.cpp so the host can reach it (test/wallet/WalletAcceptTest.cpp);
// the link itself needs NimBLE and FreeRTOS and links on no host.
//
// **Three acts, and they stay three** (docs/sync-channel.md): pairing a phone,
// opening the gate, accepting a transfer. Before this, a paired phone could push
// whenever the unlocked list was up, so standing on the screen was the accept.
// Now the accept is its own act: a row on the list, Select on it.
//
// What is gated is the OPEN handshake, not the transfer frames. A sync session
// exists only after an OPEN, so refusing OPEN refuses every transfer -- and a
// pairing (PAIR, then one sealed PAIRED) never needs the accept, because pairing
// is a different act. Closing the accept ends a sync session already running
// (WalletSyncLink::closeAccept), so the next sealed frame reads "no session".
// One frame the host task had already opened can still reach the receiver
// after the close; it is part of a sync the rider did accept.
namespace walletaccept {

enum class FrameGate : uint8_t {
  Pass,
  // A document or a code screen covers the list: nothing may rewrite the
  // manifest under what the rider is reading. Every frame, pairing included.
  Busy,
  // The rider has not said yes. Its own answer, not "busy": a sender has to
  // tell "the rider is reading something, wait" from "ask the rider".
  NotAccepted,
};

// Busy before NotAccepted: a covered screen refuses everything, and saying "not
// accepted" there would send the rider to a row they cannot see.
//
// `admittedSync`: this accept already let one OPEN through. A second OPEN is
// refused even on the same link, so "one accept, one sync" holds against a
// phone that never disconnects -- otherwise it could sync again and again, and
// every transfer would hold the idle lock off for ever.
inline FrameGate gateFrame(const bool openHandshake, const bool covered, const bool acceptOpen,
                           const bool admittedSync) {
  if (covered) return FrameGate::Busy;
  if (openHandshake && (!acceptOpen || admittedSync)) return FrameGate::NotAccepted;
  return FrameGate::Pass;
}

// The status line for a refusal. Under 20 characters: it goes out plain, before
// any session exists, on the status characteristic.
inline const char* refusalLine(const FrameGate g) {
  switch (g) {
    case FrameGate::Busy:
      return "ERR wallet busy";
    case FrameGate::NotAccepted:
      return "ERR not accepted";
    case FrameGate::Pass:
      break;
  }
  return nullptr;
}

// A link went down. The accept closes when it admitted a sync on that link: the
// sync has ended, and the next one is a new "yes". A link that only connected,
// scanned or paired leaves it open -- a phone's background connect must not
// spend the rider's accept before the real push arrives.
inline bool closesOnDisconnect(const bool acceptOpen, const bool admittedSync) { return acceptOpen && admittedSync; }

// The same rule when the link stays up: the admitted session ended without a
// disconnect -- the phone's DONE (SyncChannel.h, kInnerDone: the normal way a
// sync ends), a bad sealed frame, a PAIR on the same link, a forgotten phone. The accept is spent then too, and must
// say so: an "on" row that refuses every OPEN is the lie the row exists to avoid (review, 2026-11-28).
inline bool closesOnSessionEnd(const bool acceptOpen, const bool admittedSync, const bool sessionOpen) {
  return acceptOpen && admittedSync && !sessionOpen;
}

// The row's Select. Opening with no phone paired is refused: nobody could use
// it, and an "on" row that nothing can reach reads as a broken sync.
inline bool canOpen(const bool linkUp, const uint8_t pairedPhones) { return linkUp && pairedPhones > 0; }

// ---------------------------------------------------------------------------
// How long an accept lives when the sender does not end it (T-2097, decided
// 2026-11-28, docs/sync-channel.md "How the accept closes").
//
// "One accept, one sync" is one session, and only the sender ends a session.
// DONE is the honest sender's end. These two bound the rest, and they do
// different jobs:
//
// - **The cap is the defence.** It is measured from the rider's last button
//   press on the wallet list -- the Select that opened the accept, or any press
//   after it -- and **no arriving frame moves it**. A cap that traffic extends
//   is the idle lock that already exists, and that one a sending phone holds
//   off for ever (WalletSyncLink::service()). Past the cap no NEW transfer
//   starts; one in flight may finish, up to kCapGraceMs more, so a legitimate
//   long sync loses at most the document it was not yet sending.
// - **Sender quiet is comfort.** No frame for kSenderQuietMs after a sync was
//   admitted: the phone walked off, the app died, the sender finished and forgot
//   DONE. A trickle of frames defeats it, which is why it is not the defence.
//
// Neither is a second idle lock. Each one **closes the accept**, which ends the
// session; the key then dies by the idle lock as it always has. Nothing here
// expires the key under a transfer the session still carries.

// Generous on purpose. Measured 2026-11-28: a 912 KB tree is about 85 s on an
// S3, an 849 KB one about 2 minutes on a C3 at 7.3 KB/s
// (docs/sync-channel.md, "On the boards"). A wallet of ten documents is
// minutes, a slow link tens of minutes, and a rider who stays with the device
// pushes the cap on with any button. A cap that cuts a first sync in half gets
// turned off.
//
// WALLET_ACCEPT_CAP_MS and WALLET_ACCEPT_CAP_GRACE_MS exist for one reason: a
// bench run of W69 cannot wait 30 minutes per case. Set them only through
// PLATFORMIO_BUILD_FLAGS on a test build, never in platformio.ini -- a release
// with a short cap is the cap that halves a first sync.
#ifndef WALLET_ACCEPT_CAP_MS
#define WALLET_ACCEPT_CAP_MS (30u * 60u * 1000u)
#endif
#ifndef WALLET_ACCEPT_CAP_GRACE_MS
#define WALLET_ACCEPT_CAP_GRACE_MS (10u * 60u * 1000u)
#endif
inline constexpr uint32_t kCapMs = WALLET_ACCEPT_CAP_MS;
// How long a transfer that began before the cap may run after it. At the C3's
// 7.3 KB/s that is about 4.3 MB, far above any wallet asset; past it, the
// transfer is cut too, so a sender trickling one transfer for ever is bounded
// as well. The absolute ceiling is kCapMs + kCapGraceMs from the last press.
inline constexpr uint32_t kCapGraceMs = WALLET_ACCEPT_CAP_GRACE_MS;
// Seconds, not minutes. Measured from the END of the last frame's handling,
// not its arrival: the last chunk of a transfer holds its ATT response for the
// whole CRC pass, up to about 15 s for an 8 MB file (MapTransferReceiver.cpp,
// "30 s ATT transaction budget"), and the sender cannot send while it waits.
// A frame being handled never counts as quiet at all.
inline constexpr uint32_t kSenderQuietMs = 20u * 1000u;

// Time since an anchor another task writes. `now` and the anchor are read
// without one lock, so the anchor can be LATER than `now`: the activity task
// reads millis(), then the host task finishes a frame and stores a newer
// lastFrameEnd (or the reverse for a rider press). Plain `now - since` then
// wraps to about 4.29e9 and fires the cap or the quiet close in the middle of
// a sync (review, 2026-11-29). A negative gap is "just now", so 0. Wrap-safe
// for gaps under 24 days; the accept never lives past kCapMs + kCapGraceMs.
inline uint32_t elapsedMs(const uint32_t now, const uint32_t since) {
  const int32_t d = static_cast<int32_t>(now - since);
  return d > 0 ? static_cast<uint32_t>(d) : 0u;
}

// Whether a transfer may START now. Asked for a sealed BEGIN only: a chunk or
// an abort of a transfer already running is never refused by the cap.
inline bool newTransferAllowed(const uint32_t msSinceRiderInput) { return msSinceRiderInput < kCapMs; }

enum class Expiry : uint8_t {
  Keep,
  // The sender went quiet inside an admitted sync.
  SenderQuiet,
  // Past the cap with no transfer running: nothing to finish.
  Cap,
  // Past the cap and its grace: a transfer still running is cut.
  CapAndGrace,
};

struct AcceptClock {
  bool acceptOpen = false;
  // An OPEN went through under this accept.
  bool admittedSync = false;
  // The receiver holds a transfer (MapTransferReceiver::Status::active).
  bool transferActive = false;
  // The host task is inside a frame's handling right now.
  bool frameInProgress = false;
  uint32_t msSinceRiderInput = 0;
  uint32_t msSinceLastFrame = 0;
};

// Asked once per activity loop. Cap before quiet: the defence names itself in
// the log when both hold.
inline Expiry checkExpiry(const AcceptClock& c) {
  if (!c.acceptOpen) return Expiry::Keep;
  if (c.msSinceRiderInput >= kCapMs + kCapGraceMs) return Expiry::CapAndGrace;
  if (c.msSinceRiderInput >= kCapMs && !c.transferActive && !c.frameInProgress) return Expiry::Cap;
  if (c.admittedSync && !c.frameInProgress && c.msSinceLastFrame >= kSenderQuietMs) return Expiry::SenderQuiet;
  return Expiry::Keep;
}

// For the log line. Short; it is a reason, not a sentence.
inline const char* expiryReason(const Expiry e) {
  switch (e) {
    case Expiry::SenderQuiet:
      return "the sender went quiet";
    case Expiry::Cap:
      return "the cap ran out";
    case Expiry::CapAndGrace:
      return "the cap and its grace ran out";
    case Expiry::Keep:
      break;
  }
  return nullptr;
}

// The sealed answer to a BEGIN refused by the cap. Sealed, because a session
// exists; under 20 characters like the other refusals.
inline constexpr const char* kCapRefusalLine = "ERR accept expired";

// The sealed line the device sends when IT closes the accept under a live
// session, so the sender can tell "ask the rider again" from a broken session.
// Without it a sender learns of the cap only from its next BEGIN, which reads
// "ERR no session" -- measured on an X3, 2026-11-29: service() closes the accept
// on the loop after the last transfer, long before the next BEGIN arrives, so
// the BEGIN refusal above is reachable only in a narrow race.
inline const char* expiryLine(const Expiry e) {
  switch (e) {
    case Expiry::Cap:
    case Expiry::CapAndGrace:
      return kCapRefusalLine;
    case Expiry::SenderQuiet:
      return "ERR sync idle";
    case Expiry::Keep:
      break;
  }
  return nullptr;
}

}  // namespace walletaccept

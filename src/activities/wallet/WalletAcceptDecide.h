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
//
// **There is no timer of its own, on purpose.** The window is as long as the
// sync, and a 912 KB tree is minutes (docs/sync-channel.md, "On the boards").
// What ends an accept nobody uses is the wallet's idle lock, which leaves the
// screen and takes the link down -- and which a transfer in flight already holds
// off (WalletSyncLink::service()). A second timer would be a second thing that
// can expire under a transfer.
inline bool closesOnDisconnect(const bool acceptOpen, const bool admittedSync) { return acceptOpen && admittedSync; }

// The same rule when the link stays up: the admitted session ended without a
// disconnect -- a bad sealed frame, a PAIR on the same link, a forgotten
// phone. The accept is spent then too, and must say so: an "on" row that
// refuses every OPEN is the lie the row exists to avoid (review, 2026-11-28).
inline bool closesOnSessionEnd(const bool acceptOpen, const bool admittedSync, const bool sessionOpen) {
  return acceptOpen && admittedSync && !sessionOpen;
}

// The row's Select. Opening with no phone paired is refused: nobody could use
// it, and an "on" row that nothing can reach reads as a broken sync.
inline bool canOpen(const bool linkUp, const uint8_t pairedPhones) { return linkUp && pairedPhones > 0; }

}  // namespace walletaccept

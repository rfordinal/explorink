#pragma once

#include <cstdint>

#include "activities/Activity.h"

class WalletSyncLink;

// Pairing a phone with this device's wallet: the QR code (T-2098, step 2).
//
// The first of the three acts in docs/sync-channel.md ("Three acts, and they stay
// three"): pairing a phone, opening the gate, accepting a transfer. This screen
// is behind the gate already (it opens from the wallet list), and pairing here
// unlocks nothing and accepts nothing -- it only teaches the device one phone's
// public key.
//
// ## The channel is the wallet list's
//
// WalletActivity owns the BLE link (WalletSyncLink) and keeps it up while this
// screen covers it, so a PAIR frame sent while the code is on the panel reaches
// the same Channel that issued it. `link` is nullptr when BLE did not come up,
// and the screen says pairing is unavailable.
//
// ## Buttons
//
//   CONFIRM   a new code (always a new secret -- a code is never shown twice)
//   RIGHT     forget every paired phone: asks first, OK forgets, BACK keeps
//   BACK      back to the wallet list; the code dies with the screen
class WalletPairActivity final : public Activity {
 public:
  WalletPairActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, WalletSyncLink* link);

  void onEnter() override;
  void onExit() override;
  void loop() override;

 private:
  void issue();
  void renderScreen(HalDisplay::RefreshMode mode);

  WalletSyncLink* link_;
  // The count when the screen last drew, so a pairing that lands while the
  // code is up repaints with the new number.
  uint8_t shownPaired_ = 0;
  // What the panel shows now, so loop() repaints only when the code dies.
  bool showingCode_ = false;
  // The link's completed-pairing counter when the current code was issued. A
  // higher value with no code alive means the code was spent by a pairing that
  // landed. The screen used to fall through to "Code expired" for that, because
  // a used code and a lapsed one are both just "not alive" (T-2119).
  uint32_t landedAtIssue_ = 0;
  // pairingsLanded() at the last draw, so a re-pairing that leaves the count
  // unchanged still repaints.
  uint32_t shownLanded_ = 0;
  bool shownInProgress_ = false;
  bool forgetArmed_ = false;
  // Whether a code was on the panel when the forget question took it off, so BACK
  // restores a code only where there was one.
  bool codeBeforeForget_ = false;
};

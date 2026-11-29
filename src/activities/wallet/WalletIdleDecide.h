#pragma once

#include <cstdint>

// Who runs the wallet's 120 s idle lock, and when it fires (T-2113 item 1).
// Lifted out of WalletCryptoDevice.cpp and main.cpp so the host can reach it
// (test/wallet/WalletIdleTest.cpp); the Session needs FreeRTOS and links on no
// host.
//
// **Two clocks would be two things that could kill the key under a transfer,
// so there is one clock and two callers, never both at once.**
//
// - **A wallet screen owns it while one exists.** The list, the viewer, the
//   code and the pairing screen each call `Session::expireIfIdle()` and, when it
//   fires, leave for Home. They have to be the ones that see it fire: a screen
//   that finds the key gone some other way keeps drawing a wallet it can no
//   longer read, because none of them checks `hasKey()` per frame.
// - **The main loop runs it otherwise.** Until T-2113 nothing did: the key
//   stayed in RAM for as long as the map, tile sync or any other screen was up,
//   and the map holds auto-sleep off (main.cpp, `lastFullClockTime`), so a
//   device left on a table with the map open held K for hours.
//
// What keeps the main loop off a transfer is not a check of its own: a sealed
// transfer -- the only kind that uses K -- runs only through WalletSyncLink,
// which WalletActivity owns, so it only exists while a wallet screen holds the
// clock. There, WalletSyncLink::service() touches the session while a transfer
// is in flight and its session is live (T-2098). The map and tile sync attach
// their receiver plain, and a wallet file is `ERR not paired` there, so they
// have nothing the key could die under.
namespace walletidle {

// millis() wraps after 49 days; the subtraction is unsigned, so a wrap makes the
// difference large and the key dies early. Erring towards locked is the right
// direction for this particular bug.
inline bool idleExpired(const uint32_t nowMs, const uint32_t lastTouchMs, const uint32_t timeoutMs) {
  return nowMs - lastTouchMs >= timeoutMs;
}

// The main loop's half. `screenClaims` is how many wallet screens exist
// (`Session::ScreenClaim`); any at all means they run the clock, and the main
// loop stays out so the one that sees it fire is the one that leaves.
inline bool mainLoopExpires(const bool hasKey, const uint32_t screenClaims, const uint32_t nowMs,
                            const uint32_t lastTouchMs, const uint32_t timeoutMs) {
  if (!hasKey || screenClaims != 0) return false;
  return idleExpired(nowMs, lastTouchMs, timeoutMs);
}

}  // namespace walletidle

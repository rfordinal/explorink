// The wallet's idle lock off the wallet screens (WalletIdleDecide.h, T-2113
// item 1). W68 in docs/wallet-test-scenarios.md is the board-side half.

#include <gtest/gtest.h>

#include "WalletIdleDecide.h"

namespace {
constexpr uint32_t kTimeout = 120u * 1000u;
}

TEST(WalletIdle, TheClockFiresAtTheTimeoutAndNotBefore) {
  EXPECT_FALSE(walletidle::idleExpired(1000 + kTimeout - 1, 1000, kTimeout));
  EXPECT_TRUE(walletidle::idleExpired(1000 + kTimeout, 1000, kTimeout));
}

TEST(WalletIdle, AMillisWrapErrsTowardsLocked) {
  // Touched just before the wrap, read just after: the unsigned difference is
  // small and correct. Touched "in the future" (a stale lastTouch after a
  // wrap) reads as a huge gap, and the key dies early -- the safe direction.
  EXPECT_FALSE(walletidle::idleExpired(10, 0xFFFFFFF0u, kTimeout));
  EXPECT_TRUE(walletidle::idleExpired(10, 20, kTimeout));
}

TEST(WalletIdle, TheMainLoopLocksAnIdleKeyWithNoWalletScreen) {
  // The T-2113 case: the map open, the key held, nothing touching it.
  EXPECT_TRUE(walletidle::mainLoopExpires(true, 0, 5000 + kTimeout, 5000, kTimeout));
}

TEST(WalletIdle, TheMainLoopStaysOutWhileAWalletScreenRunsTheClock) {
  // The screen that sees it fire must be the one that leaves; a key cleared
  // under it would leave it drawing a wallet it cannot read.
  EXPECT_FALSE(walletidle::mainLoopExpires(true, 1, 5000 + kTimeout, 5000, kTimeout));
  EXPECT_FALSE(walletidle::mainLoopExpires(true, 2, 5000 + 10 * kTimeout, 5000, kTimeout));
}

TEST(WalletIdle, TheMainLoopDoesNothingWithNoKeyOrBeforeTheTimeout) {
  EXPECT_FALSE(walletidle::mainLoopExpires(false, 0, 5000 + kTimeout, 5000, kTimeout));
  EXPECT_FALSE(walletidle::mainLoopExpires(true, 0, 5000 + kTimeout - 1, 5000, kTimeout));
}

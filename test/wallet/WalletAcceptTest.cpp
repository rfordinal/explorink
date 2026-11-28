// The rider's "receiving now" (WalletAcceptDecide.h, T-2097). Each case names
// the scenario (W55-W59, docs/wallet-test-scenarios.md section S) that a board proves.

#include <gtest/gtest.h>

#include "WalletAcceptDecide.h"

using walletaccept::FrameGate;

namespace {
FrameGate gate(const bool open, const bool covered, const bool accept, const bool admitted = false) {
  return walletaccept::gateFrame(open, covered, accept, admitted);
}
}  // namespace

TEST(WalletAccept, AnOpenWithNoAcceptIsRefusedWithItsOwnMessage) {
  // W55: the unlocked list, no accept, a paired phone tries to sync.
  EXPECT_EQ(gate(true, false, false), FrameGate::NotAccepted);
  EXPECT_STREQ(walletaccept::refusalLine(FrameGate::NotAccepted), "ERR not accepted");
}

TEST(WalletAccept, AnOpenWithTheAcceptOpenPasses) {
  // W56: the rider said yes.
  EXPECT_EQ(gate(true, false, true), FrameGate::Pass);
}

TEST(WalletAccept, ASecondOpenUnderOneAcceptIsRefused) {
  // One accept, one sync, even on a link that never drops (review, 2026-11-28).
  EXPECT_EQ(gate(true, false, true, true), FrameGate::NotAccepted);
  // Transfer frames of the admitted sync still pass.
  EXPECT_EQ(gate(false, false, true, true), FrameGate::Pass);
}

TEST(WalletAccept, PairingNeverNeedsTheAccept) {
  // PAIR and the sealed PAIRED after it: a different act. The channel itself
  // refuses a PAIR with no live code, so this opens nothing by itself.
  EXPECT_EQ(gate(false, false, false), FrameGate::Pass);
}

TEST(WalletAccept, ACoveredScreenIsBusyWhateverTheAccept) {
  // Busy outranks "not accepted": the rider cannot see the row under a document.
  for (int i = 0; i < 8; ++i) {
    EXPECT_EQ(gate(i & 1, true, i & 2, i & 4), FrameGate::Busy) << i;
  }
  EXPECT_STREQ(walletaccept::refusalLine(FrameGate::Busy), "ERR wallet busy");
}

TEST(WalletAccept, TheTwoRefusalsReadDifferently) {
  EXPECT_STRNE(walletaccept::refusalLine(FrameGate::Busy), walletaccept::refusalLine(FrameGate::NotAccepted));
  EXPECT_EQ(walletaccept::refusalLine(FrameGate::Pass), nullptr);
}

TEST(WalletAccept, TheAcceptClosesWhenTheSyncItAdmittedEnds) {
  // W57: one push, one yes.
  EXPECT_TRUE(walletaccept::closesOnDisconnect(true, true));
}

TEST(WalletAccept, ALinkThatSyncedNothingLeavesTheAcceptOpen) {
  // A scan, a pairing, a connect that never opened a session.
  EXPECT_FALSE(walletaccept::closesOnDisconnect(true, false));
  EXPECT_FALSE(walletaccept::closesOnDisconnect(false, false));
  EXPECT_FALSE(walletaccept::closesOnDisconnect(false, true));
}

TEST(WalletAccept, TheAcceptClosesWhenTheAdmittedSessionEndsOnALiveLink) {
  // A bad sealed frame ends the session and the link stays up.
  EXPECT_TRUE(walletaccept::closesOnSessionEnd(true, true, false));
  // Still running: stays open.
  EXPECT_FALSE(walletaccept::closesOnSessionEnd(true, true, true));
  // Nothing admitted yet (a refused OPEN, a pairing): stays open.
  EXPECT_FALSE(walletaccept::closesOnSessionEnd(true, false, false));
  EXPECT_FALSE(walletaccept::closesOnSessionEnd(false, true, false));
}

TEST(WalletAccept, NoPhoneOrNoLinkMeansNoAccept) {
  EXPECT_FALSE(walletaccept::canOpen(true, 0));
  EXPECT_FALSE(walletaccept::canOpen(false, 3));
  EXPECT_TRUE(walletaccept::canOpen(true, 1));
}

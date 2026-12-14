// The rider's "receiving now" (WalletAcceptDecide.h, T-2097). Each case names
// the scenario (W55-W59, docs/wallet-test-scenarios.md section S) that a board proves.

#include <gtest/gtest.h>

#include <cstring>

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

// --- The bound on an accept the sender keeps open (T-2097 part 2 and 3) -----

namespace {
using walletaccept::AcceptClock;
using walletaccept::Expiry;
using walletaccept::kCapGraceMs;
using walletaccept::kCapMs;
using walletaccept::kSenderQuietMs;

AcceptClock admitted(const uint32_t sinceRider, const uint32_t sinceFrame, const bool transfer = false,
                     const bool inFrame = false) {
  AcceptClock c;
  c.acceptOpen = true;
  c.admittedSync = true;
  c.transferActive = transfer;
  c.frameInProgress = inFrame;
  c.msSinceRiderInput = sinceRider;
  c.msSinceLastFrame = sinceFrame;
  return c;
}
}  // namespace

TEST(WalletAcceptBound, TheCapIsGenerousAgainstTheMeasuredSyncs) {
  // 912 KB took about 85 s on an S3, 849 KB about 2 minutes on a C3 at 7.3 KB/s
  // (sync-channel.md, "On the boards"). Ten such trees still fit under the cap.
  EXPECT_GE(kCapMs, 10u * 120u * 1000u);
  // Quiet is seconds, and longer than the last chunk's withheld CRC pass (~15 s).
  EXPECT_GT(kSenderQuietMs, 15u * 1000u);
  EXPECT_LT(kSenderQuietMs, 60u * 1000u);
}

TEST(WalletAcceptBound, NoNewTransferPastTheCap) {
  // W69: a BEGIN at the cap is refused, one just before it is not.
  EXPECT_TRUE(walletaccept::newTransferAllowed(0));
  EXPECT_TRUE(walletaccept::newTransferAllowed(kCapMs - 1));
  EXPECT_FALSE(walletaccept::newTransferAllowed(kCapMs));
  EXPECT_FALSE(walletaccept::newTransferAllowed(kCapMs + kCapGraceMs));
  EXPECT_LE(std::strlen(walletaccept::kCapRefusalLine), 20u);
}

TEST(WalletAcceptBound, ACapThatFramesExtendCannotBeWritten) {
  // The cap reads only time since the rider. A sender keeping frames coming
  // every second for the whole cap is closed all the same.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs, 0)), Expiry::Cap);
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs - 1, 0)), Expiry::Keep);
}

TEST(WalletAcceptBound, ATransferInFlightAtTheCapMayFinish) {
  // Prefer refusing a new transfer over killing one in flight.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs, 0, true)), Expiry::Keep);
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs, 0, false, true)), Expiry::Keep);
  // Once it has finished, the accept closes on the next check.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs + 5000, 100, false)), Expiry::Cap);
}

TEST(WalletAcceptBound, OneTransferTrickledForEverIsCutAtCapPlusGrace) {
  // A sender holding one transfer open with a frame every second.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs + kCapGraceMs - 1, 0, true)), Expiry::Keep);
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs + kCapGraceMs, 0, true)), Expiry::CapAndGrace);
  // Even mid-frame: the ceiling is absolute.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs + kCapGraceMs, 0, true, true)), Expiry::CapAndGrace);
}

TEST(WalletAcceptBound, TheCapRunsEvenBeforeAnySyncWasAdmitted) {
  AcceptClock c;
  c.acceptOpen = true;
  c.msSinceRiderInput = kCapMs;
  c.msSinceLastFrame = kCapMs;
  EXPECT_EQ(walletaccept::checkExpiry(c), Expiry::Cap);
}

TEST(WalletAcceptBound, AQuietSenderClosesTheAcceptInSeconds) {
  // W70: the phone walked off with the link up, or the app died.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(1000, kSenderQuietMs - 1)), Expiry::Keep);
  EXPECT_EQ(walletaccept::checkExpiry(admitted(1000, kSenderQuietMs)), Expiry::SenderQuiet);
  // Mid-transfer too: a stalled transfer is the phone gone, not a long sync.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(1000, kSenderQuietMs, true)), Expiry::SenderQuiet);
}

TEST(WalletAcceptBound, AFrameBeingHandledIsNeverQuiet) {
  // The last chunk's CRC pass holds the host task, and the sender waits for it.
  EXPECT_EQ(walletaccept::checkExpiry(admitted(1000, kSenderQuietMs * 3, true, true)), Expiry::Keep);
}

TEST(WalletAcceptBound, QuietNeedsAnAdmittedSync) {
  // An accept opened and waiting for the phone's OPEN is the idle lock's job.
  AcceptClock c;
  c.acceptOpen = true;
  c.msSinceRiderInput = 1000;
  c.msSinceLastFrame = kSenderQuietMs * 10;
  EXPECT_EQ(walletaccept::checkExpiry(c), Expiry::Keep);
}

TEST(WalletAcceptBound, AClosedAcceptHasNothingToExpire) {
  AcceptClock c = admitted(kCapMs * 4, kSenderQuietMs * 4, true);
  c.acceptOpen = false;
  EXPECT_EQ(walletaccept::checkExpiry(c), Expiry::Keep);
}

TEST(WalletAcceptBound, TheCapWinsTheLogWhenBothHold) {
  EXPECT_EQ(walletaccept::checkExpiry(admitted(kCapMs, kSenderQuietMs)), Expiry::Cap);
  EXPECT_EQ(walletaccept::expiryReason(Expiry::Keep), nullptr);
  EXPECT_STRNE(walletaccept::expiryReason(Expiry::Cap), walletaccept::expiryReason(Expiry::SenderQuiet));
}

TEST(WalletAcceptBound, AnAnchorLaterThanNowIsJustNow) {
  // The race the review found: the activity task reads millis() = T, then the
  // host task stores lastFrameEnd = T + 1. Plain subtraction wraps to ~4.29e9
  // and would close a live sync as "quiet" or "cap".
  const uint32_t now = 1000000u;
  EXPECT_EQ(walletaccept::elapsedMs(now, now + 1u), 0u);
  EXPECT_EQ(walletaccept::elapsedMs(now, now + 5000u), 0u);
  EXPECT_EQ(walletaccept::checkExpiry(
                admitted(walletaccept::elapsedMs(now, now + 1u), walletaccept::elapsedMs(now, now + 1u))),
            Expiry::Keep);
  EXPECT_EQ(walletaccept::elapsedMs(now, now), 0u);
  EXPECT_EQ(walletaccept::elapsedMs(now, now - 1234u), 1234u);
}

TEST(WalletAcceptBound, ElapsedSurvivesTheMillisWrap) {
  // Across the 49.7-day rollover the elapsed time is still the elapsed time.
  const uint32_t anchor = 0xFFFFFF00u;
  EXPECT_EQ(walletaccept::elapsedMs(anchor + 1000u, anchor), 1000u);
  EXPECT_EQ(walletaccept::checkExpiry(admitted(walletaccept::elapsedMs(anchor + kSenderQuietMs, anchor),
                                               walletaccept::elapsedMs(anchor + kSenderQuietMs, anchor))),
            Expiry::SenderQuiet);
  // And past the longest an accept can live, it still counts up.
  EXPECT_EQ(walletaccept::elapsedMs(anchor + kCapMs + kCapGraceMs, anchor), kCapMs + kCapGraceMs);
}

TEST(WalletAcceptBound, TheDeviceSaysWhyItClosed) {
  // The sender must tell "ask the rider again" from a broken session.
  EXPECT_STREQ(walletaccept::expiryLine(Expiry::Cap), walletaccept::kCapRefusalLine);
  EXPECT_STREQ(walletaccept::expiryLine(Expiry::CapAndGrace), walletaccept::kCapRefusalLine);
  EXPECT_STREQ(walletaccept::expiryLine(Expiry::SenderQuiet), "ERR sync idle");
  EXPECT_EQ(walletaccept::expiryLine(Expiry::Keep), nullptr);
  // Sealed status lines cap at 63 characters; these stay short like every refusal.
  EXPECT_LE(std::strlen(walletaccept::expiryLine(Expiry::SenderQuiet)), 20u);
}

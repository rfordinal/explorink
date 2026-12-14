#include <gtest/gtest.h>

#include <vector>

#include "util/HomeKeyRecogniser.h"

// Drives HomeKeyRecogniser the way MappedInputManager does: one step per poll,
// with the edges the SDK would report from the key level it sees at that poll
// (InputManager::pollGt911: press edge, short-release edge, and a hold fired
// once 700 ms after the press edge). A stall is a stretch with no polls.

namespace {

struct Press {
  uint32_t down;
  uint32_t up;
};

struct Stall {
  uint32_t from;
  uint32_t to;
};

struct Out {
  HomeKeyGesture gesture;
  uint32_t at;
};

constexpr uint32_t kSdkHoldMs = 700;  // InputManager.h HOME_KEY_LONG_PRESS_MS

std::vector<Out> run(const std::vector<Press>& presses, uint32_t endMs, bool doubleTapEnabled = true,
                     const std::vector<Stall>& stalls = {}, uint32_t pollMs = 20) {
  HomeKeyRecogniser rec;
  std::vector<Out> out;
  bool sdkDown = false;
  bool sdkHoldFired = false;
  uint32_t sdkDownAt = 0;
  for (uint32_t t = 100; t <= endMs; t += pollMs) {
    bool stalled = false;
    for (const auto& s : stalls) {
      if (t >= s.from && t < s.to) stalled = true;
    }
    if (stalled) continue;
    bool level = false;
    for (const auto& p : presses) {
      if (t >= p.down && t < p.up) level = true;
    }
    HomeKeyEdges e;
    if (level && !sdkDown) {
      e.pressed = true;
      sdkDown = true;
      sdkDownAt = t;
      sdkHoldFired = false;
    } else if (level && sdkDown && !sdkHoldFired && t - sdkDownAt >= kSdkHoldMs) {
      e.held = true;
      sdkHoldFired = true;
    } else if (!level && sdkDown) {
      if (!sdkHoldFired) e.tapped = true;
      sdkDown = false;
    }
    const auto step = rec.step(t, e, doubleTapEnabled);
    if (step.gesture != HomeKeyGesture::None) out.push_back({step.gesture, t});
  }
  return out;
}

std::vector<HomeKeyGesture> kinds(const std::vector<Out>& out) {
  std::vector<HomeKeyGesture> k;
  for (const auto& o : out) k.push_back(o.gesture);
  return k;
}

using G = HomeKeyGesture;

}  // namespace

TEST(HomeKeyRecogniser, SingleTapIsConfirmAfterTheWindow) {
  const auto out = run({{200, 280}}, 2000);
  ASSERT_EQ(kinds(out), (std::vector<G>{G::Tap}));
  // Resolved once the window from the release has run out, not before.
  EXPECT_GE(out[0].at, 280u + HomeKeyRecogniser::kDoubleTapWindowMs);
  EXPECT_LT(out[0].at, 280u + HomeKeyRecogniser::kDoubleTapWindowMs + 40);
}

TEST(HomeKeyRecogniser, DoubleTapResolvesOnTheSecondPress) {
  const auto out = run({{200, 280}, {480, 560}}, 2000);
  ASSERT_EQ(kinds(out), (std::vector<G>{G::DoubleTap}));
  // On the down edge of the second press, not its release.
  EXPECT_GE(out[0].at, 480u);
  EXPECT_LT(out[0].at, 560u);
}

TEST(HomeKeyRecogniser, HoldIsLongPress) { EXPECT_EQ(kinds(run({{200, 1500}}, 3000)), (std::vector<G>{G::LongPress})); }

TEST(HomeKeyRecogniser, DoubleTapWithTheSecondPressHeldStaysADoubleTap) {
  // The press that completed the double tap is spent: holding it on must not
  // also light the frontlight, and its release must not become a tap.
  EXPECT_EQ(kinds(run({{200, 280}, {480, 1800}}, 3000)), (std::vector<G>{G::DoubleTap}));
}

TEST(HomeKeyRecogniser, TapThenSeparateHoldIsConfirmThenLongPress) {
  // The hold starts after the window: two gestures, in order.
  EXPECT_EQ(kinds(run({{200, 280}, {1000, 2200}}, 3500)), (std::vector<G>{G::Tap, G::LongPress}));
}

TEST(HomeKeyRecogniser, TwoTaps600msApartAreTwoConfirms) {
  // Release to press 600 ms: outside the window. The refractory window that
  // used to swallow the second of these is gone (input-gestures.md, the three
  // bands); both are delivered.
  EXPECT_EQ(kinds(run({{200, 280}, {880, 960}}, 3000)), (std::vector<G>{G::Tap, G::Tap}));
}

TEST(HomeKeyRecogniser, SlowSecondPressInsideTheWindowWithLateReleaseIsDoubleTap) {
  // Second press lands 450 ms after the first release and is held 400 ms: the
  // release is long after the window. CrossPoint's second-contact case.
  EXPECT_EQ(kinds(run({{200, 280}, {730, 1130}}, 3000)), (std::vector<G>{G::DoubleTap}));
}

TEST(HomeKeyRecogniser, ThreeTapsAreDoubleThenConfirm) {
  EXPECT_EQ(kinds(run({{200, 280}, {400, 480}, {600, 680}}, 3000)), (std::vector<G>{G::DoubleTap, G::Tap}));
}

TEST(HomeKeyRecogniser, FourQuickTapsAreTwoDoubleTaps) {
  // Two lock toggles: a rider who double-taps twice means it.
  EXPECT_EQ(kinds(run({{200, 280}, {400, 480}, {600, 680}, {800, 880}}, 3000)),
            (std::vector<G>{G::DoubleTap, G::DoubleTap}));
}

TEST(HomeKeyRecogniser, SecondPressReadLateButPossiblyInTimeIsDoubleTap) {
  // Release read at 280; the loop then stalls until 900. The press made at 700
  // is first seen at 900, past the window, but the previous poll was inside it,
  // so the press may have been in time and the double tap wins (kLateCreditMs).
  const auto out = run({{200, 280}, {700, 1000}}, 3000, true, {{300, 900}});
  EXPECT_EQ(kinds(out), (std::vector<G>{G::DoubleTap}));
}

TEST(HomeKeyRecogniser, LateCreditIsBounded) {
  // Same shape with a 3 s stall (T-2032 size): the press is first seen 2.5 s
  // after the release. Not a double tap: the first tap resolves (stale, so
  // dropped) and the press starts a gesture of its own -- a tap, since the SDK
  // saw it down for only the 200 ms after the stall.
  const auto out = run({{200, 280}, {700, 3000}}, 5000, true, {{300, 2800}});
  ASSERT_EQ(kinds(out), (std::vector<G>{G::Tap}));
  EXPECT_GE(out[0].at, 3000u + HomeKeyRecogniser::kDoubleTapWindowMs);
}

TEST(HomeKeyRecogniser, StaleConfirmIsDropped) {
  // The window expires inside a 2 s stall: the tap is 2 s old when seen, and a
  // Confirm that old acts on a screen the rider was not looking at.
  EXPECT_TRUE(run({{200, 280}}, 4000, true, {{300, 2300}}).empty());
}

TEST(HomeKeyRecogniser, ConfirmLateButYoungEnoughStillFires) {
  // Stall pushes the resolution 300 ms past the window: still delivered.
  EXPECT_EQ(kinds(run({{200, 280}}, 3000, true, {{700, 1080}})), (std::vector<G>{G::Tap}));
}

TEST(HomeKeyRecogniser, HoldWithNoPressEdgeSinceATapIsIgnored) {
  // Not a sequence the SDK produces (a tap edge clears its down state, and its
  // hold needs it): this is the guard for a skipped pump. The missed-release
  // phantom hold is a press edge and then silence, the same edges as a real
  // hold, and no recogniser over edges can tell them apart.
  HomeKeyRecogniser rec;
  HomeKeyEdges press;
  press.pressed = true;
  HomeKeyEdges tap;
  tap.tapped = true;
  HomeKeyEdges hold;
  hold.held = true;
  EXPECT_EQ(rec.step(100, press, true).gesture, G::None);
  EXPECT_EQ(rec.step(180, tap, true).gesture, G::None);
  EXPECT_EQ(rec.step(900, {}, true).gesture, G::Tap);
  const auto s = rec.step(1200, hold, true);
  EXPECT_EQ(s.gesture, G::None);
  ASSERT_NE(s.events[0], nullptr);
  EXPECT_STREQ(s.events[0], "hold_ignored");
}

TEST(HomeKeyRecogniser, WithoutDoubleTapATapFiresOnRelease) {
  const auto out = run({{200, 280}, {400, 480}}, 2000, false);
  ASSERT_EQ(kinds(out), (std::vector<G>{G::Tap, G::Tap}));
  EXPECT_LT(out[0].at, 320u);
}

TEST(HomeKeyRecogniser, WithoutDoubleTapAHoldPassesThrough) {
  EXPECT_EQ(kinds(run({{200, 1500}}, 3000, false)), (std::vector<G>{G::LongPress}));
}

TEST(HomeKeyRecogniser, MeasuredThumbPairsAllToggle) {
  // Release-to-release gaps of the 2026-12-14 thumb runs, extremes and middle,
  // with an 80 ms press: every one must be a double tap, at both poll rates
  // seen on hardware (X4 Pro about 15 ms, T5 S3 Pro about 60 ms).
  for (const uint32_t gap : {144u, 180u, 250u, 352u, 412u}) {
    for (const uint32_t poll : {15u, 60u}) {
      const uint32_t up1 = 280;
      const uint32_t up2 = up1 + gap;
      const auto out = run({{200, up1}, {up2 - 80, up2}}, 3000, true, {}, poll);
      EXPECT_EQ(kinds(out), (std::vector<G>{G::DoubleTap})) << "gap " << gap << " poll " << poll;
    }
  }
}

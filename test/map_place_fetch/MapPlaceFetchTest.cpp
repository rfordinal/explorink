#include <gtest/gtest.h>

#include "MapPlaceFetch.h"

namespace {

using Step = MapPlaceFetch::Step;

struct Rig {
  MapPlaceFetch fetch;
  MapPlaceFetch::Now now;

  explicit Rig(uint32_t start = 1000) {
    now.ms = start;
    now.missing = true;
    now.bytes = 500;
    now.files = 3;
    fetch.begin(now.ms, now.bytes);
  }
  Step after(uint32_t ms) {
    now.ms += ms;
    return fetch.step(now);
  }
};

}  // namespace

TEST(MapPlaceFetch, IsOffUntilAJump) {
  MapPlaceFetch fetch;
  EXPECT_FALSE(fetch.active());
  EXPECT_EQ(fetch.step({}), Step::Wait);
  fetch.refused(5);
  EXPECT_FALSE(fetch.active());
}

TEST(MapPlaceFetch, EndsWhenThePhoneStaysSilent) {
  Rig rig;
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  EXPECT_TRUE(rig.fetch.active());
  EXPECT_EQ(rig.after(1), Step::Over);
  EXPECT_FALSE(rig.fetch.active());
  EXPECT_EQ(rig.after(1), Step::Wait) << "Over is said once";
}

// The device repeats an unanswered ask every minute. Only its own voice, so the
// bound has to run through it.
TEST(MapPlaceFetch, AnUnansweredAskDoesNotKeepItAlive) {
  Rig rig;
  uint32_t passed = 0;
  Step step = Step::Wait;
  while (step == Step::Wait && passed < 2 * MapPlaceFetch::kQuietMs) {
    rig.now.busy = passed % 60000 < 45000;  // kAutoSyncIntervalMs, kAutoSyncQuietMs
    step = rig.after(1000);
    passed += 1000;
  }
  EXPECT_EQ(step, Step::Over);
  EXPECT_LE(passed, MapPlaceFetch::kQuietMs + 60000);
}

TEST(MapPlaceFetch, BytesAndRefusalsAreSignsOfLife) {
  Rig rig;
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  rig.now.bytes += 248;
  EXPECT_EQ(rig.after(0), Step::Wait);
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  rig.fetch.refused(rig.now.ms);
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  EXPECT_EQ(rig.after(1), Step::Over);
}

TEST(MapPlaceFetch, NeverEndsUnderARunningTransfer) {
  Rig rig;
  rig.now.busy = true;
  EXPECT_EQ(rig.after(3 * MapPlaceFetch::kQuietMs), Step::Wait);
  EXPECT_TRUE(rig.fetch.active());
}

TEST(MapPlaceFetch, AsksForPointsOnceTheMapIsHere) {
  Rig rig;
  EXPECT_EQ(rig.after(1000), Step::Wait);
  rig.now.missing = false;
  rig.now.busy = true;
  EXPECT_EQ(rig.after(1000), Step::Wait) << "the last tile is still being written";
  rig.now.busy = false;
  EXPECT_EQ(rig.after(1000), Step::AskPoints);
  EXPECT_EQ(rig.after(1000), Step::AskPoints) << "nobody to ask yet, so again";

  // Three shards: one lands, one is refused, one lands. The tile files that landed
  // before the ask are not among them.
  rig.fetch.pointsAsked(rig.now.ms, 3, rig.now.files);
  EXPECT_EQ(rig.after(10), Step::Wait);
  ++rig.now.files;
  EXPECT_EQ(rig.after(10), Step::Wait);
  rig.fetch.refused(rig.now.ms);
  EXPECT_EQ(rig.after(10), Step::Wait);
  ++rig.now.files;
  EXPECT_EQ(rig.after(10), Step::Over);
  EXPECT_TRUE(rig.fetch.pointsLanded());
}

TEST(MapPlaceFetch, PointsGetAShorterSilence) {
  Rig rig;
  rig.now.missing = false;
  ASSERT_EQ(rig.after(1), Step::AskPoints);
  rig.fetch.pointsAsked(rig.now.ms, 2, rig.now.files);
  EXPECT_EQ(rig.after(MapPlaceFetch::kPointsQuietMs - 1), Step::Wait);
  EXPECT_EQ(rig.after(1), Step::Over);
  EXPECT_FALSE(rig.fetch.pointsLanded()) << "nothing new to draw";
}

TEST(MapPlaceFetch, ASecondJumpStartsOver) {
  Rig rig;
  rig.now.missing = false;
  ASSERT_EQ(rig.after(1), Step::AskPoints);
  rig.fetch.pointsAsked(rig.now.ms, 1, rig.now.files);
  ++rig.now.files;
  ASSERT_EQ(rig.after(1), Step::Over);
  rig.now.missing = true;
  rig.fetch.begin(rig.now.ms, rig.now.bytes);
  EXPECT_FALSE(rig.fetch.pointsLanded());
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  EXPECT_EQ(rig.after(1), Step::Over);
}

TEST(MapPlaceFetch, TheClockMayWrap) {
  Rig rig(0xFFFFFF00u);
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  EXPECT_EQ(rig.after(1), Step::Over);
}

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
    now.absentShards = 4;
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

TEST(MapPlaceFetch, SilenceDoesNotEndItUnderARunningTransfer) {
  Rig rig;
  rig.now.busy = true;
  EXPECT_EQ(rig.after(3 * MapPlaceFetch::kQuietMs), Step::Wait);
  EXPECT_TRUE(rig.fetch.active());
}

// A tile that lands and never opens is sent again every minute: bytes for ever.
TEST(MapPlaceFetch, EndsAfterAllWhateverThePhoneSends) {
  Rig rig;
  rig.now.busy = true;
  uint32_t passed = 0;
  while (rig.fetch.active() && passed < 2 * MapPlaceFetch::kTotalMs) {
    rig.now.bytes += 5000;
    rig.after(1000);
    passed += 1000;
  }
  EXPECT_EQ(passed, MapPlaceFetch::kTotalMs);
}

TEST(MapPlaceFetch, AsksForPointsOnceTheMapIsHere) {
  Rig rig;
  EXPECT_FALSE(rig.fetch.judged());
  EXPECT_EQ(rig.after(1000), Step::Wait);
  EXPECT_TRUE(rig.fetch.judged());
  rig.now.missing = false;
  rig.now.busy = true;
  EXPECT_EQ(rig.after(1000), Step::Wait) << "the last tile is still being written";
  rig.now.busy = false;
  EXPECT_EQ(rig.after(1000), Step::AskPoints);
  EXPECT_EQ(rig.after(1000), Step::AskPoints) << "nobody to ask yet, so again";

  // Four shards: one is refused, three land, two of them between two looks.
  rig.fetch.pointsAsked(rig.now.ms, 4);
  EXPECT_EQ(rig.after(10), Step::Wait);
  rig.now.absentShards = 3;
  EXPECT_EQ(rig.after(10), Step::Wait);
  rig.fetch.shardRefused(rig.now.ms);
  EXPECT_EQ(rig.after(10), Step::Wait);
  rig.now.absentShards = 1;
  EXPECT_EQ(rig.after(10), Step::Over);
  EXPECT_TRUE(rig.fetch.pointsLanded());
}

// The phone may be sending tiles for the old screen when the points are asked for.
TEST(MapPlaceFetch, TilesDoNotPassForPoints) {
  Rig rig;
  rig.now.missing = false;
  ASSERT_EQ(rig.after(1), Step::AskPoints);
  rig.fetch.pointsAsked(rig.now.ms, 2);
  for (int tile = 0; tile < 5; ++tile) {
    rig.now.bytes += 40000;
    EXPECT_EQ(rig.after(5000), Step::Wait);
    rig.fetch.refused(rig.now.ms);
    EXPECT_EQ(rig.after(5000), Step::Wait);
  }
  EXPECT_FALSE(rig.fetch.pointsLanded());
}

TEST(MapPlaceFetch, NothingAbsentIsOverAtOnce) {
  Rig rig;
  rig.now.missing = false;
  rig.now.absentShards = 0;
  EXPECT_EQ(rig.after(1), Step::Over);
  EXPECT_FALSE(rig.fetch.pointsLanded());
}

TEST(MapPlaceFetch, PointsGetAShorterSilence) {
  Rig rig;
  rig.now.missing = false;
  ASSERT_EQ(rig.after(1), Step::AskPoints);
  rig.fetch.pointsAsked(rig.now.ms, 4);
  EXPECT_EQ(rig.after(MapPlaceFetch::kPointsQuietMs - 1), Step::Wait);
  EXPECT_EQ(rig.after(1), Step::Over);
  EXPECT_FALSE(rig.fetch.pointsLanded()) << "nothing new to draw";
}

TEST(MapPlaceFetch, ASecondJumpStartsOver) {
  Rig rig;
  rig.now.missing = false;
  ASSERT_EQ(rig.after(1), Step::AskPoints);
  rig.fetch.pointsAsked(rig.now.ms, 4);
  rig.fetch.shardRefused(rig.now.ms);
  rig.now.absentShards = 3;
  EXPECT_EQ(rig.after(1), Step::Wait);
  rig.now.missing = true;
  rig.fetch.begin(rig.now.ms, rig.now.bytes);
  EXPECT_FALSE(rig.fetch.pointsLanded());
  EXPECT_FALSE(rig.fetch.judged());
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  rig.now.missing = false;
  ASSERT_EQ(rig.after(0), Step::AskPoints);
  rig.fetch.pointsAsked(rig.now.ms, 1);
  rig.now.absentShards = 1;
  EXPECT_EQ(rig.after(1), Step::Wait) << "the refusal was the first place's";
}

TEST(MapPlaceFetch, TheClockMayWrap) {
  Rig rig(0xFFFFFF00u);
  EXPECT_EQ(rig.after(MapPlaceFetch::kQuietMs - 1), Step::Wait);
  EXPECT_EQ(rig.after(1), Step::Over);
}

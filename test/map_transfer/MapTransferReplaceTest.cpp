// Putting a finished .part in place of the file it replaces (MapTransferReplace.h,
// T-2113 item 2). The card is a map of path -> contents; a rename can be told to
// fail, which a board cannot be asked to do. W69 in
// docs/wallet-test-scenarios.md is the board-side half: the swap's normal path.

#include <gtest/gtest.h>

#include <map>
#include <string>
#include <vector>

#include "MapTransferReplace.h"

using transferreplace::Outcome;

namespace {

// SdFat's rename semantics that matter here: it fails onto an existing name,
// and it fails from a missing one.
struct FakeCard {
  std::map<std::string, std::string> files;
  // The Nth rename call (1-based) fails; 0 means none. A list, so a test can
  // fail two renames in a row.
  std::vector<int> failRenameCalls;
  int failRemoveCall = 0;
  int renames = 0;
  int removes = 0;

  bool exists(const char* p) { return files.count(p) != 0; }
  bool remove(const char* p) {
    ++removes;
    if (removes == failRemoveCall) return false;
    return files.erase(p) != 0;
  }
  bool rename(const char* from, const char* to) {
    ++renames;
    for (const int n : failRenameCalls)
      if (n == renames) return false;
    if (files.count(from) == 0 || files.count(to) != 0) return false;
    files[to] = files[from];
    files.erase(from);
    return true;
  }
};

constexpr const char* kPart = "/explorink/wallet/ab/x.dat.part";
constexpr const char* kFinal = "/explorink/wallet/ab/x.dat";
constexpr const char* kAside = "/explorink/wallet/ab/x.dat.old";

Outcome run(FakeCard& card) { return transferreplace::replaceWithPart(card, kPart, kFinal, kAside); }

}  // namespace

TEST(MapTransferReplace, AFirstPushLandsWithNothingToMoveAside) {
  FakeCard card;
  card.files[kPart] = "new";
  EXPECT_EQ(run(card), Outcome::Replaced);
  EXPECT_EQ(card.files.at(kFinal), "new");
  EXPECT_EQ(card.files.size(), 1u);
}

TEST(MapTransferReplace, AReplaceLeavesOnlyTheNewFile) {
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  EXPECT_EQ(run(card), Outcome::Replaced);
  EXPECT_EQ(card.files.at(kFinal), "new");
  EXPECT_EQ(card.files.size(), 1u);
}

TEST(MapTransferReplace, AFailedRenameIntoPlaceKeepsThePreviousFile) {
  // The bug T-2113 item 2 is about: before, the old file was already deleted
  // by the time this rename failed.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.failRenameCalls = {2};  // 1: final -> aside, 2: part -> final
  const Outcome o = run(card);
  EXPECT_EQ(o, Outcome::RenameFailedRestored);
  EXPECT_FALSE(transferreplace::landed(o));
  EXPECT_STREQ(transferreplace::failureReason(o), "rename failed");
  EXPECT_EQ(card.files.at(kFinal), "old");
  EXPECT_EQ(card.files.count(kAside), 0u);
  // The .part is the receiver's to remove (abandon()), not this function's.
  EXPECT_EQ(card.files.at(kPart), "new");
}

TEST(MapTransferReplace, TheFakeCardRefusesARenameOntoAnExistingName) {
  // Not a test of replaceWithPart: a check that the fake card behaves like
  // SdFat where the swap depends on it. If it let a rename overwrite, every
  // test here could pass against a swap that never moved anything aside.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  EXPECT_FALSE(card.rename(kPart, kFinal));
  EXPECT_EQ(card.files.at(kFinal), "old");
  EXPECT_FALSE(card.rename("/missing", kAside));
}

TEST(MapTransferReplace, TheFakeCardShowsWhatDeleteFirstLost) {
  // The pre-T-2113 sequence against the fake, for the reader: what the case
  // above would have left. Exercises the fake only, by design.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.failRenameCalls = {1};
  ASSERT_TRUE(card.remove(kFinal));
  EXPECT_FALSE(card.rename(kPart, kFinal));
  EXPECT_EQ(card.files.count(kFinal), 0u);
}

TEST(MapTransferReplace, AFailedMoveAsideChangesNothing) {
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.failRenameCalls = {1};
  const Outcome o = run(card);
  EXPECT_EQ(o, Outcome::AsideFailed);
  EXPECT_STREQ(transferreplace::failureReason(o), "replace failed");
  EXPECT_EQ(card.files.at(kFinal), "old");
  EXPECT_EQ(card.files.count(kAside), 0u);
}

TEST(MapTransferReplace, TwoFailedRenamesStrandTheOldFileButDoNotDeleteIt) {
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.failRenameCalls = {2, 3};  // into place fails, and so does the restore
  const Outcome o = run(card);
  EXPECT_EQ(o, Outcome::RenameFailedStranded);
  EXPECT_STREQ(transferreplace::failureReason(o), "rename failed");
  EXPECT_EQ(card.files.count(kFinal), 0u);
  EXPECT_EQ(card.files.at(kAside), "old");
}

TEST(MapTransferReplace, AFailedRenameOnAFirstPushHasNothingToRestore) {
  FakeCard card;
  card.files[kPart] = "new";
  card.failRenameCalls = {1};
  EXPECT_EQ(run(card), Outcome::RenameFailedRestored);
  EXPECT_EQ(card.files.count(kFinal), 0u);
  EXPECT_EQ(card.files.count(kAside), 0u);
}

TEST(MapTransferReplace, AnAsideFromACutIsReplacedLikeALiveFile) {
  // A power cut between the two renames: the old file under the aside name,
  // nothing under the real one. Step 0 puts it back, then the swap runs.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kAside] = "older";
  EXPECT_EQ(run(card), Outcome::Replaced);
  EXPECT_EQ(card.files.at(kFinal), "new");
  EXPECT_EQ(card.files.size(), 1u);
}

TEST(MapTransferReplace, AnAsideFromACutSurvivesAFailedPushAfterIt) {
  // The review case, 2026-11-29: an earlier step 0 deleted this aside, and a
  // rename failing after it left nothing for the path. Renames: 1 puts the
  // aside back, 2 moves it aside again, 3 (into place) fails, 4 restores.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kAside] = "older";
  card.failRenameCalls = {3};
  EXPECT_EQ(run(card), Outcome::RenameFailedRestored);
  EXPECT_EQ(card.files.at(kFinal), "older");
  EXPECT_EQ(card.files.count(kAside), 0u);
}

TEST(MapTransferReplace, AnAsideFromACutPutBackThenNotMovedAsideStaysLive) {
  // Rename 1 (step 0) puts the aside back; rename 2 (step 1) fails. The old
  // file must be live under its own name, not stranded.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kAside] = "older";
  card.failRenameCalls = {2};
  EXPECT_EQ(run(card), Outcome::AsideFailed);
  EXPECT_EQ(card.files.at(kFinal), "older");
  EXPECT_EQ(card.files.count(kAside), 0u);
}

TEST(MapTransferReplace, AnAsideFromACutThatWillNotGoBackIsLeftAlone) {
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kAside] = "older";
  card.failRenameCalls = {1};
  EXPECT_EQ(run(card), Outcome::AsideFailed);
  EXPECT_EQ(card.files.at(kAside), "older");
  EXPECT_EQ(card.files.count(kFinal), 0u);
  EXPECT_EQ(card.removes, 0);
}

TEST(MapTransferReplace, AStaleAsideNextToALiveFileIsClearedToo) {
  // A step-3 delete that failed last time. Without step 0 the move aside
  // would fail onto the existing name and every later push of this path too.
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.files[kAside] = "older";
  EXPECT_EQ(run(card), Outcome::Replaced);
  EXPECT_EQ(card.files.at(kFinal), "new");
  EXPECT_EQ(card.files.size(), 1u);
}

TEST(MapTransferReplace, AStaleAsideThatWillNotGoStopsBeforeTouchingAnything) {
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.files[kAside] = "older";
  card.failRemoveCall = 1;
  EXPECT_EQ(run(card), Outcome::AsideFailed);
  EXPECT_EQ(card.files.at(kFinal), "old");
  EXPECT_EQ(card.renames, 0);
}

TEST(MapTransferReplace, AnAsideThatWillNotDeleteStillLands) {
  FakeCard card;
  card.files[kPart] = "new";
  card.files[kFinal] = "old";
  card.failRemoveCall = 1;  // step 0 does not remove (no stale aside), so this is step 3
  const Outcome o = run(card);
  EXPECT_EQ(o, Outcome::ReplacedAsideLeft);
  EXPECT_TRUE(transferreplace::landed(o));
  EXPECT_EQ(transferreplace::failureReason(o), nullptr);
  EXPECT_EQ(card.files.at(kFinal), "new");
  EXPECT_EQ(card.files.at(kAside), "old");
}

TEST(MapTransferReplace, TheAsideSuffixFitsWhereThePartSuffixDoes) {
  // MapTransferReceiver sizes its path buffers for ".part" and builds the aside
  // in a buffer of the same size.
  EXPECT_LT(std::string(transferreplace::kAsideSuffix).size(), std::string(".part").size());
}

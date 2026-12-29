#include <gtest/gtest.h>
#include <unistd.h>

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

#include "MapCardWalk.h"

namespace fs = std::filesystem;

namespace {

using Step = MapCardWalk::Step;

// Cell 70/43 holds the z11 columns 1120..1135 and rows 688..703.
class MapCardWalkTest : public testing::Test {
 protected:
  void SetUp() override {
    // One folder a process, because ctest runs the tests side by side. A short name:
    // the walk has 64 bytes for a path, twice what "/explorink" needs.
    root_ = fs::path(testing::TempDir()) / ("walk" + std::to_string(getpid()));
    fs::remove_all(root_);
    fs::create_directories(root_);
  }
  void TearDown() override {
    EXPECT_EQ(HalFile::openCount, 0) << "a handle was left open";
    fs::remove_all(root_);
  }
  void put(const std::string& path) {
    fs::create_directories((root_ / path).parent_path());
    std::ofstream(root_ / path) << path;
  }
  // The files the walk stops at, relative to the card root.
  std::vector<std::string> walk(bool points, bool listed) {
    std::vector<std::string> out;
    const std::string root = root_.string();
    MapCardWalk walk;
    walk.begin(root.c_str(), points);
    for (Step step = walk.next(); step != Step::Done; step = walk.next()) {
      if (step == Step::Skipped) continue;
      out.push_back(std::string(walk.path()).substr(root.size() + 1));
      if (step == Step::List && listed) walk.cellIsListed(70, 43);
    }
    walk.end();
    return out;
  }
  fs::path root_;
};

}  // namespace

TEST_F(MapCardWalkTest, ListsFirstThenTilesThenShards) {
  put("points/10/560/355.tip");
  put("base/11/1120/688.tib");
  put("base/12/2244/1420.tib");
  put("base/13/4488/2840.tib");  // under the z12 tile above
  put("base/13/4490/2840.tib");  // not under any
  put("names/7/70/43.tin");
  put("names/7/70/43.tin.part");
  put("names/7/70/readme.txt");
  put("base/12/2244/.1421.tib");
  const std::vector<std::string> want = {"names/7/70/43.tin", "base/11/1120/688.tib", "base/12/2244/1420.tib",
                                         "base/13/4490/2840.tib", "points/10/560/355.tip"};
  EXPECT_EQ(walk(/*points=*/true, /*listed=*/false), want);
  EXPECT_EQ(walk(/*points=*/false, /*listed=*/false), std::vector<std::string>(want.begin(), want.end() - 1));
}

// Only the tiles inside the listed cell: one step past any edge is another cell,
// and skipping it would lose its towns.
TEST_F(MapCardWalkTest, AListedCellSparesItsOwnTilesOnly) {
  put("names/7/70/43.tin");
  for (const char* tile : {"1120/688", "1135/703", "1119/688", "1136/703", "1120/687", "1135/704"}) {
    put(std::string("base/11/") + tile + ".tib");
  }
  put("base/12/2240/1376.tib");
  const std::vector<std::string> want = {"names/7/70/43.tin",    "base/11/1119/688.tib", "base/11/1120/687.tib",
                                         "base/11/1135/704.tib", "base/11/1136/703.tib", "base/12/2240/1376.tib"};
  EXPECT_EQ(walk(/*points=*/true, /*listed=*/true), want);
}

TEST_F(MapCardWalkTest, AnEmptyCardIsNotAnError) {
  EXPECT_TRUE(walk(true, true).empty());
  put("base/11/1120/688.tib");
  EXPECT_EQ(walk(true, true), std::vector<std::string>{"base/11/1120/688.tib"});
}

TEST_F(MapCardWalkTest, TheFileIsReadThroughTheWalksOwnHandle) {
  put("names/7/70/43.tin");
  put("names/7/70/44.tin");
  const std::string root = root_.string();
  MapCardWalk walk;
  WalkFileSource source(walk);
  walk.begin(root.c_str(), true);
  while (walk.next() != Step::List) {
  }
  // Replaced after the walk opened it: a second lookup by path would read this.
  fs::remove(root_ / "names/7/70/43.tin");
  std::ofstream(root_ / "names/7/70/43.tin") << "somebody else";
  ASSERT_TRUE(source.open(walk.path()));
  char text[32] = {};
  EXPECT_GT(source.read(text, sizeof(text) - 1), 0);
  EXPECT_STREQ(text, "names/7/70/43.tin");
  source.close();
  // Dropped between two files, with one still untaken.
  while (walk.next() != Step::List) {
  }
  walk.end();
  EXPECT_EQ(walk.next(), Step::Done);
}

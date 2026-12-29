#include <gtest/gtest.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <random>
#include <string>
#include <tuple>
#include <vector>

#include "MapCrc32.h"
#include "MapNameFold.h"
#include "MapNameListReader.h"
#include "MapNamePoolScan.h"
#include "MapPlaceSearch.h"
#include "MapProjection.h"
#include "PinGeo.h"
#include "StdioFileSource.h"

namespace {

using Match = MapNameFold::Match;
using Source = MapPlaceSearch::Source;

std::string fixture(const char* name) { return std::string(PLACE_FIXTURES_DIR) + "/" + name; }

std::string folded(const char* in) {
  char out[128];
  MapNameFold::fold(in, out, sizeof(out));
  return out;
}

// Zilina, the anchor every distance below is measured from.
constexpr int32_t kLatE7 = 492231000;
constexpr int32_t kLonE7 = 187394000;

struct Rig {
  StdioFileSource file;
  MapPlaceSearch search{file};

  bool begin(const char* query, bool origin = true) {
    MapPlaceSearch::Config config;
    config.query = query;
    config.hasOrigin = origin;
    config.originLatE7 = kLatE7;
    config.originLonE7 = kLonE7;
    return search.begin(config);
  }
  std::vector<std::string> found() const {
    std::vector<std::string> out;
    for (size_t i = 0; i < search.hitCount(); ++i) out.emplace_back(search.hit(i).name);
    return out;
  }
};

}  // namespace

TEST(MapNameFold, DropsDiacriticsCaseAndPunctuation) {
  EXPECT_EQ(folded("Žilina"), "zilina");
  EXPECT_EQ(folded("Súľov-Hradná"), "sulov hradna");
  EXPECT_EQ(folded("  Sv.  Peter / Dolina "), "sv peter dolina");
  EXPECT_EQ(folded("Łódź"), "lodz");
  EXPECT_EQ(folded("Gießen"), "giessen");
  EXPECT_EQ(folded("Ærøskøbing"), "aeroskobing");
  EXPECT_EQ(folded("Győr"), "gyor");
  EXPECT_EQ(folded("Řež ďaleko Ťahanovce"), "rez daleko tahanovce");
  EXPECT_EQ(folded("Timișoara, Constanța"), "timisoara constanta");
  EXPECT_EQ(folded("İstanbul ışık"), "istanbul isik");
  EXPECT_EQ(folded("Huế Đà Nẵng"), "hue da nang");
  EXPECT_EQ(folded("L’Aquila"), "l aquila");
  // Decomposed: Z followed by U+030C.
  EXPECT_EQ(folded("Z\xCC\x8Cilina"), "zilina");
  EXPECT_EQ(folded("КИЇВ Ёлка"), "київ ёлка");
}

// Every letter of the two Latin blocks, against what Unicode says the base
// letter is. A table shifted by one entry passes a handful of examples.
TEST(MapNameFold, ExtendedATableIsAligned) {
  const struct {
    uint32_t cp;
    char base;
  } kEdges[] = {{0x100, 'a'}, {0x105, 'a'}, {0x106, 'c'}, {0x10D, 'c'}, {0x10E, 'd'}, {0x111, 'd'}, {0x112, 'e'},
                {0x11B, 'e'}, {0x11C, 'g'}, {0x123, 'g'}, {0x124, 'h'}, {0x127, 'h'}, {0x128, 'i'}, {0x131, 'i'},
                {0x134, 'j'}, {0x135, 'j'}, {0x136, 'k'}, {0x138, 'k'}, {0x139, 'l'}, {0x142, 'l'}, {0x143, 'n'},
                {0x14B, 'n'}, {0x14C, 'o'}, {0x151, 'o'}, {0x154, 'r'}, {0x159, 'r'}, {0x15A, 's'}, {0x161, 's'},
                {0x162, 't'}, {0x167, 't'}, {0x168, 'u'}, {0x173, 'u'}, {0x174, 'w'}, {0x175, 'w'}, {0x176, 'y'},
                {0x178, 'y'}, {0x179, 'z'}, {0x17E, 'z'}, {0x17F, 's'}, {0xC7, 'c'},  {0xD0, 'd'},  {0xD1, 'n'},
                {0xD8, 'o'},  {0xDC, 'u'},  {0xDD, 'y'},  {0xE7, 'c'},  {0xF0, 'd'},  {0xF1, 'n'},  {0xF8, 'o'},
                {0xFC, 'u'},  {0xFD, 'y'},  {0xFF, 'y'}};
  for (const auto& edge : kEdges) {
    char out[4];
    ASSERT_EQ(MapNameFold::foldCodePoint(edge.cp, out), 1u) << std::hex << edge.cp;
    EXPECT_EQ(out[0], edge.base) << std::hex << edge.cp;
  }
}

TEST(MapNameFold, SurvivesTruncatedAndMalformedInput) {
  EXPECT_EQ(folded("Zilin\xC3"), "zilin");
  EXPECT_EQ(folded("\xFF\xFE a"), "a");
  EXPECT_EQ(folded("\xE2\x80"), "");
  // Never splits a code point at the end of the buffer.
  char small[4];
  EXPECT_EQ(MapNameFold::fold("абв", small, sizeof(small)), 2u);
  EXPECT_STREQ(small, "а");
}

TEST(MapNameFold, RanksHowWellANameAnswers) {
  EXPECT_EQ(MapNameFold::match("nitra", "nitra"), Match::Exact);
  EXPECT_EQ(MapNameFold::match("nitrianska streda", "nitr"), Match::Prefix);
  EXPECT_EQ(MapNameFold::match("sulov hradna", "hrad"), Match::WordPrefix);
  EXPECT_EQ(MapNameFold::match("orava", "rava"), Match::Inside);
  // The later, better occurrence decides: "va" is inside Orava before it starts
  // the second word.
  EXPECT_EQ(MapNameFold::match("orava vapec", "va"), Match::WordPrefix);
  EXPECT_EQ(MapNameFold::match("nitra", "brno"), Match::None);
  EXPECT_EQ(MapNameFold::match("nitra", ""), Match::None);
}

TEST(MapPlaceSearch, FindsASettlementTypedWithoutDiacritics) {
  Rig rig;
  ASSERT_TRUE(rig.begin("zilin"));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  // The city before the village, though both start with the query.
  EXPECT_EQ(rig.found(), (std::vector<std::string>{"Žilina", "Žilinská Lehota"}));

  const MapPlaceSearch::Hit& city = rig.search.hit(0);
  EXPECT_EQ(city.source, Source::Settlement);
  EXPECT_EQ(city.rank, 0);
  // One Mercator metre of rounding, 0.65 m on this ground. A flipped y or an
  // ignored tile corner is kilometres out.
  EXPECT_NEAR(city.latE7, kLatE7, 100);
  EXPECT_NEAR(city.lonE7, kLonE7, 100);
  EXPECT_LE(city.metres, 2u);
  EXPECT_NEAR(rig.search.hit(1).metres, 2086u, 30u);
}

TEST(MapPlaceSearch, TheSamePlaceInTwoZoomsIsOneRow) {
  Rig rig;
  ASSERT_TRUE(rig.begin("zilina"));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z12.tib").c_str()));
  // The district called Žilina is 2 km away and is its own place.
  ASSERT_EQ(rig.search.hitCount(), 2u);
  EXPECT_EQ(rig.search.hit(0).rank, 0);
  EXPECT_EQ(rig.search.hit(1).rank, 3);
  EXPECT_FALSE(rig.search.truncated());
}

// The bus stop "Lietava, OcÚ" is in the shard too and must not be here.
TEST(MapPlaceSearch, PointsJoinTheListBelowTheSettlements) {
  Rig rig;
  ASSERT_TRUE(rig.begin("lietav"));
  ASSERT_TRUE(rig.search.scanShard(fixture("points.tip").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  EXPECT_EQ(rig.found(), (std::vector<std::string>{"Lietavská Lúčka", "Lietava", "Lietavský hrad", "Lietava"}));
  EXPECT_EQ(rig.search.hit(1).source, Source::Settlement);
  EXPECT_EQ(rig.search.hit(2).source, Source::Landmark);
  EXPECT_EQ(rig.search.hit(2).category, static_cast<uint8_t>(MapLandmarkCategory::Castle));
  EXPECT_EQ(rig.search.hit(3).category, static_cast<uint8_t>(MapLandmarkCategory::Guidepost));
}

TEST(MapPlaceSearch, UsefulPlacesCarryTheirCategory) {
  Rig rig;
  ASSERT_TRUE(rig.begin("chata"));
  ASSERT_TRUE(rig.search.scanShard(fixture("points.tip").c_str()));
  ASSERT_EQ(rig.search.hitCount(), 1u);
  EXPECT_EQ(rig.search.hit(0).source, Source::Useful);
  EXPECT_EQ(rig.search.hit(0).category, static_cast<uint8_t>(MapSafetyCategory::Hut));
  EXPECT_NEAR(rig.search.hit(0).latE7, 491900000, 100);
}

// Žilina is the first record, before the flipped byte, so a reader that offered
// names as it went would list it out of a corrupt layer.
TEST(MapPlaceSearch, ACorruptFileOffersNothing) {
  Rig rig;
  ASSERT_TRUE(rig.begin("zilina"));
  EXPECT_FALSE(rig.search.scanTile(fixture("corrupt.tib").c_str()));
  EXPECT_FALSE(rig.search.scanShard(fixture("corrupt.tip").c_str()));
  EXPECT_FALSE(rig.search.scanTile(fixture("absent.tib").c_str()));
  EXPECT_FALSE(rig.search.scanTile(fixture("points.tip").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 0u);
  EXPECT_EQ(rig.search.filesFailed(), 4u);
  // And the search goes on past them.
  EXPECT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 1u);
}

TEST(MapPlaceSearch, WithoutAnOriginThereIsNoDistance) {
  Rig rig;
  ASSERT_TRUE(rig.begin("lietav", /*origin=*/false));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  EXPECT_EQ(rig.found(), (std::vector<std::string>{"Lietava", "Lietavská Lúčka"}));
  EXPECT_EQ(rig.search.hit(0).metres, MapPlaceSearch::kNoDistance);
}

TEST(MapPlaceSearch, RefusesAQueryThatIsTooShort) {
  Rig rig;
  EXPECT_FALSE(rig.begin(""));
  EXPECT_FALSE(rig.begin("ž"));
  EXPECT_FALSE(rig.begin(" - . "));
  EXPECT_TRUE(rig.begin("ži"));
}

// A full list keeps the best sixteen whatever order they arrive in, and says it
// left some out.
TEST(MapPlaceSearch, AFullListKeepsTheBest) {
  // 40 villages, farthest first, so every later one has to push one out.
  Rig rig;
  ASSERT_TRUE(rig.begin("ves"));
  ASSERT_TRUE(rig.search.scanTile(fixture("many.tib").c_str()));
  ASSERT_EQ(rig.search.hitCount(), MapPlaceSearch::kMaxHits);
  EXPECT_TRUE(rig.search.truncated());
  EXPECT_STREQ(rig.search.hit(0).name, "Ves 0");
  EXPECT_STREQ(rig.search.hit(15).name, "Ves 15");
  for (size_t i = 1; i < rig.search.hitCount(); ++i) EXPECT_GT(rig.search.hit(i).metres, rig.search.hit(i - 1).metres);
}

// The one promise the scan makes: a name that matches is never missed, whatever
// the read size cuts through. Letters of one to four bytes, runs of separators
// and joints between names are all in here.
TEST(MapNamePoolScan, NeverMissesANameThatMatches) {
  const std::vector<std::string> kPieces = {"a",
                                            "b",
                                            "A",
                                            "ab",
                                            "aab",
                                            "ž",
                                            "Ž",
                                            "æ",
                                            " ",
                                            "-",
                                            " - ",
                                            "’",
                                            "ế",
                                            "Z\xCC\x8C",
                                            "б",
                                            "\xF0",
                                            "\xC5",
                                            "\xE2\x80",
                                            "\xF0\x9F\x8F\x94",
                                            "s",
                                            "ß",
                                            "z"};
  std::mt19937 rng(2160);
  const auto pick = [&rng](size_t n) { return static_cast<size_t>(rng() % n); };
  size_t matching = 0;
  size_t letThrough = 0;
  size_t names = 0;
  size_t biggest = 0;
  for (int round = 0; round < 400; ++round) {
    std::string pool;
    struct Entry {
      uint32_t offset;
      std::string name;
    };
    std::vector<Entry> entries;
    const size_t count = 1 + pick(round % 20 == 0 ? 9000 : 40);
    for (size_t i = 0; i < count; ++i) {
      std::string name;
      for (size_t k = 1 + pick(9); k > 0; --k) name += kPieces[pick(kPieces.size())];
      entries.push_back({static_cast<uint32_t>(pool.size()), name});
      pool += name;
    }
    // Half the queries are cut out of a real name, so most rounds have a hit.
    std::string query;
    while (query.size() < 2) {
      query = folded(entries[pick(entries.size())].name.c_str());
      if (query.size() > 3) query = folded(query.substr(pick(query.size() - 2), 2 + pick(4)).c_str());
      if (query.empty()) query = "ab";
    }
    MapNamePoolScan scan;
    scan.begin(query.c_str(), static_cast<uint32_t>(pool.size()));
    const size_t chunk = 1 + pick(17);
    for (size_t at = 0; at < pool.size(); at += chunk) {
      const size_t len = std::min(chunk, pool.size() - at);
      scan.feed(reinterpret_cast<const uint8_t*>(pool.data()) + at, len, static_cast<uint32_t>(at));
    }
    scan.finish();
    biggest = std::max(biggest, pool.size());
    for (const Entry& entry : entries) {
      ++names;
      const bool may = scan.mayMatch(entry.offset, entry.name.size());
      if (may) ++letThrough;
      if (MapNameFold::match(folded(entry.name.c_str()).c_str(), query.c_str()) == Match::None) continue;
      ++matching;
      ASSERT_TRUE(may) << "round " << round << " chunk " << chunk << " query '" << query << "' name '" << entry.name;
      ASSERT_TRUE(scan.any());
    }
  }
  // Past 32 kB one mark covers more than 16 bytes, which is its own code path.
  EXPECT_GT(biggest, 60000u);
  // A scan that lets everything through would pass the loop above.
  EXPECT_GT(matching, 1000u);
  EXPECT_LT(letThrough, names * 3 / 4);
}

TEST(MapNamePoolScan, LetsNothingThroughWithoutAMatch) {
  // Long names: a match marks a stretch of 16 bytes, not one name.
  const std::string pool = "Svätý Jur pri BratislavePezinok, CajlaTrnava";
  const auto feed = [&pool](const char* query) {
    MapNamePoolScan scan;
    scan.begin(query, static_cast<uint32_t>(pool.size()));
    scan.feed(reinterpret_cast<const uint8_t*>(pool.data()), pool.size(), 0);
    return scan;
  };
  EXPECT_FALSE(feed("brno").any());
  const MapNamePoolScan scan = feed("trn");
  EXPECT_TRUE(scan.any());
  EXPECT_FALSE(scan.mayMatch(0, 26));
  EXPECT_TRUE(scan.mayMatch(static_cast<uint32_t>(pool.size() - 6), 6));
  // Self-overlapping, so the scan has to fall back and not start over.
  const std::string repeated = "aaab";
  MapNamePoolScan overlap;
  overlap.begin("aab", static_cast<uint32_t>(repeated.size()));
  overlap.feed(reinterpret_cast<const uint8_t*>(repeated.data()), repeated.size(), 0);
  EXPECT_TRUE(overlap.any());
}

// What keeps the keys alive on a board: no step reads more than a buffer of the
// body, or a handful of names.
TEST(MapPlaceSearch, AShardIsReadInSmallSteps) {
  struct Counting : StdioFileSource {
    int reads = 0;
    int read(void* buf, size_t len) override {
      ++reads;
      return StdioFileSource::read(buf, len);
    }
  };
  Counting file;
  MapPlaceSearch search{file};
  MapPlaceSearch::Config config;
  config.query = "ob";
  ASSERT_TRUE(search.begin(config));
  const std::string path = fixture("big.tip");
  ASSERT_TRUE(search.beginShard(path.c_str()));
  int steps = 0;
  int before = file.reads;
  MapPlaceSearch::FileStep step = MapPlaceSearch::FileStep::More;
  while (step == MapPlaceSearch::FileStep::More) {
    step = search.step();
    ++steps;
    // Two buffers of records at most, and four names.
    EXPECT_LE(file.reads - before, 6) << "step " << steps;
    before = file.reads;
  }
  EXPECT_EQ(step, MapPlaceSearch::FileStep::Done);
  EXPECT_GT(steps, 20);
  EXPECT_EQ(search.hitCount(), MapPlaceSearch::kMaxHits);
  EXPECT_TRUE(search.truncated());
}

TEST(MapPlaceSearch, ASearchDroppedInsideAShardStartsClean) {
  Rig rig;
  ASSERT_TRUE(rig.begin("ob"));
  const std::string big = fixture("big.tip");
  ASSERT_TRUE(rig.search.beginShard(big.c_str()));
  EXPECT_EQ(rig.search.step(), MapPlaceSearch::FileStep::More);
  // And once more from among its records, where hits are already on the list.
  ASSERT_TRUE(rig.begin("ob"));
  ASSERT_TRUE(rig.search.beginShard(big.c_str()));
  while (rig.search.hitCount() == 0) ASSERT_EQ(rig.search.step(), MapPlaceSearch::FileStep::More);
  ASSERT_TRUE(rig.begin("chata"));
  EXPECT_EQ(rig.search.filesRead(), 0u);
  EXPECT_EQ(rig.search.hitCount(), 0u);
  EXPECT_EQ(rig.search.step(), MapPlaceSearch::FileStep::Failed);
  ASSERT_TRUE(rig.search.scanShard(fixture("points.tip").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 1u);
  EXPECT_EQ(rig.search.filesFailed(), 0u);
}

// A name far into the pool, and one that a later record shares with an earlier
// one. The first read of the pool alone finds neither.
TEST(MapPlaceSearch, NamesDeepInABigShardAreFoundWhereTheyAre) {
  Rig rig;
  ASSERT_TRUE(rig.begin("cislo 898"));
  ASSERT_TRUE(rig.search.scanShard(fixture("big.tip").c_str()));
  ASSERT_EQ(rig.search.hitCount(), 1u);
  EXPECT_STREQ(rig.search.hit(0).name, "Prameň číslo 898");
  EXPECT_NEAR(rig.search.hit(0).latE7, 490000000 + 2000 * 898, 100);
  // The scan let a neighbour or two through, not the other 899.
  EXPECT_LE(rig.search.namesRead(), 4u);

  // Records 39, 159, 279 ... carry one name, stored once.
  ASSERT_TRUE(rig.begin("obora 39"));
  ASSERT_TRUE(rig.search.scanShard(fixture("big.tip").c_str()));
  ASSERT_EQ(rig.search.hitCount(), 8u);
  std::vector<int32_t> lats;
  for (size_t i = 0; i < 8; ++i) lats.push_back(rig.search.hit(i).latE7);
  std::sort(lats.begin(), lats.end());
  for (int i = 0; i < 8; ++i) EXPECT_NEAR(lats[i], 490000000 + 2000 * (39 + 120 * i), 100);
}

// The phone may replace a shard while it is being read. The open handle still
// holds the old one, so every name and position must come from there.
TEST(MapPlaceSearch, AShardReplacedWhileItIsReadDoesNotMixTheTwo) {
  namespace fs = std::filesystem;
  const fs::path path = fs::path(testing::TempDir()) / "t2160-swap.tip";
  const fs::path next = fs::path(testing::TempDir()) / "t2160-swap.part";
  fs::copy_file(fixture("big.tip"), path, fs::copy_options::overwrite_existing);
  fs::copy_file(fixture("points.tip"), next, fs::copy_options::overwrite_existing);
  Rig rig;
  ASSERT_TRUE(rig.begin("cislo 898"));
  const std::string name = path.string();
  ASSERT_TRUE(rig.search.beginShard(name.c_str()));
  EXPECT_EQ(rig.search.step(), MapPlaceSearch::FileStep::More);
  fs::rename(next, path);
  MapPlaceSearch::FileStep step = MapPlaceSearch::FileStep::More;
  while (step == MapPlaceSearch::FileStep::More) step = rig.search.step();
  EXPECT_EQ(step, MapPlaceSearch::FileStep::Done);
  ASSERT_EQ(rig.search.hitCount(), 1u);
  EXPECT_STREQ(rig.search.hit(0).name, "Prameň číslo 898");
  fs::remove(path);
}

// The point of the list: a town no tile on the card names.
TEST(MapPlaceSearch, AListFindsAPlaceWithoutItsMap) {
  Rig rig;
  ASSERT_TRUE(rig.begin("wien"));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 0u);
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  ASSERT_EQ(rig.search.hitCount(), 1u);
  EXPECT_STREQ(rig.search.hit(0).name, "Wien");
  EXPECT_EQ(rig.search.hit(0).source, Source::Settlement);
  EXPECT_EQ(rig.search.hit(0).rank, 0);
  EXPECT_NEAR(rig.search.hit(0).latE7, 482082000, 100);
  EXPECT_NEAR(rig.search.hit(0).lonE7, 163738000, 100);
}

// Names cut by a read, on either side of it, come out whole and in place.
TEST(MapPlaceSearch, EveryNameOfAListIsRead) {
  int found = 0;
  for (int i = 0; i < 400; ++i) {
    Rig rig;
    const std::string name = "Kiskunfélegyháza " + std::to_string(i);
    ASSERT_TRUE(rig.begin(name.c_str()));
    ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
    ASSERT_GE(rig.search.hitCount(), 1u) << name;
    EXPECT_EQ(rig.search.hit(0).name, name);
    EXPECT_NEAR(rig.search.hit(0).latE7, 470000000 + 40000 * i, 100) << name;
    ++found;
  }
  EXPECT_EQ(found, 400);
}

TEST(MapPlaceSearch, APlaceInTheListAndInATileIsOneRow) {
  Rig rig;
  ASSERT_TRUE(rig.begin("zilina"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z12.tib").c_str()));
  // The city and the district of the same name, not one row a file.
  EXPECT_EQ(rig.search.hitCount(), 2u);
}

// The names go on the result list before the checksum is known, so a bad one has
// to take back exactly what it added.
TEST(MapPlaceSearch, ACorruptListTakesItsNamesBack) {
  Rig rig;
  ASSERT_TRUE(rig.begin("li"));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  const std::vector<std::string> before = rig.found();
  ASSERT_FALSE(before.empty());
  EXPECT_FALSE(rig.search.scanList(fixture("corrupt.tin").c_str()));
  EXPECT_EQ(rig.found(), before);
  EXPECT_FALSE(rig.search.truncated());
  EXPECT_FALSE(rig.search.scanList(fixture("z11.tib").c_str()));
  EXPECT_FALSE(rig.search.scanList(fixture("points.tip").c_str()));
  EXPECT_EQ(rig.search.filesFailed(), 3u);

  // With a full result, where the three towns of the bad file pushed villages out.
  ASSERT_TRUE(rig.begin("ves"));
  ASSERT_TRUE(rig.search.scanTile(fixture("many.tib").c_str()));
  const std::vector<std::string> villages = rig.found();
  ASSERT_EQ(villages.size(), MapPlaceSearch::kMaxHits);
  EXPECT_FALSE(rig.search.scanList(fixture("corrupt.tin").c_str()));
  EXPECT_EQ(rig.found(), villages);

  // And from nothing, where the bad file alone overflowed it.
  ASSERT_TRUE(rig.begin("sk"));
  EXPECT_FALSE(rig.search.scanList(fixture("corrupt.tin").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 0u);
  EXPECT_FALSE(rig.search.truncated());
}

// A full list drops a name before it works out where it is. That may not change
// which sixteen are left, nor whether the header says there were more.
TEST(MapPlaceSearch, TheListKeepsTheBestOfAllItsNames) {
  struct Row {
    Match match;
    uint8_t rank;
    uint32_t metres;
    std::string name;
  };
  for (const char* query : {"za", "un", "li", "ves", "kuz", "ku", "12", "hor", "il"}) {
    Rig rig;
    ASSERT_TRUE(rig.begin(query));
    // Sixteen villages first, so the list meets a full result.
    ASSERT_TRUE(rig.search.scanTile(fixture("many.tib").c_str()));
    const std::vector<std::string> villages = rig.found();
    const bool before = rig.search.truncated();
    ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));

    std::vector<Row> rows;
    if (std::string(query) == "ves" || std::string(query) == "12") {
      for (int i = 0; i < 40; ++i) {
        const std::string name = "Ves " + std::to_string(i);
        const Match match = MapNameFold::match(folded(name.c_str()).c_str(), query);
        const auto lat = static_cast<int32_t>(kLatE7 - 10000 * i);
        if (match != Match::None) rows.push_back({match, 2, PinGeo::distanceM(kLatE7, kLonE7, lat, kLonE7), name});
      }
    }
    StdioFileSource file;
    MapNameListReader reader;
    ASSERT_TRUE(reader.open(file, fixture("names.tin").c_str()));
    MapNameListReader::Record record;
    for (auto step = reader.next(record); step != MapNameListReader::Step::Passed; step = reader.next(record)) {
      ASSERT_NE(step, MapNameListReader::Step::Failed);
      if (step != MapNameListReader::Step::Record) continue;
      const std::string name(record.name, record.nameLen);
      const Match match = MapNameFold::match(folded(name.c_str()).c_str(), query);
      if (match == Match::None) continue;
      double lat = 0;
      double lon = 0;
      MapProjection::mercToLonLat(record.x, record.y, lat, lon);
      rows.push_back({match, record.kind,
                      PinGeo::distanceM(kLatE7, kLonE7, static_cast<int32_t>(std::lround(lat * 1e7)),
                                        static_cast<int32_t>(std::lround(lon * 1e7))),
                      name});
    }
    std::stable_sort(rows.begin(), rows.end(), [](const Row& a, const Row& b) {
      return std::tie(a.match, a.rank, a.metres, a.name) < std::tie(b.match, b.rank, b.metres, b.name);
    });
    EXPECT_EQ(rig.search.truncated(), rows.size() > MapPlaceSearch::kMaxHits) << query << before;
    if (rows.size() > MapPlaceSearch::kMaxHits) rows.resize(MapPlaceSearch::kMaxHits);
    std::vector<std::string> want;
    for (const Row& row : rows) want.push_back(row.name);
    EXPECT_EQ(rig.found(), want) << query;
  }
}

TEST(MapPlaceSearch, AFullResultStillSeesWhatComesAfter) {
  Rig rig;
  ASSERT_TRUE(rig.begin("stolna"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  EXPECT_EQ(rig.search.hitCount(), MapPlaceSearch::kMaxHits);
  EXPECT_STREQ(rig.search.hit(15).name, "Štôlňa P");
  EXPECT_TRUE(rig.search.truncated());

  ASSERT_TRUE(rig.begin("stolna"));
  ASSERT_TRUE(rig.search.scanList(fixture("names-exact.tin").c_str()));
  EXPECT_STREQ(rig.search.hit(0).name, "Štôlňa");
}

TEST(MapPlaceSearch, TwoVillagesOfOneNameStayTwo) {
  Rig rig;
  ASSERT_TRUE(rig.begin("kuzelj"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 2u);
  // 2 km between the tile's and the list's: not one village that was moved.
  ASSERT_TRUE(rig.begin("horky"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 2u);
  // A village and a district.
  ASSERT_TRUE(rig.begin("hajik"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z12.tib").c_str()));
  EXPECT_EQ(rig.search.hitCount(), 2u);
}

// Every way a list can be wrong while its header checksum holds, and that one too.
TEST(MapPlaceSearch, AListThatIsNotWhatItSaysIsRefused) {
  std::ifstream in(fixture("names.tin"), std::ios::binary);
  const std::string good((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const std::string path = testing::TempDir() + "t2160-bad.tin";
  const auto scan = [&path](std::string bytes, bool mendHeader) {
    if (mendHeader) {
      std::fill(bytes.begin() + 44, bytes.begin() + 48, '\0');
      const uint32_t crc = MapCrc32::of(reinterpret_cast<const uint8_t*>(bytes.data()), 48);
      std::memcpy(&bytes[44], &crc, sizeof(crc));
    }
    std::ofstream(path, std::ios::binary) << bytes;
    Rig rig;
    EXPECT_TRUE(rig.begin("wien"));
    return rig.search.scanList(path.c_str());
  };
  EXPECT_TRUE(scan(good, true));
  std::string bad = good;
  bad[45] = static_cast<char>(bad[45] ^ 1);
  EXPECT_FALSE(scan(bad, false)) << "header checksum";
  bad = good;
  bad[4] = 2;
  EXPECT_FALSE(scan(bad, true)) << "a newer version";
  bad = good;
  bad[30] = 1;
  EXPECT_FALSE(scan(bad, true)) << "reserved bytes";
  bad = good;
  bad[12] = static_cast<char>(bad[12] - 1);
  EXPECT_FALSE(scan(bad, true)) << "one record too few";
  bad = good;
  bad[12] = static_cast<char>(bad[12] + 1);
  EXPECT_FALSE(scan(bad, true)) << "one record too many";
  EXPECT_FALSE(scan(good.substr(0, good.size() - 1), true)) << "cut short";
  std::remove(path.c_str());
}

TEST(MapPlaceSearch, AListIsReadInSmallStepsAndCanBeDropped) {
  struct Counting : StdioFileSource {
    int reads = 0;
    int read(void* buf, size_t len) override {
      ++reads;
      return StdioFileSource::read(buf, len);
    }
  };
  Counting file;
  MapPlaceSearch search{file};
  MapPlaceSearch::Config config;
  config.query = "za";
  ASSERT_TRUE(search.begin(config));
  ASSERT_TRUE(search.beginList(fixture("names.tin").c_str()));
  int steps = 0;
  int before = file.reads;
  MapPlaceSearch::FileStep step = MapPlaceSearch::FileStep::More;
  while (step == MapPlaceSearch::FileStep::More) {
    step = search.step();
    ++steps;
    EXPECT_LE(file.reads - before, 1) << "step " << steps;
    before = file.reads;
  }
  EXPECT_EQ(step, MapPlaceSearch::FileStep::Done);
  EXPECT_GT(steps, 10);
  uint32_t col = 0;
  uint32_t row = 0;
  EXPECT_TRUE(search.listCell(col, row));
  EXPECT_EQ(col, 70u);
  EXPECT_EQ(row, 43u);

  ASSERT_TRUE(search.beginList(fixture("names.tin").c_str()));
  EXPECT_EQ(search.step(), MapPlaceSearch::FileStep::More);
  EXPECT_EQ(search.step(), MapPlaceSearch::FileStep::More);
  ASSERT_TRUE(search.begin(config));
  EXPECT_EQ(search.step(), MapPlaceSearch::FileStep::Failed);
  EXPECT_EQ(search.hitCount(), 0u);
  EXPECT_EQ(search.filesFailed(), 0u);
}

// The list's Rosina is 300 m from the tile's: the node was moved between the two.
TEST(MapPlaceSearch, AVillageMovedBetweenTwoBuildsIsOneRow) {
  Rig rig;
  ASSERT_TRUE(rig.begin("rosina"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  ASSERT_TRUE(rig.search.scanTile(fixture("z11.tib").c_str()));
  ASSERT_EQ(rig.search.hitCount(), 1u);
  EXPECT_NEAR(rig.search.hit(0).latE7, 491727000, 200);
}

// The three readers share one place in RAM, so the next file takes it from the last
// one. What a half-read list had put on the result must go with it.
TEST(MapPlaceSearch, TheNextFileTakesOverFromAHalfReadOne) {
  const std::string list = fixture("names.tin");
  const std::string shard = fixture("big.tip");
  const std::string tile = fixture("z11.tib");
  uint32_t col = 0;
  uint32_t row = 0;

  Rig clean;
  ASSERT_TRUE(clean.begin("za"));
  ASSERT_TRUE(clean.search.scanTile(tile.c_str()));

  Rig rig;
  ASSERT_TRUE(rig.begin("za"));
  ASSERT_TRUE(rig.search.beginList(list.c_str()));
  while (rig.search.hitCount() < 3) ASSERT_EQ(rig.search.step(), MapPlaceSearch::FileStep::More);
  ASSERT_TRUE(rig.search.scanTile(tile.c_str()));
  EXPECT_EQ(rig.found(), clean.found());
  EXPECT_EQ(rig.search.filesFailed(), 1u) << "the list nobody finished";
  EXPECT_FALSE(rig.search.listCell(col, row));
  EXPECT_EQ(rig.search.step(), MapPlaceSearch::FileStep::Failed) << "nothing is open";

  // A shard after half a list, and a list after half a shard.
  ASSERT_TRUE(rig.search.beginList(list.c_str()));
  EXPECT_EQ(rig.search.step(), MapPlaceSearch::FileStep::More);
  ASSERT_TRUE(rig.search.beginShard(shard.c_str()));
  EXPECT_EQ(rig.found(), clean.found());
  EXPECT_EQ(rig.search.step(), MapPlaceSearch::FileStep::More);
  EXPECT_FALSE(rig.search.listCell(col, row));
  ASSERT_TRUE(rig.search.scanList(list.c_str()));
  EXPECT_TRUE(rig.search.listCell(col, row));
  EXPECT_EQ(rig.search.filesFailed(), 3u);
}

// A reader is used again for the next file of its kind, which is the usual case: all
// lists, then all tiles, then all shards. Each file must cost and give what it does
// in a search of its own.
TEST(MapPlaceSearch, AFileReadsTheSameAfterAnotherOfItsKind) {
  struct File {
    const char* name;
    bool (MapPlaceSearch::*scan)(const char*);
  };
  const File files[] = {
      {"names.tin", &MapPlaceSearch::scanList},   {"names-exact.tin", &MapPlaceSearch::scanList},
      {"names.tin", &MapPlaceSearch::scanList},   {"z11.tib", &MapPlaceSearch::scanTile},
      {"z12.tib", &MapPlaceSearch::scanTile},     {"z11.tib", &MapPlaceSearch::scanTile},
      {"big.tip", &MapPlaceSearch::scanShard},    {"points.tip", &MapPlaceSearch::scanShard},
      {"big.tip", &MapPlaceSearch::scanShard},    {"names-exact.tin", &MapPlaceSearch::scanList},
      {"points.tip", &MapPlaceSearch::scanShard}, {"z12.tib", &MapPlaceSearch::scanTile},
  };
  for (const char* query : {"za", "ob", "chata", "qqq"}) {
    Rig rig;
    ASSERT_TRUE(rig.begin(query));
    uint32_t bytes = 0;
    uint32_t names = 0;
    for (const File& file : files) {
      Rig alone;
      ASSERT_TRUE(alone.begin(query));
      ASSERT_TRUE((alone.search.*file.scan)(fixture(file.name).c_str()));
      ASSERT_TRUE((rig.search.*file.scan)(fixture(file.name).c_str()));
      bytes += alone.search.bytesRead();
      names += alone.search.namesRead();
      EXPECT_EQ(rig.search.bytesRead(), bytes) << query << " after " << file.name;
      EXPECT_EQ(rig.search.namesRead(), names) << query << " after " << file.name;
    }
    EXPECT_EQ(rig.search.filesFailed(), 0u);
  }
}

// The byte count is what the log line reports, so it has to be the card's. A list and
// a shard with no match are read once, whole.
TEST(MapPlaceSearch, BytesReadAreTheBytesOfTheFile) {
  const auto sizeOf = [](const char* name) {
    std::FILE* f = std::fopen(fixture(name).c_str(), "rb");
    std::fseek(f, 0, SEEK_END);
    const long size = std::ftell(f);
    std::fclose(f);
    return static_cast<uint32_t>(size);
  };
  Rig rig;
  ASSERT_TRUE(rig.begin("qqq"));
  ASSERT_TRUE(rig.search.scanList(fixture("names.tin").c_str()));
  EXPECT_EQ(rig.search.bytesRead(), sizeOf("names.tin"));
  ASSERT_TRUE(rig.search.scanShard(fixture("big.tip").c_str()));
  EXPECT_EQ(rig.search.bytesRead(), sizeOf("names.tin") + sizeOf("big.tip"));
}

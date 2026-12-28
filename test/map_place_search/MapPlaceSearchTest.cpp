#include "MapPlaceSearch.h"

#include <gtest/gtest.h>

#include <string>
#include <vector>

#include "MapNameFold.h"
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
  StdioFileSource names;
  MapPlaceSearch search{file, names};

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

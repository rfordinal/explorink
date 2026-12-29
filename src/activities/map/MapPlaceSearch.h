#pragma once

#include <cstddef>
#include <cstdint>

#include "IFileSource.h"
#include "MapNameFold.h"
#include "MapNamePoolScan.h"
#include "MapPointReader.h"
#include "MapPointTypes.h"
#include "MapTileReader.h"

// Finds a named place on the card (docs/place-search.md).
//
// There is no index and none is needed: every tile already carries its place
// names in a layer of its own, a few hundred bytes behind a directory entry, so
// a search reads that layer out of the coarse tiles and skips the roads. That is
// what makes this work on a card that was filled before the feature existed.
//
// This class is the part with no card in it -- one file in, better hits kept --
// so the host tests run the same code the device does. Which files to feed it is
// MapCardWalk's question.
//
// ## Two passes over a layer, and usually only the first
//
// A layer's checksum is known only once the layer has been read to its end
// (MapTileReader::layerCheck()). Offering hits on the way would put a name from
// a corrupt tile on the list, at a corrupt position. So the first pass only asks
// "does anything here match", and the few files that say yes are read again,
// verified, for real. A point shard is a big file and works the same way, except
// that its first pass reads straight through (MapNamePoolScan) and that it can be
// walked in steps: one shard took an X3 2.4 s, and no key is read meanwhile.
//
// ## RAM
//
// About 8 KB with its two readers. Heap only, for as long as the search screen
// is up.
class MapPlaceSearch {
 public:
  // Rows a result list can hold. More than fit one page, few enough to scroll by
  // hand; a query that overflows it needs another letter, not another page.
  static constexpr size_t kMaxHits = 16;
  // A result row prints this much of a name. The longest settlement name in a
  // 1,600-tile sample is 32 bytes.
  static constexpr size_t kNameBytes = 48;
  // Below this a query matches half the card.
  static constexpr size_t kMinQueryBytes = 2;
  static constexpr size_t kMaxQueryBytes = 48;
  static constexpr uint32_t kNoDistance = 0xFFFFFFFFu;

  enum class Source : uint8_t { Settlement, Landmark, Useful };

  struct Config {
    // What was typed. Copied and folded by begin().
    const char* query = nullptr;
    // Where distances are measured from. Without an origin the list still
    // works; it orders by name inside one importance and prints no distance.
    bool hasOrigin = false;
    int32_t originLatE7 = 0;
    int32_t originLonE7 = 0;
  };

  struct Hit {
    int32_t latE7 = 0;
    int32_t lonE7 = 0;
    int32_t mercX = 0;
    int32_t mercY = 0;
    uint32_t metres = kNoDistance;
    Source source = Source::Settlement;
    // Settlement: the tile's place rank (0 city, 1 town, 2 village, 3 hamlet or
    // city district). Otherwise 0.
    uint8_t rank = 0;
    // Landmark / Useful: the category id of that kind. Otherwise 0.
    uint8_t category = 0;
    uint8_t flags = 0;
    MapNameFold::Match match = MapNameFold::Match::None;
    char name[kNameBytes] = {};
  };

  // Two sources because a point shard keeps its names in a pool behind the
  // records: with one handle every name would be a seek away and a seek back.
  // `nameFile` is opened only for a shard that has something to offer. Both must
  // outlive this object.
  MapPlaceSearch(IFileSource& file, IFileSource& nameFile);

  // False when the query is too short to search for; nothing is reset then.
  bool begin(const Config& config);

  // One file each. False when the file could not be read or failed its checksum,
  // which costs that file's names and nothing else.
  bool scanTile(const char* path);
  bool scanShard(const char* path);

  // scanShard() in pieces, each a few card reads long. beginShard() is false
  // when the shard is already over: unreadable, and counted as such. `path` must
  // stay as it is until a step says anything but More.
  enum class ShardStep : uint8_t { More, Done, Failed };
  bool beginShard(const char* path);
  ShardStep stepShard();

  size_t hitCount() const { return hitCount_; }
  const Hit& hit(size_t index) const { return hits_[index]; }
  // True when something matched and there was no room for it.
  bool truncated() const { return truncated_; }

  uint32_t filesRead() const { return filesRead_; }
  uint32_t filesFailed() const { return filesFailed_; }
  // Names compared one by one: all of a tile's, and of a shard only those the
  // pool scan let through.
  uint32_t namesRead() const { return namesRead_; }
  uint32_t bytesRead() const { return bytesRead_; }

 private:
  // A shard name is at most kPointNameMaxBytes (63); a tile's may be 255 on the
  // wire. A match past this many bytes of a name is not found.
  static constexpr size_t kReadNameBytes = 96;
  static constexpr size_t kPoolWindowBytes = 512;
  // One step over a shard's records ends at whichever comes first. The records
  // of one read are in RAM; a name is usually a trip to the card.
  static constexpr size_t kStepRecords = 50;
  static constexpr size_t kStepNames = 4;
  static_assert(MapNamePoolScan::kMaxQuery >= kMaxQueryBytes, "the pool scan follows a whole query");

  MapNameFold::Match matchName(const char* name);
  void offer(Hit& candidate, const char* name);
  bool scanPlaces(bool collect, bool& matched);
  ShardStep stepRecords();
  ShardStep endShard(bool ok);
  bool readPoolName(const MapPointReader::Record& record, char* out, size_t cap);

  IFileSource& file_;
  IFileSource& nameFile_;
  MapTileReader tile_;
  MapPointReader shard_;

  // Where the open shard's pass stands: first its body, front to back, then the
  // records whose names may match.
  bool inBody_ = false;
  const char* shardPath_ = nullptr;
  MapNamePoolScan poolScan_;

  // The slice of the open shard's name pool held in RAM. The writer lays names
  // down in record order, so the names worth reading are often neighbours.
  uint8_t poolWindow_[kPoolWindowBytes];
  uint32_t poolWindowStart_ = 0;
  size_t poolWindowFill_ = 0;

  char query_[kMaxQueryBytes] = {};
  char folded_[kReadNameBytes] = {};
  bool hasOrigin_ = false;
  int32_t originLatE7_ = 0;
  int32_t originLonE7_ = 0;

  Hit hits_[kMaxHits];
  size_t hitCount_ = 0;
  bool truncated_ = false;
  uint32_t filesRead_ = 0;
  uint32_t filesFailed_ = 0;
  uint32_t namesRead_ = 0;
  uint32_t bytesRead_ = 0;
};

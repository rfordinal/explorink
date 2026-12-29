#pragma once

#include <cstddef>
#include <cstdint>
#include <variant>

#include "IFileSource.h"
#include "MapNameFold.h"
#include "MapNameListReader.h"
#include "MapNamePoolScan.h"
#include "MapPointReader.h"
#include "MapPointTypes.h"
#include "MapTileReader.h"

// Finds a named place on the card (docs/place-search.md).
//
// Three kinds of file hold names:
//   - a name list (.tin), every settlement in some 200 x 200 km. It is what finds
//     a place whose map is not on the card.
//   - a tile (.tib), in a layer of its own that can be read without the roads. It
//     adds the hamlets, and it is all there is on a card with no list.
//   - a point shard (.tip), for landmarks and useful places.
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
// Under 7 KB, most of it the tile reader. Heap only, for as long as the search
// screen is up. The three readers share one place, because one file is open at a
// time: side by side they left an X3 with 6 kB free while the phone was sending a
// file (docs/place-search.md, 2026-12-29).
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
    // Settlement: from a name list and not from a tile.
    bool listed = false;
    MapNameFold::Match match = MapNameFold::Match::None;
    char name[kNameBytes] = {};
  };

  // `file` must outlive this object. One source for a shard's records and its
  // names, on purpose: a shard the phone replaces in the middle of a search stays
  // the old one on an open handle, and a second handle opened later would read
  // the new file at the old file's offsets -- a right name on a wrong place.
  explicit MapPlaceSearch(IFileSource& file);

  // False when the query is too short to search for; nothing is reset then.
  bool begin(const Config& config);

  // One file each. False when the file could not be read or failed its checksum,
  // which costs that file's names and nothing else.
  bool scanTile(const char* path);
  bool scanShard(const char* path);
  bool scanList(const char* path);

  // The two big ones in pieces, each a few card reads long. begin is false when
  // the file is already over: unreadable, and counted as such.
  enum class FileStep : uint8_t { More, Done, Failed };
  bool beginShard(const char* path);
  bool beginList(const char* path);
  // The cell the last list was for. Ask right after its Done: the next tile or shard
  // takes the reader away. False: no list, or a list for no cell.
  bool listCell(uint32_t& col, uint32_t& row) const;
  FileStep step();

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
  // One step over a shard's records ends at whichever comes first. The records
  // of one read are in RAM; a name is a trip to the card.
  static constexpr size_t kStepRecords = 50;
  static constexpr size_t kStepNames = 4;
  static_assert(MapNamePoolScan::kMaxQuery >= kMaxQueryBytes, "the pool scan follows a whole query");

  MapNameFold::Match matchName(const char* name);
  void offer(Hit& candidate, const char* name);
  bool scanPlaces(MapTileReader& tile, bool collect, bool& matched);

  struct Shard {
    MapPointReader reader;
    // Where the pass stands: first the body, front to back, then the records
    // whose names may match.
    bool inBody = false;
    MapNamePoolScan pool;
  };
  struct List {
    MapNameListReader reader;
    // A list is read once and its checksum comes last, so its names go straight
    // into hits_, and this is the way back when the checksum fails. In here
    // because nothing but a list needs it.
    Hit hitsBefore[kMaxHits];
    size_t hitCountBefore = 0;
    bool truncatedBefore = false;
  };

  FileStep stepShard(Shard& shard);
  FileStep stepRecords(Shard& shard);
  FileStep stepList(List& list);
  FileStep endShard(Shard& shard, bool ok);
  FileStep endList(List& list, bool ok);
  // Gives up the file a search was left in the middle of, if it was.
  void dropFile();

  // The reader for the next file. Whatever another kind of file kept is gone.
  template <typename T>
  T& use() {
    if (T* same = std::get_if<T>(&reader_)) return *same;
    return reader_.template emplace<T>();
  }

  IFileSource& file_;
  std::variant<MapTileReader, Shard, List> reader_;
  // The tile reader is the big one, and the other two are free as long as they fit
  // under it.
  static_assert(sizeof(Shard) <= sizeof(MapTileReader) && sizeof(List) <= sizeof(MapTileReader),
                "a shard or a list now costs heap of its own");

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

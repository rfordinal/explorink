#pragma once

#include <HalStorage.h>

#include <cstddef>
#include <cstdint>
#include <utility>

#include "HalFileSource.h"

// Walks the card's map files for a name search, one file per step, so the caller
// can stop between any two of them (docs/place-search.md).
//
// First the name lists, because each makes the z11 tiles under it needless.
//
// Then which tiles, and why not simply every one: names repeat down the zoom
// levels and the coarse tiles are few. z11 holds cities, towns and villages; z12 adds
// hamlets and city districts; z13 adds nothing over z12 (0 new names in 1,167
// tiles, 2026-12-28). So z13 is read only where the card has no z12 tile over it,
// which is what a card filled at the closest zoom alone looks like.
class MapCardWalk {
 public:
  enum class Step : uint8_t {
    List,     // path() is a .tin
    Tile,     // path() is a .tib
    Shard,    // path() is a .tip
    Skipped,  // nothing to read this time; call again
    Done,
  };

  // `rootDir` is not copied. `points` = walk the point shards too.
  void begin(const char* rootDir, bool points);
  Step next();
  // A list for this z7 cell was read and its checksum held: it has every city, town
  // and village a z11 tile there could name. Not said, the tiles are read.
  void cellIsListed(uint32_t col7, uint32_t row7);
  const char* path() const { return path_; }
  // The file path() names, still open from the directory it was found in. Valid
  // once per List, Tile or Shard step; the next step closes what nobody took.
  HalFile takeFile() { return std::move(file_); }
  // Closes everything it holds. begin() may follow.
  void end();

 private:
  enum class Phase : uint8_t { Lists, Z11, Z12, Z13, Points, Done };

  uint8_t zoom() const;
  const char* folder() const;
  bool openPhase();
  void nextPhase();
  void closeFile();
  void loadCoveredRows(uint32_t col12);

  const char* rootDir_ = nullptr;
  bool points_ = false;
  Phase phase_ = Phase::Done;
  bool phaseOpen_ = false;
  bool colOpen_ = false;
  HalFile zoomDir_;
  HalFile colDir_;
  HalFile file_;
  uint32_t col_ = 0;
  char path_[64] = {};

  // The z7 cells cellIsListed() was told about. A card holds the nine around the
  // rider and those of the areas picked by hand; one that does not fit here only
  // has its z11 tiles read for nothing.
  static constexpr size_t kMaxListed = 48;
  struct Cell {
    uint8_t col;
    uint8_t row;
  };
  Cell listed_[kMaxListed] = {};
  size_t listedCount_ = 0;
  bool listed(uint32_t col11, uint32_t row11) const;

  // The z12 rows the card has in column coveredCol_, one bit per row of the
  // grid. Read once per z12 column instead of asking the card about every z13
  // tile's parent.
  static constexpr uint32_t kRows12 = 4096;
  static constexpr uint32_t kNoCol = 0xFFFFFFFFu;
  uint32_t coveredCol_ = kNoCol;
  uint8_t coveredRows_[kRows12 / 8] = {};
};

// Reads the file the walk stands on through the handle the walk already has.
//
// Why: opening by path looks up every directory from the root again, and the
// walk opened the file to learn its name. On an X3 a tile cost 15 ms, for 300
// bytes of names (docs/place-search.md, 2026-12-29).
class WalkFileSource : public HalFileSource {
 public:
  explicit WalkFileSource(MapCardWalk& walk) : walk_(walk) {}
  bool open(const char* path) override {
    if (path != walk_.path()) return HalFileSource::open(path);
    return adopt(walk_.takeFile());
  }

 private:
  MapCardWalk& walk_;
};

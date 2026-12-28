#pragma once

#include <HalStorage.h>

#include <cstddef>
#include <cstdint>

// Walks the card's map files for a name search, one file per step, so the caller
// can stop between any two of them (docs/place-search.md).
//
// Which files, and why not simply every tile: names repeat down the zoom levels
// and the coarse tiles are few. z11 holds cities, towns and villages; z12 adds
// hamlets and city districts; z13 adds nothing over z12 (0 new names in 1,167
// tiles, 2026-12-28). So z13 is read only where the card has no z12 tile over it,
// which is what a card filled at the closest zoom alone looks like.
class MapCardWalk {
 public:
  enum class Step : uint8_t {
    Tile,     // path() is a .tib
    Shard,    // path() is a .tip
    Skipped,  // nothing to read this time; call again
    Done,
  };

  // `rootDir` is not copied. `points` = walk the point shards too.
  void begin(const char* rootDir, bool points);
  Step next();
  const char* path() const { return path_; }
  // Closes both directories. begin() may follow.
  void end();

 private:
  enum class Phase : uint8_t { Z11, Z12, Z13, Points, Done };

  uint8_t zoom() const;
  bool openPhase();
  void nextPhase();
  void loadCoveredRows(uint32_t col12);

  const char* rootDir_ = nullptr;
  bool points_ = false;
  Phase phase_ = Phase::Done;
  bool phaseOpen_ = false;
  bool colOpen_ = false;
  HalFile zoomDir_;
  HalFile colDir_;
  uint32_t col_ = 0;
  char path_[64] = {};

  // The z12 rows the card has in column coveredCol_, one bit per row of the
  // grid. Read once per z12 column instead of asking the card about every z13
  // tile's parent.
  static constexpr uint32_t kRows12 = 4096;
  static constexpr uint32_t kNoCol = 0xFFFFFFFFu;
  uint32_t coveredCol_ = kNoCol;
  uint8_t coveredRows_[kRows12 / 8] = {};
};

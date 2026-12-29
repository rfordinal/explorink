#include "MapCardWalk.h"

#include <cstdio>
#include <cstring>

#include "MapPointShards.h"

namespace {

// "1121" or "715.tib": digits, then exactly `suffix`. Anything else on the card
// -- a transfer's .part file, a hidden file a desktop left behind -- is refused.
bool parseNumber(const char* name, const char* suffix, uint32_t& out) {
  if (*name < '0' || *name > '9') return false;
  uint32_t value = 0;
  while (*name >= '0' && *name <= '9') {
    if (value > 0xFFFFFFu) return false;
    value = value * 10 + static_cast<uint32_t>(*name - '0');
    ++name;
  }
  if (std::strcmp(name, suffix) != 0) return false;
  out = value;
  return true;
}

bool nameOf(HalFile& file, const char* suffix, uint32_t& out) {
  // Longer than any name of ours. A longer one comes back empty from the card
  // (or cut, from the simulator) and fails either way.
  char name[24];
  name[0] = '\0';
  file.getName(name, sizeof(name));
  return parseNumber(name, suffix, out);
}

}  // namespace

void MapCardWalk::begin(const char* rootDir, bool points) {
  end();
  rootDir_ = rootDir;
  points_ = points;
  phase_ = rootDir == nullptr ? Phase::Done : Phase::Z11;
  coveredCol_ = kNoCol;
}

// The entry nobody took. Closed at the next step and not when a later file is
// assigned over it, so the walk never holds two.
void MapCardWalk::closeFile() {
  if (file_.isOpen()) file_.close();
}

void MapCardWalk::end() {
  closeFile();
  if (colOpen_) colDir_.close();
  if (phaseOpen_) zoomDir_.close();
  colOpen_ = false;
  phaseOpen_ = false;
  phase_ = Phase::Done;
}

uint8_t MapCardWalk::zoom() const {
  switch (phase_) {
    case Phase::Z11:
      return 11;
    case Phase::Z12:
      return 12;
    case Phase::Z13:
      return 13;
    case Phase::Points:
      return MapPointShards::kShardZoom;
    case Phase::Done:
      break;
  }
  return 0;
}

bool MapCardWalk::openPhase() {
  snprintf(path_, sizeof(path_), "%s/%s/%u", rootDir_, phase_ == Phase::Points ? "points" : "base",
           static_cast<unsigned>(zoom()));
  zoomDir_ = Storage.open(path_);
  if (!zoomDir_) return false;  // a card without this level: nothing to read, not an error
  if (!zoomDir_.isDirectory()) {
    zoomDir_.close();
    return false;
  }
  phaseOpen_ = true;
  return true;
}

void MapCardWalk::nextPhase() {
  if (phaseOpen_) zoomDir_.close();
  phaseOpen_ = false;
  switch (phase_) {
    case Phase::Z11:
      phase_ = Phase::Z12;
      return;
    case Phase::Z12:
      phase_ = Phase::Z13;
      return;
    case Phase::Z13:
      phase_ = points_ ? Phase::Points : Phase::Done;
      return;
    case Phase::Points:
    case Phase::Done:
      phase_ = Phase::Done;
      return;
  }
}

void MapCardWalk::loadCoveredRows(uint32_t col12) {
  if (coveredCol_ == col12) return;
  coveredCol_ = col12;
  std::memset(coveredRows_, 0, sizeof(coveredRows_));
  char dirPath[48];
  snprintf(dirPath, sizeof(dirPath), "%s/base/12/%lu", rootDir_, static_cast<unsigned long>(col12));
  HalFile dir = Storage.open(dirPath);
  if (!dir) return;
  if (dir.isDirectory()) {
    for (HalFile file = dir.openNextFile(); file; file = dir.openNextFile()) {
      uint32_t row = 0;
      if (nameOf(file, ".tib", row) && row < kRows12) coveredRows_[row / 8] |= static_cast<uint8_t>(1u << (row % 8));
      file.close();
    }
  }
  dir.close();
}

MapCardWalk::Step MapCardWalk::next() {
  closeFile();
  if (phase_ == Phase::Done) return Step::Done;
  if (!phaseOpen_ && !openPhase()) {
    nextPhase();
    return phase_ == Phase::Done ? Step::Done : Step::Skipped;
  }

  if (!colOpen_) {
    colDir_ = zoomDir_.openNextFile();
    if (!colDir_) {
      nextPhase();
      return phase_ == Phase::Done ? Step::Done : Step::Skipped;
    }
    if (!colDir_.isDirectory() || !nameOf(colDir_, "", col_)) {
      colDir_.close();
      return Step::Skipped;
    }
    colOpen_ = true;
    if (phase_ == Phase::Z13) loadCoveredRows(col_ >> 1);
    return Step::Skipped;
  }

  file_ = colDir_.openNextFile();
  if (!file_) {
    colDir_.close();
    colOpen_ = false;
    return Step::Skipped;
  }
  const bool shard = phase_ == Phase::Points;
  uint32_t row = 0;
  const bool ours = !file_.isDirectory() && nameOf(file_, shard ? ".tip" : ".tib", row);
  if (!ours) return Step::Skipped;
  if (phase_ == Phase::Z13) {
    const uint32_t row12 = row >> 1;
    if (row12 < kRows12 && (coveredRows_[row12 / 8] & (1u << (row12 % 8))) != 0) return Step::Skipped;
  }
  snprintf(path_, sizeof(path_), "%s/%s/%u/%lu/%lu%s", rootDir_, shard ? "points" : "base",
           static_cast<unsigned>(zoom()), static_cast<unsigned long>(col_), static_cast<unsigned long>(row),
           shard ? ".tip" : ".tib");
  return shard ? Step::Shard : Step::Tile;
}

#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>

#include "MapNameFold.h"

// Looks for a folded query in a point shard's name pool while the pool goes by
// front to back, and remembers which stretches of it held one.
//
// Why not name by name: the pool stores a repeated name once, and every later
// record with that name points back at it. Reading names in record order jumps
// back and forth over the card -- twice the size of the file on our own mirror,
// and 4 s of an X3's 12 s search (docs/place-search.md, 2026-12-29).
//
// The pool has no separators, so this sees "ModraPezinok" and may report a
// match across the joint, or in a name nobody asked for. It never misses one:
// folding works letter by letter, so what a name contains, the pool contains.
// The caller reads the few names mayMatch() lets through and compares them
// properly.
//
// Pure and header-only, host-tested (test/map_place_search/).
class MapNamePoolScan {
 public:
  // The longest folded query this can follow. Same bound as
  // MapPlaceSearch::kMaxQueryBytes, which counts the nul.
  static constexpr size_t kMaxQuery = 48;

  // `foldedQuery` is already folded and not empty; `poolBytes` is the size of
  // the whole pool.
  void begin(const char* foldedQuery, uint32_t poolBytes) {
    queryLen_ = std::strlen(foldedQuery);
    if (queryLen_ > kMaxQuery) queryLen_ = kMaxQuery;  // a shorter query only lets more through
    std::memcpy(query_, foldedQuery, queryLen_);
    // Knuth-Morris-Pratt: how much of the query still stands after a mismatch,
    // so the pool is read once and never backed up.
    fallback_[0] = 0;
    for (size_t i = 1, k = 0; i < queryLen_; ++i) {
      while (k > 0 && query_[i] != query_[k]) k = fallback_[k - 1];
      if (query_[i] == query_[k]) ++k;
      fallback_[i] = static_cast<uint8_t>(k);
    }
    matched_ = 0;
    pendingSpace_ = false;
    carryLen_ = 0;
    any_ = false;
    std::memset(blocks_, 0, sizeof(blocks_));
    blockShift_ = 4;
    while (poolBytes != 0 && ((poolBytes - 1) >> blockShift_) >= kBlocks) ++blockShift_;
  }

  // The next bytes of the pool. `offset` is where they start in it.
  void feed(const uint8_t* bytes, size_t len, uint32_t offset) {
    for (size_t i = 0; i < len; ++i) {
      const uint32_t at = offset + static_cast<uint32_t>(i);
      if (carryLen_ == 0 && bytes[i] < 0x80) {
        codePoint(bytes[i], at);
        continue;
      }
      // A letter may be cut by the end of a read, so it is put together here.
      carry_[carryLen_++] = static_cast<char>(bytes[i]);
      lastAt_ = at;
      drain(at, /*all=*/false);
    }
  }

  // After the last bytes. A pool our writer made ends on a whole letter; one that
  // does not still has its last name followed to the end.
  void finish() { drain(lastAt_, /*all=*/true); }

  // Whether any name could match. Ask only after finish().
  bool any() const { return any_; }

  bool mayMatch(uint32_t nameOffset, size_t nameLen) const {
    if (nameLen == 0) return false;
    const uint32_t last = (nameOffset + static_cast<uint32_t>(nameLen) - 1) >> blockShift_;
    for (uint32_t block = nameOffset >> blockShift_; block <= last && block < kBlocks; ++block) {
      if ((blocks_[block / 8] & (1u << (block % 8))) != 0) return true;
    }
    return false;
  }

 private:
  static constexpr uint32_t kBlocks = 2048;

  static size_t lengthOf(char lead) {
    const auto b = static_cast<uint8_t>(lead);
    if ((b & 0xE0) == 0xC0) return 2;
    if ((b & 0xF0) == 0xE0) return 3;
    if ((b & 0xF8) == 0xF0) return 4;
    return 1;
  }

  // Takes the whole letters off the front of the carry; `all` takes the cut one
  // at the end too, which nextCodePoint() reads as a separator.
  void drain(uint32_t lastByteAt, bool all) {
    while (carryLen_ > 0 && (all || carryLen_ >= lengthOf(carry_[0]))) {
      carry_[carryLen_] = '\0';
      const char* p = carry_;
      const uint32_t cp = MapNameFold::nextCodePoint(p);
      const auto used = static_cast<size_t>(p - carry_);
      const size_t left = carryLen_ - used;
      codePoint(cp, lastByteAt - static_cast<uint32_t>(left));
      std::memmove(carry_, p, left);
      carryLen_ = left;
    }
  }

  // `at` is the last byte of the code point: a match is marked where it ends,
  // which is always inside the name that holds it.
  void codePoint(uint32_t cp, uint32_t at) {
    char piece[4];
    const size_t n = MapNameFold::foldCodePoint(cp, piece);
    if (n == 0) return;
    if (n == 1 && piece[0] == ' ') {
      pendingSpace_ = true;
      return;
    }
    if (pendingSpace_) step(' ', at);
    pendingSpace_ = false;
    for (size_t i = 0; i < n; ++i) step(piece[i], at);
  }

  void step(char c, uint32_t at) {
    if (queryLen_ == 0) return;
    while (matched_ > 0 && query_[matched_] != c) matched_ = fallback_[matched_ - 1];
    if (query_[matched_] == c) ++matched_;
    if (matched_ < queryLen_) return;
    matched_ = fallback_[matched_ - 1];
    any_ = true;
    const uint32_t block = at >> blockShift_;
    if (block < kBlocks) blocks_[block / 8] |= static_cast<uint8_t>(1u << (block % 8));
  }

  char query_[kMaxQuery] = {};
  uint8_t fallback_[kMaxQuery] = {};
  size_t queryLen_ = 0;
  size_t matched_ = 0;
  bool pendingSpace_ = false;
  bool any_ = false;
  char carry_[5] = {};
  size_t carryLen_ = 0;
  uint32_t lastAt_ = 0;
  // One bit per stretch of the pool, so a query that hits everywhere still
  // needs no more room than one that hits once.
  uint32_t blockShift_ = 4;
  uint8_t blocks_[kBlocks / 8] = {};
};

#pragma once

#include <cstdint>

// How long the radio stays up after a jump to a found place.
//
// The place is often outside the maps on the card, and it is shown in Observe,
// where MapActivity takes the radio down because nothing on that screen needs it
// (docs/ble-advertising.md). Here something does: the tiles of the place, and then
// the points around it. So the jump begins one of these, and the radio stays until
// they came or the phone has had its chance.
//
// It only decides when to stop. Asking, receiving and drawing are the map's
// ordinary autosync. No hardware and no clock in here, host-tested
// (test/map_place_fetch/).
class MapPlaceFetch {
 public:
  // Silence that ends it. Long enough for a tile the server has yet to build: the
  // phone's first `skip` queues the build, and the device asks again 90 s and then
  // 180 s later (MissingTilesStore::refusalDelayMs()). The third wait, 6 minutes,
  // is past this, so a place that will never have a map ends it too. A map screen
  // with the radio up does not sleep, so without a bound a forgotten device would
  // run its battery down looking at hatch.
  static constexpr uint32_t kQuietMs = 4u * 60u * 1000u;
  // The points are extra, on a map that is already there.
  static constexpr uint32_t kPointsQuietMs = 45u * 1000u;

  enum class Step : uint8_t {
    Wait,       // nothing to do, active or not
    AskPoints,  // the tiles are all here: call pointsAsked(), or end()
    Over,       // it has just ended
  };

  struct Now {
    uint32_t ms = 0;
    bool missing = false;  // the frame on the panel lacks a tile
    bool busy = false;     // a transfer is running or an ask is unanswered
    uint32_t bytes = 0;    // received since the screen opened
    uint32_t files = 0;    // landed since the screen opened
  };

  void begin(uint32_t ms, uint32_t bytes) {
    phase_ = Phase::Tiles;
    quietSinceMs_ = ms;
    bytes_ = bytes;
    pointsLanded_ = false;
  }
  void end() { phase_ = Phase::Off; }
  bool active() const { return phase_ != Phase::Off; }

  // The phone answered with a no: this tile or shard is not to be had now. That is
  // a phone that works, so it counts as a sign of life. An ask that nobody answers
  // must not: the device repeats it every minute, for ever.
  void refused(uint32_t ms) {
    quietSinceMs_ = ms;
    if (phase_ == Phase::Points && shardsLeft_ > 0) --shardsLeft_;
  }

  void pointsAsked(uint32_t ms, uint32_t shards, uint32_t files) {
    phase_ = Phase::Points;
    quietSinceMs_ = ms;
    shardsLeft_ = shards;
    files_ = files;
  }
  // Whether the points brought anything the panel does not show yet. Good after Over.
  bool pointsLanded() const { return pointsLanded_; }

  Step step(const Now& now) {
    if (phase_ == Phase::Off) return Step::Wait;
    if (now.bytes != bytes_) {
      bytes_ = now.bytes;
      quietSinceMs_ = now.ms;
    }
    if (phase_ == Phase::Points) {
      while (files_ != now.files) {
        ++files_;
        pointsLanded_ = true;
        if (shardsLeft_ > 0) --shardsLeft_;
      }
    }
    if (now.busy) return Step::Wait;
    const bool pointsDone = phase_ == Phase::Points && shardsLeft_ == 0;
    const uint32_t bound = phase_ == Phase::Points ? kPointsQuietMs : kQuietMs;
    if (pointsDone || now.ms - quietSinceMs_ >= bound) {
      phase_ = Phase::Off;
      return Step::Over;
    }
    return phase_ == Phase::Tiles && !now.missing ? Step::AskPoints : Step::Wait;
  }

 private:
  enum class Phase : uint8_t { Off, Tiles, Points };

  Phase phase_ = Phase::Off;
  bool pointsLanded_ = false;
  uint32_t quietSinceMs_ = 0;
  uint32_t bytes_ = 0;
  uint32_t files_ = 0;
  uint32_t shardsLeft_ = 0;
};

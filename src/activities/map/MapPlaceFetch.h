#pragma once

#include <cstdint>

// How long the radio stays up for the map of a found place: after the jump, and
// again when the rider zooms or pans there onto ground the card does not hold.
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
  // The whole of one begin(), whatever the phone does. Silence alone is no bound: a tile that
  // arrives and does not open is sent again every minute (docs/missing-tiles.md),
  // and so is one whose link drops half way. A dense screen is some nine tiles of
  // 400 kB, 8 minutes at 8 kB/s.
  static constexpr uint32_t kTotalMs = 20u * 60u * 1000u;

  enum class Step : uint8_t {
    Wait,       // nothing to do, active or not
    AskPoints,  // the tiles are all here and shards are absent: call pointsAsked()
    Over,       // it has just ended
  };

  struct Now {
    uint32_t ms = 0;
    bool missing = false;       // the frame on the panel lacks a tile
    bool busy = false;          // a transfer is running or an ask is unanswered
    uint32_t bytes = 0;         // received since the screen opened
    uint32_t absentShards = 0;  // of the place's point shards, 0 when none are wanted
  };

  void begin(uint32_t ms, uint32_t bytes) {
    phase_ = Phase::Tiles;
    judged_ = false;
    pointsLanded_ = false;
    beganMs_ = ms;
    quietSinceMs_ = ms;
    bytes_ = bytes;
  }
  void end() { phase_ = Phase::Off; }
  bool active() const { return phase_ != Phase::Off; }
  bool waitingForPoints() const { return phase_ == Phase::Points; }
  uint32_t beganMs() const { return beganMs_; }
  // Whether step() has seen the place's own frame and found something to wait for.
  bool judged() const { return judged_; }

  // The phone answered with a no: this tile is not to be had now. That is a phone
  // that works, so it counts as a sign of life. An ask that nobody answers must
  // not: the device repeats it every minute, for ever.
  void refused(uint32_t ms) { quietSinceMs_ = ms; }
  void shardRefused(uint32_t ms) {
    quietSinceMs_ = ms;
    if (phase_ == Phase::Points) ++refusedShards_;
  }

  void pointsAsked(uint32_t ms, uint32_t absentShards) {
    phase_ = Phase::Points;
    quietSinceMs_ = ms;
    absentAtAsk_ = absentShards;
    refusedShards_ = 0;
  }
  // Whether the points brought anything the panel does not show yet. Good after Over.
  bool pointsLanded() const { return pointsLanded_; }

  Step step(const Now& now) {
    if (phase_ == Phase::Off) return Step::Wait;
    judged_ = true;
    if (now.bytes != bytes_) {
      bytes_ = now.bytes;
      quietSinceMs_ = now.ms;
    }
    // By what is on the card and not by files that landed: the phone may be sending
    // tiles for another reason in the middle of this.
    if (phase_ == Phase::Points && now.absentShards < absentAtAsk_) pointsLanded_ = true;
    if (now.ms - beganMs_ >= kTotalMs) return over();
    if (now.busy) return Step::Wait;
    if (phase_ == Phase::Points) {
      const bool answered = now.absentShards <= refusedShards_;
      return answered || now.ms - quietSinceMs_ >= kPointsQuietMs ? over() : Step::Wait;
    }
    if (now.ms - quietSinceMs_ >= kQuietMs) return over();
    if (now.missing) return Step::Wait;
    return now.absentShards == 0 ? over() : Step::AskPoints;
  }

 private:
  enum class Phase : uint8_t { Off, Tiles, Points };

  Step over() {
    phase_ = Phase::Off;
    return Step::Over;
  }

  Phase phase_ = Phase::Off;
  bool judged_ = false;
  bool pointsLanded_ = false;
  uint32_t beganMs_ = 0;
  uint32_t quietSinceMs_ = 0;
  uint32_t bytes_ = 0;
  uint32_t absentAtAsk_ = 0;
  uint32_t refusedShards_ = 0;
};

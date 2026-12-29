#include "MapCommandConsole.h"

// Header-only and dependency-free (atomic/cstddef/cstdint, no NimBLE), which is
// why a host-tested translation unit may include it: the chunk-payload formula
// has to be the same one the radio reports.
#include <cstdio>
#include <cstring>

#include "BlePositionServer.h"
#include "MapPointShards.h"
#include "MapProjection.h"

namespace {

// Widest reply is a `missing` entry with every field at its type's maximum:
// "INFO missing_255_4294967295_4294967295=4294967295" is 49 characters plus
// the terminator. Real values are far shorter (z <= 13, col/row < 2^13), but
// a silently truncated tile coordinate would send the laptop tool after the
// wrong tile, so the buffer is sized for the type and not for the data.
constexpr size_t kReplyBuf = 64;

// int32 scaled by 1e7 back to plain decimal degrees. Integer only -- the
// device has no FPU, and a printf("%f") on a soft-float double is both slow
// and a chunk of flash nothing else here needs.
void formatE7(int32_t value, char* buf, size_t bufLen) {
  const bool negative = value < 0;
  const uint32_t magnitude =
      negative ? static_cast<uint32_t>(-static_cast<int64_t>(value)) : static_cast<uint32_t>(value);
  snprintf(buf, bufLen, "%s%lu.%07lu", negative ? "-" : "", static_cast<unsigned long>(magnitude / 10000000u),
           static_cast<unsigned long>(magnitude % 10000000u));
}

}  // namespace

MapLineAssembler::Result MapLineAssembler::feed(char c) {
  if (c == '\n' || c == '\r') {
    if (discarding_) {
      discarding_ = false;
      len_ = 0;
      lineLen_ = 0;
      buf_[0] = '\0';
      return Result::Overflow;
    }
    buf_[len_] = '\0';
    lineLen_ = len_;
    len_ = 0;
    return Result::Line;
  }

  if (discarding_) return Result::Pending;

  if (len_ >= kMaxLine) {
    // Too long. Drop what we have and swallow the rest of this line: a
    // truncated command is worse than no command, because it can parse.
    discarding_ = true;
    len_ = 0;
    return Result::Pending;
  }

  buf_[len_++] = c;
  return Result::Pending;
}

void MapLineAssembler::reset() {
  len_ = 0;
  lineLen_ = 0;
  discarding_ = false;
  buf_[0] = '\0';
}

bool MapConsoleState::execute(const MapCommand& cmd, IMapReplyWriter& out) {
  char line[kReplyBuf];

  switch (cmd.type) {
    case MapCommandType::Empty:
      // A blank line is not an error and is not a command. Answering it
      // would desynchronise a sender that reads one reply per command.
      return false;

    case MapCommandType::Error:
      snprintf(line, sizeof(line), "ERR %s", mapCommandErrorText(cmd.error));
      out.reply(line);
      return false;

    case MapCommandType::Pos:
      hasPosition_ = true;
      latE7_ = cmd.latE7;
      lonE7_ = cmd.lonE7;
      // A real fix off the wire, not a persisted stand-in -- `info` may
      // reveal it again (see positionIsFromPersistedFix_'s doc).
      positionIsFromPersistedFix_ = false;
      if (cmd.hasHeading) heading_ = cmd.heading;
      if (cmd.hasSpeed) speedKmh_ = cmd.speedKmh;
      if (cmd.hasAccuracy) {
        accuracyM_ = cmd.accuracyM;
        hasAccuracy_ = true;
      }
      if (cmd.hasDirQuality) {
        dirQuality_ = cmd.dirQuality;
        hasDirQuality_ = true;
      }
      if (cmd.hasAltitude) {
        altitudeM_ = cmd.altitudeM;
        hasAltitude_ = true;
      }
      ++seq_;
      out.reply("OK");
      return true;

    case MapCommandType::Heading:
      heading_ = cmd.heading;
      ++seq_;
      out.reply("OK");
      return true;

    case MapCommandType::Redraw:
      ++seq_;
      out.reply("OK");
      return true;

    case MapCommandType::Info:
      writeInfo(out);
      out.reply("OK");
      return false;

    case MapCommandType::Stats:
      writeStats(out);
      out.reply("OK");
      return false;

    case MapCommandType::Tiles:
      writeTiles(out);
      out.reply("OK");
      return false;

    case MapCommandType::Missing:
      writeMissing(cmd.missingOffset, out);
      out.reply("OK");
      return false;

    case MapCommandType::Skip: {
      // A point shard, not a tile: same wire word reused at z10
      // (MapPointShards::kShardZoom), routed away from the tile tally and
      // skipObserver_ entirely. Those exist to count *tiles* -- neither
      // TileSyncActivity's nor MapActivity's tile-skip handler checks `z`,
      // so a z10 skip landing there would be recorded into
      // MissingTilesStore/autoSyncPending_ as a skipped z10 tile (code
      // review, 2026-09-13; there is no z10 tile today, but nothing enforces
      // that).
      if (cmd.skipZ == MapPointShards::kShardZoom) {
        if (pointSkipObserver_ != nullptr) {
          pointSkipObserver_->onPointShardSkipped(cmd.skipCol, cmd.skipRow, cmd.skipReason);
        }
        out.reply("OK");
        return false;
      }
      // A tile the device already holds and had asked about: the replacement
      // the phone promised did not arrive, so the entry goes back to pending
      // rather than staying settled on a copy known to be out of date
      // (HeldTilesStore::rearm). Does nothing for a tile that was merely
      // missing -- those are not in this store at all.
      //
      // Reason-blind on purpose. Every reason word means the same thing here:
      // no new bytes landed. Keying on the word would make this half depend on
      // the phone's vocabulary, which the device cannot verify and which grows
      // (`nosource`, `refused`, `fmt<N>`, `offline`, `oldcopy`).
      if (heldTiles_ != nullptr) heldTiles_->rearm(cmd.skipZ, cmd.skipCol, cmd.skipRow);

      // Counted, not acted on: the tile is still missing, so it stays on the
      // store's list. This only stops the fetch screen waiting for it.
      ++skips_.count;
      skips_.z = cmd.skipZ;
      skips_.col = cmd.skipCol;
      skips_.row = cmd.skipRow;
      // memcpy of a fixed field, not strncpy: both sides are the same array
      // size and the parser already nul-terminated it.
      memcpy(skips_.reason, cmd.skipReason, sizeof(skips_.reason));
      // Before the reply, so a screen that redraws on this has the tally and
      // the row state agreeing by the time the phone hears `OK`.
      if (skipObserver_ != nullptr) skipObserver_->onTileSkipped(cmd.skipZ, cmd.skipCol, cmd.skipRow);

      char line[kReplyBuf];
      snprintf(line, sizeof(line), "INFO skipped=%lu", static_cast<unsigned long>(skips_.count));
      out.reply(line);
      out.reply("OK");
      return false;
    }

    case MapCommandType::Have:
      writeHave(out);
      out.reply("OK");
      return false;

    case MapCommandType::Stale:
      // Recorded by whoever asked, not here: this half owns no list. Answered
      // with a bare OK -- the phone sends one of these per differing tile and a
      // per-line INFO would double the indications for nothing.
      if (staleObserver_ != nullptr) staleObserver_->onTileStale(cmd.skipZ, cmd.skipCol, cmd.skipRow);
      out.reply("OK");
      return false;

    case MapCommandType::Checked:
      // Settle the listing here rather than in each screen: both the map and
      // the sync screen ask from the same store, and a drain that only one of
      // them performed would have the other re-ask tiles already answered for.
      if (heldTiles_ != nullptr) {
        if (cmd.checkedKnown) {
          heldTiles_->markAskedChecked();
        } else {
          // `checked unknown` -- the phone could not read the index and is
          // claiming nothing. The entries go back to pending, because treating
          // this as a clean bill of health is precisely the bug the distinction
          // exists to prevent.
          heldTiles_->clearAsked();
        }
      }
      if (staleObserver_ != nullptr) staleObserver_->onCheckFinished(cmd.checkedKnown, cmd.checkedCount);
      out.reply("OK");
      return false;

    case MapCommandType::Push: {
      if (pushObserver_ == nullptr) {
        // Same distinction `fake=unavailable` and `pins=unavailable` make: a
        // screen that cannot count a batch must not answer like one that
        // counted it. The map screen is exactly this case, and it is the one
        // the phone must not push a long batch over at all -- `info`'s
        // `screen=` line is how it finds that out first.
        out.reply("INFO push=unavailable");
        out.reply("OK");
        return false;
      }
      // Before the reply, so the screen has the batch on its books by the time
      // the phone hears `OK` and starts sending. The observer only flags work;
      // it must not paint here (IMapPushObserver).
      pushObserver_->onPushAnnounced(cmd.pushCount);
      out.reply("OK");
      // No redraw flag: this returns to whichever channel is draining the
      // console, and the redraw belongs to the screen that took the
      // announcement, on its own loop().
      return false;
    }

    case MapCommandType::Fake: {
      if (fakeSink_ == nullptr) {
        // Distinct from seeding zero, and for the same reason
        // `missing=unavailable` is: a host must not read "the device has no
        // room for fakes" out of a screen that simply cannot seed them.
        out.reply("INFO fake=unavailable");
        out.reply("OK");
        return false;
      }
      uint16_t seededMissing = 0;
      uint16_t seededHeld = 0;
      fakeSink_->seedFakeTiles(cmd.fakeMissing, cmd.fakeHeld, seededMissing, seededHeld);
      char line[kReplyBuf];
      snprintf(line, sizeof(line), "INFO fake_missing=%u", static_cast<unsigned>(seededMissing));
      out.reply(line);
      snprintf(line, sizeof(line), "INFO fake_held=%u", static_cast<unsigned>(seededHeld));
      out.reply(line);
      out.reply("OK");
      // No redraw: a synthetic missing-list entry does not hatch anything. The
      // map hatches what MapTileSource could not open, which is a fact about
      // the card, and this command deliberately does not touch that. The grid
      // that changed is on the tile sync screen.
      return false;
    }

    case MapCommandType::Points:
      writePoints(out);
      out.reply("OK");
      return false;

    case MapCommandType::Gone:
      if (goneObserver_ == nullptr) {
        out.reply("INFO gone=unavailable");
        out.reply("OK");
        return false;
      }
      // Before the reply, same rule pushObserver_/skipObserver_ follow: the
      // phone must not hear OK before the delete is at least underway.
      goneObserver_->onPointShardGone(cmd.skipCol, cmd.skipRow);
      // Write-only, same shape as `push`: it reveals no position, route or
      // stored data, so it answers nothing but OK.
      out.reply("OK");
      return false;

    case MapCommandType::Pin:
      return executePin(cmd, out);

#if defined(ENABLE_GROUP_CMD) && ENABLE_GROUP_CMD
    case MapCommandType::Group:
      return executeGroup(cmd, out);
#endif

    case MapCommandType::Zoom:
      // The parser already rejected anything outside 0-4, so the ladder is
      // never indexed off its end from here.
      zoomStep_ = cmd.zoom;
      ++seq_;
      out.reply("OK");
      return true;

    case MapCommandType::Marker:
      markerStep_ = cmd.marker;
      ++seq_;
      out.reply("OK");
      return true;

    case MapCommandType::Mode:
      mode_ = cmd.mode;
      ++seq_;
      out.reply("OK");
      // The caller is expected to push the new mode's *stored* ladder steps
      // back through setLadders() before reporting anything -- switching mode
      // restores that mode's steps, it does not carry the old ones across.
      return true;
  }

  return false;
}

bool MapConsoleState::executePin(const MapCommand& cmd, IMapReplyWriter& out) {
  if (pins_ == nullptr) {
    // Distinct from "no pins", exactly like `missing=unavailable`: a host must
    // not read "the rider has saved nothing" out of a screen that cannot answer.
    out.reply("INFO pins=unavailable");
    out.reply("OK");
    return false;
  }

  char line[kReplyBuf];
  switch (cmd.pinVerb) {
    case MapPinVerb::Set:
      // The source writes the history first and only then moves the active pins,
      // so a false here means nothing changed anywhere.
      if (!pins_->pinSet(std::string_view(cmd.pinKey), cmd.latE7, cmd.lonE7, cmd.pinUtc)) {
        out.reply("ERR pin_write");
        return false;
      }
      snprintf(line, sizeof(line), "INFO pin_set=%s", cmd.pinKey);
      out.reply(line);
      out.reply("OK");
      // The pin has to be drawn, and it is drawn in the map's own pass -- so this
      // is a redraw, unlike every other command that only reports.
      ++seq_;
      return true;

    case MapPinVerb::Del:
      if (!pins_->pinDelete(std::string_view(cmd.pinKey))) {
        // One reason for both a missing pin and a refused write, deliberately:
        // the caller's next move is the same either way, and `pin list` says
        // which of the two it was.
        out.reply("ERR pin_write");
        return false;
      }
      snprintf(line, sizeof(line), "INFO pin_del=%s", cmd.pinKey);
      out.reply(line);
      out.reply("OK");
      ++seq_;
      return true;

    case MapPinVerb::List:
      writePinList(out);
      out.reply("OK");
      return false;

    case MapPinVerb::Log:
      writePinLog(cmd.pinLogOffset, out);
      out.reply("OK");
      return false;
  }
  return false;
}

void MapConsoleState::writePinList(IMapReplyWriter& out) const {
  // Wider than kReplyBuf, for the same reason writePinLog's buffer is: a key, two
  // signed coordinates, a timestamp and an id at their widest are 67 characters,
  // and a truncated coordinate in a pin listing points at the wrong place.
  char line[96];
  char lat[24];
  char lon[24];

  const size_t total = pins_->pinCount();
  snprintf(line, sizeof(line), "INFO pins_total=%lu", static_cast<unsigned long>(total));
  out.reply(line);

  // Bounded by the catalogue (PinStore::kSlotCount), so no paging: the whole
  // active set is at most fourteen lines, which is inside what `info` already
  // sends in one command.
  for (size_t i = 0; i < total; ++i) {
    const PinEntry entry = pins_->pinAt(i);
    formatE7(entry.latE7, lat, sizeof(lat));
    formatE7(entry.lonE7, lon, sizeof(lon));
    snprintf(line, sizeof(line), "INFO pin_%s=%s,%s,%lu,%lu", entry.key, lat, lon,
             static_cast<unsigned long>(entry.utc), static_cast<unsigned long>(entry.id));
    out.reply(line);
  }
}

namespace {

// Formats each record of a `pin log` page as it is streamed off the card, so a
// page costs one record on the stack rather than an array of them.
class PinLogReplyVisitor : public IPinLogVisitor {
 public:
  explicit PinLogReplyVisitor(IMapReplyWriter& out) : out_(out) {}

  void onPinLogRecord(const PinRecord& rec) override {
    char lat[24] = {};
    char lon[24] = {};
    if (rec.hasPos) {
      formatE7(rec.latE7, lat, sizeof(lat));
      formatE7(rec.lonE7, lon, sizeof(lon));
    }
    // Wider than kReplyBuf: a history line carries an op, a key, two coordinates
    // and a timestamp, and a truncated coordinate in a recovery listing would
    // send a rider to the wrong place. Still well inside the Resource Protocol's
    // 256-byte cap on a frame's locals.
    char line[112];
    snprintf(line, sizeof(line), "INFO pinlog_%lu=%s,%s,%s,%s,%lu", static_cast<unsigned long>(rec.seq),
             pinOpText(rec.op), rec.key, lat, lon, static_cast<unsigned long>(rec.utc));
    out_.reply(line);
  }

 private:
  IMapReplyWriter& out_;
};

}  // namespace

void MapConsoleState::writePinLog(uint16_t offset, IMapReplyWriter& out) {
  char line[kReplyBuf];
  PinLogReplyVisitor visitor(out);

  // Totals before entries, the same order `missing` answers in -- a reader that
  // knows both keys can size its progress before the lines arrive. Asking for
  // zero records is how the total is fetched without them (IMapPinsSource).
  const uint32_t total = pins_->pinLogPage(offset, 0, visitor);
  snprintf(line, sizeof(line), "INFO pinlog_total=%lu", static_cast<unsigned long>(total));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO pinlog_offset=%u", static_cast<unsigned>(offset));
  out.reply(line);

  // Newest first, so offset 0 is the last thing the rider did -- which is what a
  // recovery ("I deleted the wrong camp") needs to see first.
  pins_->pinLogPage(offset, kPinLogPageSize, visitor);

  // Where the next command starts, or `done` -- the reader never does the
  // arithmetic, so it cannot get it wrong (same contract as `missing_next`).
  const uint32_t next = static_cast<uint32_t>(offset) + kPinLogPageSize;
  if (next < total) {
    snprintf(line, sizeof(line), "INFO pinlog_next=%lu", static_cast<unsigned long>(next));
  } else {
    snprintf(line, sizeof(line), "INFO pinlog_next=done");
  }
  out.reply(line);
}

void MapConsoleState::writeInfo(IMapReplyWriter& out) const {
  char line[kReplyBuf];
  char number[24];

  snprintf(line, sizeof(line), "INFO pos=%d", hasPosition_ ? 1 : 0);
  out.reply(line);

  // Withheld for a persisted-fix seed (TileSyncActivity's askAboutPoints()):
  // that position is the rider's home, not something on their screen right
  // now, and this channel is unauthenticated (positionIsFromPersistedFix_'s
  // doc). `pos=` above still says a position is set, which is what
  // pointShardRange() needs to be believed; the coordinate itself is not
  // this reply's to give out.
  if (!positionIsFromPersistedFix_) {
    formatE7(latE7_, number, sizeof(number));
    snprintf(line, sizeof(line), "INFO lat=%s", number);
    out.reply(line);

    formatE7(lonE7_, number, sizeof(number));
    snprintf(line, sizeof(line), "INFO lon=%s", number);
    out.reply(line);
  }

  snprintf(line, sizeof(line), "INFO heading=%u", static_cast<unsigned>(heading_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO speed_kmh=%u", static_cast<unsigned>(speedKmh_));
  out.reply(line);

  if (hasAccuracy_) {
    snprintf(line, sizeof(line), "INFO acc_m=%u", static_cast<unsigned>(accuracyM_));
    out.reply(line);
  }
  if (hasDirQuality_) {
    snprintf(line, sizeof(line), "INFO dirq=%u", static_cast<unsigned>(dirQuality_));
    out.reply(line);
  }
  if (hasAltitude_) {
    snprintf(line, sizeof(line), "INFO alt_m=%d", static_cast<int>(altitudeM_));
  } else {
    snprintf(line, sizeof(line), "INFO alt_m=unset");
  }
  out.reply(line);

  snprintf(line, sizeof(line), "INFO seq=%lu", static_cast<unsigned long>(seq_));
  out.reply(line);

  // zoom/lod/mpp used to answer `unimplemented` -- there was nothing to
  // read before the merge with P4 gave the console a real viewport to ask
  // about. The key names are unchanged, only the values are now real; a
  // script grepping for these keys does not break.
  snprintf(line, sizeof(line), "INFO zoom=%u", static_cast<unsigned>(zoomStep_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO lod=%u", static_cast<unsigned>(lod_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO mpp=%.1f", mpp_);
  out.reply(line);

  // marker and mode were the last two `unimplemented` values. Same keys, real
  // values now: the marker-height ladder step and the travel mode whose class
  // mask is filtering the drawing.
  snprintf(line, sizeof(line), "INFO marker=%u", static_cast<unsigned>(markerStep_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO mode=%s", mapRideModeName(mode_));
  out.reply(line);

  // New keys, not previously in the grammar's `unimplemented` set: what the
  // last viewport reset actually loaded. Zero before the first reset.
  snprintf(line, sizeof(line), "INFO tiles_ok=%lu", static_cast<unsigned long>(tilesOk_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO tiles_missing=%lu", static_cast<unsigned long>(tilesMissing_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO ways=%lu", static_cast<unsigned long>(ways_));
  out.reply(line);

  // The mode filter's own evidence: the same coordinate in two modes reads
  // the same tiles and drops a different number of ways here.
  snprintf(line, sizeof(line), "INFO ways_filtered=%lu", static_cast<unsigned long>(waysFiltered_));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO bytes=%lu", static_cast<unsigned long>(bytesRead_));
  out.reply(line);

  // Which screen is up. The phone needs it before a long batch: both screens
  // run the same BLE server and the same console, and a batch over the map
  // screen dies -- its post-arrival redraw fires on a settle timer with no
  // check on whether bytes are moving, and the link does not recover
  // (../../../docs/ble-map-transfer-protocol.md, "The hard half").
  if (screenName_ != nullptr) {
    snprintf(line, sizeof(line), "INFO screen=%s", screenName_);
    out.reply(line);
  }

  // Which .tib version this build reads. A supplier of tiles needs it before it
  // pushes anything -- a tile built to another version passes CRC and is then
  // refused on open (MapTileReader::kFormatVersion).
  if (tileFormatVersion_ != 0) {
    snprintf(line, sizeof(line), "INFO tile_fmt=%u", static_cast<unsigned>(tileFormatVersion_));
    out.reply(line);
  }

  // Which panel this board draws on, so the phone builds wallet assets for it
  // at import (T-185). The numbers are what the board's own header check
  // compares; the name is only a label. Same field as the wrong-panel refusal,
  // and nothing else may join it -- this reply is unauthenticated.
  if (panelField_[0] != '\0') {
    snprintf(line, sizeof(line), "INFO panel=%s", panelField_);
    out.reply(line);
  }

  // The link's real ATT MTU and what it leaves for a file chunk. The phone side
  // cannot see this from its end, and it decides the whole transfer speed.
  if (linkMtuProvider_ != nullptr) {
    const uint16_t mtu = linkMtuProvider_();
    if (mtu != 0) {
      snprintf(line, sizeof(line), "INFO mtu=%u", static_cast<unsigned>(mtu));
      out.reply(line);
      // freeink::bleMaxChunkPayload, not `mtu - 8`: a pre-trip sender reads
      // `info` as its whole briefing, so this number is acted on (BUG-103).
      snprintf(line, sizeof(line), "INFO chunk_payload=%u", static_cast<unsigned>(freeink::bleMaxChunkPayload(mtu)));
      out.reply(line);
    }
  }

  if (linkIntervalProvider_ != nullptr) {
    const uint16_t ms = linkIntervalProvider_();
    if (ms != 0) {
      snprintf(line, sizeof(line), "INFO conn_interval_ms=%u", static_cast<unsigned>(ms));
      out.reply(line);
    }
  }

  if (freeHeapProvider_ != nullptr) {
    snprintf(line, sizeof(line), "INFO heap=%lu", static_cast<unsigned long>(freeHeapProvider_()));
    out.reply(line);
  }
}

void MapConsoleState::writeStats(IMapReplyWriter& out) const {
  if (powerStatsProvider_ == nullptr) {
    out.reply("INFO stats=unavailable");
    return;
  }

  MapPowerStats s;
  if (!powerStatsProvider_(s)) {
    // "cannot answer" must never read as "answered with zeroes" -- a zeroed
    // battery is a flat battery, and a log full of those would be worse than a
    // log with a gap in it. Same reasoning as `tiles=none` and `checked
    // unknown`.
    out.reply("INFO stats=unavailable");
    return;
  }

  char line[kReplyBuf];

  // Millivolts first: it is the number a measurement run actually differences.
  // The percentage is here for a human reading the log, not for the maths --
  // one percent of this cell is about twenty minutes of riding
  // (HalPowerManager::getBatteryMillivolts).
  snprintf(line, sizeof(line), "INFO batt_mv=%u", static_cast<unsigned>(s.batteryMv));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO batt_pct=%u", static_cast<unsigned>(s.batteryPct));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO uptime_s=%lu", static_cast<unsigned long>(s.uptimeS));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO cpu_mhz=%u", static_cast<unsigned>(s.cpuMhz));
  out.reply(line);
  // The two clock buckets are the point of the whole command on a ride: the map
  // screen pins the CPU at full speed for as long as BLE is up
  // (docs/optimization/07-power-and-lifecycle.md), so throttled_ms is expected
  // to be 0 and a non-zero one would mean that reading of the code is wrong.
  snprintf(line, sizeof(line), "INFO full_clock_ms=%lu", static_cast<unsigned long>(s.fullClockMs));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO throttled_ms=%lu", static_cast<unsigned long>(s.throttledMs));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO loops=%lu", static_cast<unsigned long>(s.loopIters));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO loop_busy_ms=%lu", static_cast<unsigned long>(s.loopBusyMs));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO loop_max_ms=%lu", static_cast<unsigned long>(s.loopMaxMs));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO ref_full=%lu", static_cast<unsigned long>(s.refreshFull));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO ref_half=%lu", static_cast<unsigned long>(s.refreshHalf));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO ref_fast=%lu", static_cast<unsigned long>(s.refreshFast));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO ref_window=%lu", static_cast<unsigned long>(s.refreshWindow));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO panel_busy_ms=%lu", static_cast<unsigned long>(s.panelBusyMs));
  out.reply(line);

  snprintf(line, sizeof(line), "INFO heap=%lu", static_cast<unsigned long>(s.freeHeap));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO min_heap=%lu", static_cast<unsigned long>(s.minFreeHeap));
  out.reply(line);

  // 0 dBm is not a real reading, so it means nothing is connected -- omitted
  // rather than printed, exactly like the MTU line in `info`.
  if (s.rssiDbm != 0) {
    snprintf(line, sizeof(line), "INFO rssi_dbm=%d", static_cast<int>(s.rssiDbm));
    out.reply(line);
  }
}

void MapConsoleState::writeTiles(IMapReplyWriter& out) const {
  if (!tileRange_.valid) {
    // Nothing to report before the first viewport reset -- no BLE fix or
    // pos/heading/redraw command has landed yet.
    out.reply("INFO tiles=none");
    return;
  }

  char line[kReplyBuf];
  const uint32_t rowSpan = tileRange_.row1 - tileRange_.row0 + 1;
  const uint32_t count = (tileRange_.col1 - tileRange_.col0 + 1) * rowSpan;
  // Same 32-tile cap as MapTileSource::unavailableMask() -- one bit per
  // index, and the range is never wider than that (MapViewport::kMaxTiles).
  for (uint32_t index = 0; index < count && index < 32; ++index) {
    const uint32_t col = tileRange_.col0 + index / rowSpan;
    const uint32_t row = tileRange_.row0 + index % rowSpan;
    const bool missing = (tileRange_.unavailableMask & (1u << index)) != 0;
    // Three states, not two. A stale tile is on the card and opens fine, so
    // calling it `missing` would be a lie the log could not later explain --
    // and the supplier needs to tell them apart anyway: a stale tile is fetched
    // with the content id the index promised, a missing one with no such
    // expectation (../../docs/ble-map-transfer-protocol.md).
    const char* state = "ok";
    if (missing) {
      state = "missing";
    } else if (staleTiles_ != nullptr && staleTiles_->contains(tileRange_.z, col, row)) {
      state = "stale";
    }
    snprintf(line, sizeof(line), "INFO tile_%u_%u_%u=%s", static_cast<unsigned>(tileRange_.z),
             static_cast<unsigned>(col), static_cast<unsigned>(row), state);
    out.reply(line);
  }
}

bool MapConsoleState::pointShardRange(MapPointShards::Range& outRange) const {
  if (!hasPosition_ && !hasPointsCentre_) return false;
  const int32_t latE7 = hasPointsCentre_ ? pointsCentreLatE7_ : latE7_;
  const int32_t lonE7 = hasPointsCentre_ ? pointsCentreLonE7_ : lonE7_;
  double mercX = 0.0;
  double mercY = 0.0;
  MapProjection::lonLatToMerc(latE7 / 1e7, lonE7 / 1e7, mercX, mercY);
  outRange = MapPointShards::rangeForRadius(mercX, mercY, MapPointShards::kSearchRadiusM);
  return true;
}

void MapConsoleState::writePoints(IMapReplyWriter& out) const {
  if (pointShards_ == nullptr) {
    // Not wired -- same distinction `missing=unavailable` makes: a build that
    // never connected a source must not read as a device with zero shards.
    out.reply("INFO points=unavailable");
    return;
  }
  MapPointShards::Range range;
  if (!pointShardRange(range)) {
    // The shard range is centred on the rider; with no fix there is nothing
    // to centre it on, the same refusal the Nearby menu gives
    // (nearby-menu.md, "With no clever reordering"). Named as its own state
    // rather than folded into a `point_total=0` reply on principle, the same
    // way `tiles=none` is kept apart from an empty viewport -- though for
    // this range specifically, `rangeForRadius()`'s bbox always spans at
    // least one shard, so `point_total=0` cannot actually happen today
    // (verified in code review, 2026-09-13).
    out.reply("INFO points=no_position");
    return;
  }

  // Every other listing in this file caps its output (writeTiles() at 32,
  // writeMissing()/writeHave()/writePinList() by their stores' own page
  // sizes) -- this one did not. The ≤9 shape is arithmetic
  // (MapPointShards.h: a 50 km search bbox against a 39.135 km z10 shard
  // spans at most 3x3), asserted in exactly one test for one coordinate, and
  // MapPointShards.h itself warns that changing kSearchRadiusM or
  // kShardZoom independently breaks it "quietly". Clamped here so that kind
  // of change fails loud on this screen instead: an unbounded reply is one
  // BLE indication per shard, each blocking on the peer's ATT confirm on
  // this activity task -- the same button freeze HeldTilesStore::
  // kMaxPerListing exists to prevent (code review, 2026-09-13).
  static constexpr uint32_t kMaxPointShardsPerListing = 9;
  const uint32_t total = range.count();
  const uint32_t capped = total < kMaxPointShardsPerListing ? total : kMaxPointShardsPerListing;

  char line[kReplyBuf];
  snprintf(line, sizeof(line), "INFO point_total=%lu", static_cast<unsigned long>(capped));
  out.reply(line);

  // Same col-outer, row-inner order MapPointQuery::walk() opens shards in --
  // no protocol reason to match it, but a log line from either side then reads
  // in the same sequence.
  uint32_t sent = 0;
  for (uint32_t col = range.col0; col <= range.col1 && sent < kMaxPointShardsPerListing; ++col) {
    for (uint32_t row = range.row0; row <= range.row1 && sent < kMaxPointShardsPerListing; ++row) {
      const bool have = pointShards_->hasPointShard(col, row);
      snprintf(line, sizeof(line), "INFO point_%lu_%lu=%s", static_cast<unsigned long>(col),
               static_cast<unsigned long>(row), have ? "have" : "absent");
      out.reply(line);
      ++sent;
    }
  }
}

void MapConsoleState::writeHave(IMapReplyWriter& out) {
  if (heldTiles_ == nullptr || !heldTiles_->valid()) {
    // No viewport yet -- no fix and no pos command since the device started.
    // Distinct from an empty list on purpose, exactly like `tiles=none`:
    // "cannot answer" must never read as "everything is current".
    out.reply("INFO have=none");
    return;
  }

  // Stamps the pending entries as being on the wire and counts them in the same
  // pass, so have_total and the lines below cannot disagree -- which is exactly
  // what the phone checks before it trusts a listing (FreshnessChecker, "a have
  // listing that lost lines is answered unknown").
  const size_t pending = heldTiles_->beginListing();

  char line[kReplyBuf];
  snprintf(line, sizeof(line), "INFO have_total=%lu", static_cast<unsigned long>(pending));
  out.reply(line);

  // Only what is still pending. A settled tile is left out rather than listed
  // as current: the phone would have to range-read its slot to find out, which
  // is the whole cost this check is trying to spend once per tile instead of
  // once per screenful (HeldTilesStore).
  //
  // Lowercase hex, no 0x -- the same way mapbuilder prints a content_id and the
  // same way this build logs it, so a freshness bug can be read across all
  // three by eye.
  for (size_t i = 0; i < heldTiles_->size(); ++i) {
    const HeldTileEntry& e = heldTiles_->at(i);
    if (!e.asked()) continue;
    snprintf(line, sizeof(line), "INFO have_%u_%lu_%lu=%08lx", static_cast<unsigned>(e.z),
             static_cast<unsigned long>(e.col), static_cast<unsigned long>(e.row),
             static_cast<unsigned long>(e.contentId));
    out.reply(line);
  }
}

void MapConsoleState::writeMissing(uint16_t offset, IMapReplyWriter& out) const {
  if (missingTiles_ == nullptr) {
    // No store wired in. Distinct from an empty list on purpose: a laptop
    // tool must not read "the device needs no tiles" out of a build that
    // simply never connected the two.
    out.reply("INFO missing=unavailable");
    return;
  }

  // Page 0 is the start of a listing, so this is where the list goes into
  // fetch-priority order. Later pages walk the order page 0 fixed -- a
  // re-sort mid-listing would move entries across a page boundary and the
  // reader would miss some and see others twice. `missing 20` with no
  // `missing` before it therefore pages whatever order the store already
  // holds, which is a debugging convenience, not a contract.
  //
  // const method, non-const call: the console keeps no state of its own, and
  // the ordering happens in the source, which is not ours to be const about.
  if (offset == 0) missingTiles_->orderForFetch();

  char line[kReplyBuf];
  const size_t total = missingTiles_->missingTileCount();

  snprintf(line, sizeof(line), "INFO missing_total=%lu", static_cast<unsigned long>(total));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO missing_offset=%u", static_cast<unsigned>(offset));
  out.reply(line);

  size_t index = offset;
  const size_t pageEnd = static_cast<size_t>(offset) + kMissingPageSize;
  const size_t end = pageEnd < total ? pageEnd : total;
  for (; index < end; ++index) {
    const MapMissingTile tile = missingTiles_->missingTileAt(index);
    snprintf(line, sizeof(line), "INFO missing_%u_%lu_%lu=%lu", static_cast<unsigned>(tile.z),
             static_cast<unsigned long>(tile.col), static_cast<unsigned long>(tile.row),
             static_cast<unsigned long>(tile.count));
    out.reply(line);
  }

  // Where the next command should start, or `done`. The reader never has to
  // do the arithmetic, so it cannot get it wrong -- and an offset past the
  // end simply lands here with nothing printed.
  if (index < total) {
    snprintf(line, sizeof(line), "INFO missing_next=%lu", static_cast<unsigned long>(index));
    out.reply(line);
  } else {
    out.reply("INFO missing_next=done");
  }
}

bool MapCommandConsole::feed(char c, IMapReplyWriter& out) {
  switch (assembler_.feed(c)) {
    case MapLineAssembler::Result::Pending:
      return false;

    case MapLineAssembler::Result::Line: {
      const std::string_view line = assembler_.line();
      // Observer before execute, never after: it is what puts a log line
      // between the command and its reply on the shared UART. Swapping
      // these two lines makes LineObserverFiresBeforeTheReply fail, which
      // is the point of that test.
      if (lineObserver_ != nullptr) lineObserver_(line);
      return state_.execute(parseMapCommand(line), out);
    }

    case MapLineAssembler::Result::Overflow: {
      MapCommand cmd;
      cmd.type = MapCommandType::Error;
      cmd.error = MapCommandError::LineTooLong;
      return state_.execute(cmd, out);
    }
  }

  return false;
}

#if defined(ENABLE_GROUP_CMD) && ENABLE_GROUP_CMD

namespace {

// The handle a `group` command addressed its member by. The grammar fills exactly
// one of the two fields, and both verbs that take a member accept either
// (MapCommandParser.h).
std::string_view groupHandle(const MapCommand& cmd) {
  return cmd.groupAcr[0] != '\0' ? std::string_view(cmd.groupAcr) : std::string_view(cmd.groupId);
}

const char* groupEditError(IMapGroupSource::Edit result) {
  switch (result) {
    case IMapGroupSource::Edit::UnknownMember:
      return "ERR unknown_member";
    case IMapGroupSource::Edit::Full:
      return "ERR group_full";
    case IMapGroupSource::Edit::Invalid:
      return "ERR bad_member";
    case IMapGroupSource::Edit::WriteFailed:
      return "ERR group_write";
    case IMapGroupSource::Edit::Ok:
      break;
  }
  return "OK";
}

// Formats each row of a `group log` page as it streams off the card, so a page
// costs one record on the stack rather than an array of them.
class GroupLogReplyVisitor : public IGroupLogVisitor {
 public:
  explicit GroupLogReplyVisitor(IMapReplyWriter& out) : out_(out) {}

  void onGroupLogRecord(const GroupRecord& rec) override {
    char csv[kGroupLineMax + 1];
    if (encodeGroupRecord(rec, csv, sizeof(csv)) == 0) return;
    // The card's own line, verbatim: a recovery listing that reformats its
    // source is a second format to keep in step with the first.
    char line[kGroupLineMax + 16];
    snprintf(line, sizeof(line), "INFO group_log=%s", csv);
    out_.reply(line);
  }

 private:
  IMapReplyWriter& out_;
};

}  // namespace

bool MapConsoleState::executeGroup(const MapCommand& cmd, IMapReplyWriter& out) {
  if (group_ == nullptr) {
    // Distinct from "no members", exactly like `pins=unavailable`: a host must
    // not read "this rider has no group" out of a screen that cannot answer.
    out.reply("INFO group=unavailable");
    out.reply("OK");
    return false;
  }

  char line[kReplyBuf];
  switch (cmd.groupVerb) {
    case MapGroupVerb::Pos: {
      GroupFix fix;
      fix.latE7 = cmd.latE7;
      fix.lonE7 = cmd.lonE7;
      fix.utc = cmd.groupUtc;
      fix.heading = cmd.heading;
      fix.hasHeading = cmd.hasHeading;
      fix.speedKmh = cmd.speedKmh;
      fix.hasSpeed = cmd.hasSpeed;
      fix.source = cmd.groupSource;
      const IMapGroupSource::Ingest result = group_->groupPosition(groupHandle(cmd), fix);
      switch (result) {
        case IMapGroupSource::Ingest::UnknownMember:
          // Said out loud rather than swallowed: on a radio this is the case
          // that matters -- somebody outside the group is talking and the device
          // is refusing them (../../../docs/group-markers.md).
          out.reply("ERR unknown_member");
          return false;
        case IMapGroupSource::Ingest::Muted:
          out.reply("ERR group_muted");
          return false;
        case IMapGroupSource::Ingest::WriteFailed:
          // The row is written before the marker moves, so a refused card leaves
          // the panel exactly as it was.
          out.reply("ERR group_write");
          return false;
        case IMapGroupSource::Ingest::Accepted:
          break;
      }
      snprintf(line, sizeof(line), "INFO group_pos=%s", groupHandle(cmd).data());
      out.reply(line);
      out.reply("OK");
      // The member has to be drawn, so this is a redraw and not merely a report
      // -- same as `pin set`.
      ++seq_;
      return true;
    }

    case MapGroupVerb::Add: {
      const IMapGroupSource::Edit result = group_->groupAdd(cmd.groupAcr, cmd.groupId, cmd.groupName);
      if (result != IMapGroupSource::Edit::Ok) {
        out.reply(groupEditError(result));
        return false;
      }
      snprintf(line, sizeof(line), "INFO group_add=%s", cmd.groupAcr);
      out.reply(line);
      out.reply("OK");
      return false;
    }

    case MapGroupVerb::Del: {
      const IMapGroupSource::Edit result = group_->groupRemove(groupHandle(cmd));
      if (result != IMapGroupSource::Edit::Ok) {
        out.reply(groupEditError(result));
        return false;
      }
      snprintf(line, sizeof(line), "INFO group_del=%s", groupHandle(cmd).data());
      out.reply(line);
      out.reply("OK");
      // A member that is gone must stop being drawn in the same frame.
      ++seq_;
      return true;
    }

    case MapGroupVerb::Reload: {
      size_t skipped = 0;
      if (!group_->groupReload(skipped)) {
        out.reply("ERR group_read");
        return false;
      }
      snprintf(line, sizeof(line), "INFO group_total=%lu", static_cast<unsigned long>(group_->groupCount()));
      out.reply(line);
      // Never silent: a skipped row is a member whose marker will never appear,
      // and the count is the only sign the file needs fixing.
      snprintf(line, sizeof(line), "INFO group_skipped=%lu", static_cast<unsigned long>(skipped));
      out.reply(line);
      out.reply("OK");
      ++seq_;
      return true;
    }

    case MapGroupVerb::List:
      writeGroupList(out);
      out.reply("OK");
      return false;

    case MapGroupVerb::Log:
      writeGroupLog(cmd.groupLogOffset, out);
      out.reply("OK");
      return false;
  }
  return false;
}

void MapConsoleState::writeGroupList(IMapReplyWriter& out) const {
  // Wider than kReplyBuf, same reason as writePinList's: an acronym, an id, two
  // signed coordinates and a timestamp at their widest do not fit 64 characters,
  // and a truncated coordinate points at the wrong place.
  char line[128];
  char lat[24];
  char lon[24];

  const size_t total = group_->groupCount();
  snprintf(line, sizeof(line), "INFO group_total=%lu", static_cast<unsigned long>(total));
  out.reply(line);

  // Bounded by the roster (kGroupMaxMembers), so no paging: twelve lines is
  // inside what `info` already sends in one command.
  for (size_t i = 0; i < total; ++i) {
    const GroupMember member = group_->groupMemberAt(i);
    const GroupFix fix = group_->groupFixAt(i);
    if (!fix.present) {
      // **Empty is not zero.** A member who has not been heard from has empty
      // coordinate fields; 0,0 is a place in the Atlantic and a reader must
      // never be able to confuse the two (parent docs/lora.md, "has not told us
      // versus is at 0,0").
      snprintf(line, sizeof(line), "INFO group_%s=%s,%s,,,,", member.acr, member.idCount > 0 ? member.ids[0] : "",
               member.enabled ? "on" : "off");
      out.reply(line);
      continue;
    }
    formatE7(fix.latE7, lat, sizeof(lat));
    formatE7(fix.lonE7, lon, sizeof(lon));
    snprintf(line, sizeof(line), "INFO group_%s=%s,%s,%s,%s,%lu,%s", member.acr,
             member.idCount > 0 ? member.ids[0] : "", member.enabled ? "on" : "off", lat, lon,
             static_cast<unsigned long>(fix.utc), groupSourceText(fix.source));
    out.reply(line);
  }
}

void MapConsoleState::writeGroupLog(uint16_t offset, IMapReplyWriter& out) {
  char line[kReplyBuf];
  GroupLogReplyVisitor visitor(out);

  // Totals before entries, the same order `pin log` and `missing` answer in --
  // asking for zero records is how the total is fetched without them.
  const uint32_t total = group_->groupLogPage(offset, 0, visitor);
  snprintf(line, sizeof(line), "INFO grouplog_total=%lu", static_cast<unsigned long>(total));
  out.reply(line);
  snprintf(line, sizeof(line), "INFO grouplog_offset=%u", static_cast<unsigned>(offset));
  out.reply(line);

  // Newest first, so offset 0 is where everybody was last seen -- which is what
  // somebody looking for a rider needs on the first screen.
  group_->groupLogPage(offset, kGroupLogPageSize, visitor);

  const uint32_t next = static_cast<uint32_t>(offset) + kGroupLogPageSize;
  if (next < total) {
    snprintf(line, sizeof(line), "INFO grouplog_next=%lu", static_cast<unsigned long>(next));
  } else {
    snprintf(line, sizeof(line), "INFO grouplog_next=done");
  }
  out.reply(line);
}

#endif  // ENABLE_GROUP_CMD

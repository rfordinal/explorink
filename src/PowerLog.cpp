#include "PowerLog.h"

#include <Arduino.h>
#include <BlePositionServer.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <Logging.h>
#include <PowerTelemetry.h>

#include "BoardTemps.h"
#include "GnssAccess.h"
#include "LowVoltageLadder.h"
#include "TempReading.h"

namespace {

constexpr const char* kLogTag = "PWRLOG";

// The column order is the file format. Appending a column is fine; reordering
// one silently breaks every earlier row a script reads alongside it.
//
// `build` is TRAILINK_VERSION, repeated on every row. It costs ~38 bytes a row
// against ~80, which is nothing on an SD card, and it is the only thing that
// makes two runs comparable: the device appends across boots, so one file holds
// rows from several firmwares and nothing else in the row says which. Measured
// 2026-08-15 -- run 1's file has 61 boots in it and no way to tell them apart
// by build (docs/power-plan.md, run 1).
constexpr const char* kHeader =
    "uptime_s,batt_mv,batt_pct,cpu_mhz,full_clock_ms,throttled_ms,loops,loop_busy_ms,loop_max_ms,"
    "ref_full,ref_half,ref_fast,ref_window,panel_busy_ms,heap,min_heap,ble,build"
    // Appended after `build`, never inserted, for the reason above. Two
    // questions these answer and panel_busy_ms cannot:
    //
    // busy_*_ms -- per-waveform time. One merged total made a window and a
    // whole-panel push indistinguishable whenever both landed in the same
    // minute. Recovering them by hand on 2026-09-09 meant keeping only rows
    // where exactly one counter moved, which left the whole-panel population
    // at n=1 inside the one walk that mattered.
    //
    // win_* -- window requests by call site. ref_window merged a per-frame
    // marker move with the debug overlay's 5 s timer, a status strip and
    // closing chrome, so its mean described no operation that exists (T-277).
    //
    // async_inline -- how often an "async" refresh finished inside the call
    // that started it, which is panel time the log used to drop. Expected 0 on
    // a deferring driver and equal to the async call count on every
    // LgfxEpdDriver board.
    ",busy_full_ms,busy_half_ms,busy_fast_ms,busy_win_ms"
    ",win_marker,win_overlay,win_status,win_chrome,win_other,async_inline"
#ifdef FREEINK_CAP_GNSS
    // Appended, not inserted, so `build` keeps the position every earlier script
    // reads it at. Only on a build that has a receiver: powercsv.py maps fields
    // to names off the header line and the header is written once per boot
    // (see below), so a file holding rows from both kinds of build stays
    // readable.
    //
    // **These exist because the walk of 2026-09-04 produced no evidence.**
    // Fifteen minutes outdoors with the receiver on and no position, and
    // nothing on the card said why: `gnss.csv` records one row per *accepted*
    // fix (GnssLog.h), so it is empty exactly when the question is "why is
    // there no fix", and `power.csv` said nothing about GNSS at all. These five
    // separate "the receiver saw nothing" from "the receiver saw satellites and
    // could not solve", which is the whole question and needs no cable.
    //
    // `used`, `inview` and `tracked` are three different counts and the gap
    // between them is the diagnosis: inview off the almanac, tracked from a
    // non-zero C/N0, used in the solution (main.cpp's CMD:GNSS handler).
    ",gnss_run,gnss_inview,gnss_tracked,gnss_bestsnr,gnss_q"
#endif
    // Last, after the conditional GNSS block, so no earlier column moves on any
    // build. The low-voltage ladder's rung (T-2142, LowVoltageLadder.h): 0 ok,
    // 1 warned, 2 LoRa shed, 3 cut or boot refused. The cut and the refusal each
    // force one row just before sleeping (PowerLog::tick(true)), so a card read
    // after a dead ride says whether the floor fired or the hardware ended it --
    // the question run10 could only answer by the absence of any floor at all.
    ",lv_rung"
    // After lv_rung, for the same reason lv_rung went last. Tenths of a degree
    // C, empty when the board has no such source or the read failed -- never
    // 0.0, which is a real winter reading. Two columns because neither is the
    // air and they sit in different places (BoardTemps.h): the gauge's
    // reading, and the ESP32 die, which runs warm under load. T-2147: every
    // cold-weather claim before this rested on a rider's word (BUG-040).
    ",gauge_temp_c,die_temp_c"
    "\n";

// 0 = BLE stack down, 1 = advertising with nobody connected, 2 = a central is
// connected.
//
// 0 used to mean "any screen but the map" and no longer does: since 2026-09-04
// a map session with the receiver as its position source runs no BLE at all
// (MapActivity's bleInUse_), so 0 covers that too. A row's screen is not
// recoverable from this column alone. Three states rather than a bool
// because they are three different radio duty cycles, and telling them apart is
// most of what a power log is for.
uint8_t bleState() {
  const auto& ble = freeink::BlePositionServer::getInstance();
  if (!ble.isRunning()) return 0;
  return ble.connIntervalMs() > 0 ? 2 : 1;
}

}  // namespace

void PowerLog::tick(bool force) {
  static uint32_t nextDueMs = 0;  // 0 = write the first row on the first call
  static bool disabled = false;
  static bool headerWrittenThisBoot = false;

  if (disabled) return;

  const uint32_t now = millis();
  if (!force && nextDueMs != 0 && static_cast<int32_t>(now - nextDueMs) < 0) return;
  if (!Storage.ready()) return;  // no card yet; try again next loop, do not disable

  nextDueMs = now + kIntervalMs;

  // Read before the file is opened, so the card is not held open across two
  // sensor reads. The widest value formatDeciC() lets through is "-50.0"
  // (TempReading.h).
  char gaugeText[8];
  char dieText[8];
  tempreading::formatDeciC(boardtemps::gaugeDeciC(), gaugeText, sizeof(gaugeText));
  tempreading::formatDeciC(boardtemps::dieDeciC(), dieText, sizeof(dieText));

  const bool fresh = !Storage.exists(kPath);
  // A card that has never had tiles pushed to it has no /explorink yet, and
  // O_CREAT does not create the parent.
  if (fresh) Storage.ensureDirectoryExists(kDir);
  HalFile file = Storage.open(kPath, O_WRITE | O_CREAT | O_APPEND);
  if (!file.isOpen()) {
    // One line, then stop trying: a card that refuses this file will refuse it
    // every minute for the rest of the ride, and the log spam would be worse
    // than the missing measurement.
    LOG_ERR(kLogTag, "cannot open %s -- power logging off for this boot", kPath);
    disabled = true;
    return;
  }
  // Once per boot, not only on a fresh file. Two reasons, both learned from
  // reading a real file (docs/power-plan.md, run 1):
  //  - it makes each boot's rows self-describing, so a file that spans a column
  //    change stays readable instead of silently mis-parsing the newer rows;
  //  - it is the boot marker the analysis wanted anyway, so a run can be found
  //    without matching timestamps by hand.
  // A reader skips any line starting with "uptime_s".
  if (fresh || !headerWrittenThisBoot) {
    file.print(kHeader);
    headerWrittenThisBoot = true;
  }

  const PowerTelemetry::Snapshot s = POWER_TELEMETRY.snapshot();
  // printf into the file rather than building a String: CLAUDE.md's string
  // policy, and HalFile is a Print so this costs no intermediate buffer of
  // ours.
  // TRAILINK_VERSION goes through %s, never concatenated into the format
  // string: it carries a branch name, and a '%' in one would make printf read
  // an argument that was never passed.
  file.printf("%lu,%u,%u,%u,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%u,%s",
              static_cast<unsigned long>(s.uptimeS), static_cast<unsigned>(powerManager.getBatteryMillivolts()),
              static_cast<unsigned>(powerManager.getBatteryPercentage()), static_cast<unsigned>(s.cpuMhz),
              static_cast<unsigned long>(s.fullClockMs), static_cast<unsigned long>(s.throttledMs),
              static_cast<unsigned long>(s.loopIters), static_cast<unsigned long>(s.loopBusyMs),
              static_cast<unsigned long>(s.loopMaxMs), static_cast<unsigned long>(s.refreshFull),
              static_cast<unsigned long>(s.refreshHalf), static_cast<unsigned long>(s.refreshFast),
              static_cast<unsigned long>(s.refreshWindow), static_cast<unsigned long>(s.panelBusyMs),
              static_cast<unsigned long>(ESP.getFreeHeap()), static_cast<unsigned long>(ESP.getMinFreeHeap()),
              static_cast<unsigned>(bleState()), TRAILINK_VERSION);

  file.printf(",%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu,%lu", static_cast<unsigned long>(s.busyFullMs),
              static_cast<unsigned long>(s.busyHalfMs), static_cast<unsigned long>(s.busyFastMs),
              static_cast<unsigned long>(s.busyWindowMs),
              static_cast<unsigned long>(s.windowBySite[static_cast<uint8_t>(PowerTelemetry::WindowSite::Marker)]),
              static_cast<unsigned long>(s.windowBySite[static_cast<uint8_t>(PowerTelemetry::WindowSite::Overlay)]),
              static_cast<unsigned long>(s.windowBySite[static_cast<uint8_t>(PowerTelemetry::WindowSite::Status)]),
              static_cast<unsigned long>(s.windowBySite[static_cast<uint8_t>(PowerTelemetry::WindowSite::Chrome)]),
              static_cast<unsigned long>(s.windowBySite[static_cast<uint8_t>(PowerTelemetry::WindowSite::Other)]),
              static_cast<unsigned long>(s.asyncCompletedInline));

#ifdef FREEINK_CAP_GNSS
  // gnss_run first, because every other column here is meaningless without it:
  // the accessors answer 0 both when the receiver is stopped and when it is
  // running and seeing nothing, and those are not the same finding.
  const GnssFix& gfix = gnss.fix();
  file.printf(",%u,%u,%u,%u,%u", gnss.running() ? 1u : 0u, static_cast<unsigned>(gnss.satsInView()),
              static_cast<unsigned>(gnss.satsWithSignal()), static_cast<unsigned>(gnss.bestSnr()),
              static_cast<unsigned>(gfix.quality));
#endif
  file.printf(",%u", static_cast<unsigned>(lowvolt::currentRungForLog()));
  file.printf(",%s,%s", gaugeText, dieText);
  file.print('\n');

  // Explicit: the row must be on the card before the next one is due, and this
  // file is written to across a whole ride that may end with a flat battery
  // rather than a clean shutdown.
  file.flush();
}

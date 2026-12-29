#include "MapActivity.h"

#include <BoardConfig.h>

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
#include "components/icons/map_header_icons.h"
#include "lora/LoraPresence.h"
#endif

#include <BlePositionServer.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <I18n.h>
#include <Memory.h>

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#include "MapPointMarks.h"
#include "MapPointReader.h"
#include "MapPointShardStorage.h"
#include "MapPointShards.h"
#include "MapPointSource.h"
#include "TouchPolicy.h"
// APP_STATE.showBootScreen: the quick-resume-sleep decision, read in onExit().
#include "CrossPointState.h"
#include "GfxRendererCanvas.h"
// The on-device receiver, on a build that has one. Inert everywhere else: the
// header is entirely behind FREEINK_CAP_GNSS (GnssAccess.h). GnssLog.h is
// included unconditionally and called only under FREEINK_CAP_GNSS.
#include "GnssAccess.h"
#include "GnssLog.h"
#include "HeldTilesStore.h"
#include "HikeIcons.h"
#include "MapFollow.h"
#include "MapGnssBars.h"
#include "MapGnssHeading.h"
#include "MapHatch.h"
// missingTileAnchorFromLastFix(), for `fake` -- it seeds around the same origin
// the sync screen's fetch order uses, so the seeded tiles land where that
// screen's grid window will look for them.
#include "MapMarkerMetrics.h"
#include "MapMissingAnchor.h"
#include "MapPowerStatsProvider.h"
#include "MapRenderer.h"
#include "MapRouteFit.h"
#include "MapStyleDefaults.h"
#include "MapStyleTable.h"
#include "MapViewport.h"
#if defined(ENABLE_WALLET) && ENABLE_WALLET
#include "activities/wallet/WalletStore.h"
#endif
#include "MissingTilesConsoleSource.h"
#include "MissingTilesStore.h"
#include "PinGeo.h"
#include "PinIcons.h"
#include "PinLabels.h"
#include "PlaceSearchActivity.h"
#include "components/UITheme.h"
#include "components/icons/map_header_icons.h"
#include "components/icons/poi_icons.h"
#include "components/icons/side_hint_icons.h"
#include "fontIds.h"
#include "images/Logo120.h"

namespace {

constexpr const char* kLogTag = "MAP";

// The clock MapRenderer's optional per-layer timing calls. A plain function
// pointer, because MapRenderer is compiled for the host too and cannot see
// millis() (MapRenderer.h, MapRenderTiming).
uint32_t renderClockMs() { return millis(); }

// Microseconds, for the card-time accounting: one 4 KB read is well under a
// millisecond, so a millisecond clock would round most reads to zero
// (MapTileReader::takeIoUs).
uint32_t cardClockUs() { return micros(); }

// docs/map-data-spec.md, "Layers as separate files".
constexpr const char* kTileRoot = "/explorink";

// What the highlight ring goes around on a rung whose style draws no POI square:
// the square's own size on the rungs that do.
constexpr int kViewedMarkPx = 18;

// How long the buttons must be quiet before the step that was landed on is
// rendered. docs/map-data-spec.md puts it at about half a second: long
// enough that three quick presses are one refresh, short enough that a
// single press does not feel dropped.
constexpr uint32_t kButtonSettleMs = 500;

// And how long before the step is written to the card. Deliberately well
// past the redraw, which itself takes the better part of two seconds: the
// save must never be the thing standing between a press and the picture.
constexpr uint32_t kSaveSettleMs = 4000;

// How long Up/Down must be held in Observe before the press stops meaning a
// pan and starts meaning a zoom step. The map screen has no spare button
// (MapActivity.h, "There is no spare button"), so the zoom ladder Observe
// gave up to the direction pad comes back on a hold of the same two buttons
// that carry it in Follow -- Up in, Down out, in both modes.
//
// 600 ms sits between the two long-press thresholds this firmware already
// uses -- KeyboardEntryActivity.h:122's 500 ms and RecentBooksActivity.cpp:18's
// 1000 ms. Picked, not measured: open until a hand on the device says whether
// a pan feels sticky at this value or a zoom fires by accident.
constexpr uint32_t kObserveZoomHoldMs = 600;

// MissingTilesStore's own, much longer interval -- a coverage gap can keep
// producing new missing tiles for minutes at a stretch, and this is a rate
// cap, not a settle delay: at most one SD write per this many milliseconds,
// counted from the first new tile since the last flush (renderViewport()).
constexpr uint32_t kMissingTilesSaveIntervalMs = 10 * 60 * 1000;

// How long the menu waits for the rider to stop pressing before it repaints.
// Long enough to swallow a double tap (measured human repeat is ~150-250 ms
// apart), short enough that a single press still feels immediate against the
// ~500 ms whole-panel refresh the repaint itself costs.
constexpr uint32_t kPopupRepaintSettleMs = 150;

// The main task does not compose frames any more (T-2024, parent docs/TODO.md).
// Every render*() entry below records what the panel should show next and wakes
// ActivityManager's render task; the compose*() sibling is the painter and runs
// only from render(RenderLock&&).
//
// Why a spinlock rather than a RenderLock around the request: the whole point is
// that *asking* must not block. A RenderLock here would make every requester wait
// out the frame already being composed -- 2.80 s measured on an X4 Pro
// (docs/input-gestures.md) -- which is the stall this change exists to remove.
static portMUX_TYPE mapFrameRequestSpinlock = portMUX_INITIALIZER_UNLOCKED;

// Autosync's rate cap: at most one `NEED_TILES` per this many milliseconds,
// counted from the ask that went out, not pushed further by more hatching.
// A rider crossing a coverage gap re-hatches on every viewport reset, and a
// reset can be seconds apart -- without a cap that is a stream of asks for a
// list that has barely changed.
constexpr uint32_t kAutoSyncIntervalMs = 60 * 1000;

// How often the main task re-reads what the no-data notice needs: the refusal
// schedule for the tiles on screen, and whether the card still answers. One
// second is far finer than the notice needs -- it is only ever painted by a
// full frame, which costs seconds -- and it keeps both the walk over
// MISSING_TILES (up to 200 entries) and an SD directory lookup off every loop
// tick.
constexpr uint32_t kNoDataPollMs = 1000;

// How long an ask may go **completely quiet** before the device gives up on it.
// Not a budget for the whole fetch: expireAutoSync() rearms this every time the
// receiver's byte counters move, so a slow transfer stays alive and only real
// silence -- a phone out of range, an app closed mid-push -- ends the ask.
//
// A flat whole-fetch budget was tried first and was wrong on the panel: 395 KB
// at 2.6 kB/s is 147 s for one tile, so three minutes expired mid-transfer
// (measured 2026-08-07).
constexpr uint32_t kAutoSyncQuietMs = 45 * 1000;

// Live freshness: how often the device may ask whether the tiles under the
// screen have been republished. Far longer than the autosync cap, because the
// answer changes when somebody rebuilds an area -- hours or weeks apart -- not
// when the rider moves. Ten minutes is already generous against that.
constexpr uint32_t kFreshnessIntervalMs = 10 * 60 * 1000;

// How long the no-data notice gives the radio and the phone to find each other after
// a jump or a zoom at a found place. An X3 and an S10 took 1.5 s, 2026-12-29.
constexpr uint32_t kPlaceLinkGraceMs = 15 * 1000;

bool sameTiles(const MapTileRangeSnapshot& a, const MapTileRangeSnapshot& b) {
  return a.valid == b.valid && a.z == b.z && a.col0 == b.col0 && a.row0 == b.row0 && a.col1 == b.col1 &&
         a.row1 == b.row1;
}

// How long a `CHECK_TILES` may go unanswered before the device stops waiting.
// A check is one `have` reply and a handful of kB of HTTP; a phone that has not
// finished in this long is not going to.
constexpr uint32_t kFreshnessQuietMs = 40 * 1000;

// A tile the server has yet to build is asked for again after one and then two of
// these. The radio has to live through the second (MapPlaceFetch.h).
static_assert(MapPlaceFetch::kQuietMs > 2 * MissingTilesStore::kRefusalBaseMs + kAutoSyncIntervalMs / 2,
              "a place whose map is being built would lose the radio before its second ask");

// True once NEED_POINTS has gone out this power cycle. A file-scope static,
// not a MapActivity member: the activity is deleted and reconstructed on
// every map <-> menu round trip (ActivityManager::replaceActivity()), and a
// member would reset with it -- asking again on every glance at the menu,
// not once per power cycle as decision 2's placeholder intends
// (docs/point-layer-lifecycle.md, "The `Live` cooldown for points has no
// number"; found in code review, 2026-09-13). Never cleared: a re-ask on the
// same boot would need the cooldown number that doc says does not exist yet.
bool g_pointsAskedThisPowerCycle = false;

// Rate cap on maybeCheckTileFreshness()'s own gate-reason logging -- that
// function runs every tick, so without this a blocked gate prints on every
// loop() instead of at a readable rate on the serial monitor.
constexpr uint32_t kFreshnessGateLogThrottleMs = 30 * 1000;

// How long after the last arrival the map is redrawn. A settle timer, not a
// rate cap: arrivals come in bursts and the frame worth spending is the one
// after the last tile, so each arrival pushes this out.
constexpr uint32_t kArrivalRedrawSettleMs = 5000;

// A starvation bound on the deferral below (loop()) was considered and
// deliberately rejected. Reason, found after this file's first version of
// the deferral was written: a render landing mid-transfer is not merely a
// wasted waveform, it is **reproducibly fatal to the fetch** -- forcing a
// redraw mid-transfer on real hardware (zoom pressed on purpose to provoke
// one) killed the transfer and the phone reported `link lost`. A bound that
// eventually forces that same render is a scheduled kill, not a safety net,
// so there is no bound: the redraw waits for transfer_.status().active to
// go false, however long that takes. See docs/missing-tiles.md, "The settle
// can expire mid-transfer" for the starvation case this leaves open.
//
// A bound belongs back here once a mid-transfer render is no longer fatal.
// What kills the link, measured 2026-08-14: 57/57 disconnects on a live ride
// came back as gatt_status 8 (supervision timeout), against the 4 s the
// transfer-active parameter set asked for. Raised to 20 s -- see
// kConnParamsFastTimeoutUnits, BlePositionServer.h, and
// docs/power-management.md, "T6.2". A shared SPI bus between panel and SD
// card was the first hypothesis and was rejected: the HAL serialises SD
// access, and the multi-second waveform wait holds no SPI transaction. What
// is still open is *why* the render stalls the link layer at all, given the
// controller task outranks the activity task -- so the deferral stays until
// the 20 s timeout is confirmed on hardware to end the kills.

// How often the header status row's state is looked at (updateHeaderStatus()).
// Bounds the rate of rssi() calls into the NimBLE host, and is still prompt for
// a link that has dropped.
constexpr uint32_t kHeaderPollMs = 2000;

// And the floor between two repaints caused by nothing but a moving bar count.
// RSSI sitting on a threshold flips the count back and forth, and each flip is
// a real waveform pass on e-ink. A link appearing or dropping ignores this --
// that one is not cosmetic.
constexpr uint32_t kHeaderBarsRepaintMs = 30 * 1000;

// Floor between two repaints of Hike mode's elevation/lat-lon line caused by
// nothing but the fix drifting. Without it, a fix every second or two at
// hiking pace would still spend a waveform pass every poll -- the lat/lon
// digits move on almost every fix, unlike the bars above which sit still most
// of the time.
constexpr uint32_t kHikeLineRepaintMs = 10 * 1000;

// The debug window's own poll and repaint floors (updateDebugOverlay()). The
// poll is faster than the header's because the whole point of the window is
// watching something change; the repaint floor is what stops a per-second
// counter -- a GNSS fix, a byte count -- from spending a waveform pass every
// second. Diagnostic text, off by default, so it never gets to outbid the map
// for panel time.
constexpr uint32_t kDebugPollMs = 1000;
constexpr uint32_t kDebugRepaintMs = 5 * 1000;

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
// How often the radio's own row is recomputed. The same second as the window
// poll above, deliberately -- a faster one would only pay the chip mutex more
// often for a row the window will not repaint sooner anyway
// (updateLoraDebugRow()).
constexpr uint32_t kLoraDebugPollMs = kDebugPollMs;
#endif

// Observe mode's clock granularity, in minutes. The minute tick is the only
// thing that repaints the header while nothing else on the device is happening,
// and run 5 priced it: 60 windowed refreshes an hour, 9.4 s/h of panel time, in
// a state whose whole point is that it is cheap (docs/power-plan.md, run 5).
// Ten minutes makes that six an hour.
//
// The units digit is then wrong nine minutes in ten, so it is not printed --
// `12:5_` rather than `12:57`. docs/map-header-status.md already refuses the
// other trade ("a clock that is confidently wrong ... is worse than no clock");
// withholding the digit is the same rule one step further.
constexpr uint16_t kClockCoarseMinutes = 10;

// How long after a button press the clock shows the exact minute. A rider who
// pressed something is looking at the screen, and the saving only exists during
// the hours nobody is. It also makes the mask self-explaining: the first press
// turns 12:5_ into 12:57.
constexpr uint32_t kClockFineAfterInputMs = 30 * 1000;

// Stateless view onto MISSING_TILES for the `missing` command, shared with the
// tile sync screen (MissingTilesConsoleSource.h).
MissingTilesConsoleSource g_missingTilesConsoleSource;

// Busy badge geometry: an hourglass just above the button hints, right-aligned.
// Out of the way of the debug readout (top-left) and the compass (top-right),
// and small enough that its windowed refresh is cheap to look at.
constexpr int kBusySize = 34;
constexpr int kBusyMarginRight = 10;
constexpr int kBusyMarginBottom = 50;  // clears GUI.drawButtonHints' band
constexpr int kBusyBorder = 2;
constexpr int kBusyGlassInset = 8;  // hourglass inset inside the badge box

// Scale bar geometry: five alternating black/white segments, bottom-left.
// kScaleMarginBottom is the same clearance line kBusyMarginBottom uses --
// both stacks bottom out flush with each other, one per side, clear of
// GUI.drawButtonHints' band.
// Right-edge width the theme's side-button hints occupy. Theme-owned geometry
// (GUI.drawSideButtonHints, BaseTheme's x4ButtonPositions), so this is a
// measurement rather than a shared constant: read off a panel screenshot
// 2026-08-12, the hint box spans the last ~26 px of the row. Rounded up, and
// used only to keep place labels out of that column -- map geometry still draws
// under it and gets painted over (GfxRendererCanvas).
constexpr int kSideHintReservedPx = 30;

constexpr int kScaleMarginLeft = 12;
constexpr int kScaleMarginBottom = 50;
constexpr int kScaleBarHeight = 6;
constexpr int kScaleTickHeight = 4;  // tick overshoot above/below the bar
constexpr int kScaleSegments = 5;
// Desired bar width before rounding down to a nice ground distance -- the
// actual width is whatever niceScaleValue() picks divided by mpp, which is
// always <= this.
constexpr int kScaleTargetPx = 130;
constexpr double kScaleNiceMultipliers[3] = {1.0, 2.0, 5.0};

// Largest value of the form {1, 2, 5} x 10^k not exceeding `raw` -- the
// rounding every classic map scale bar uses so its marks land on numbers a
// rider can subtract in their head.
double niceScaleValue(double raw) {
  if (raw < 1.0) return 1.0;
  double best = 1.0;
  double decade = 1.0;
  for (int k = 0; k < 6; ++k) {
    for (double mult : kScaleNiceMultipliers) {
      const double candidate = mult * decade;
      if (candidate <= raw) best = candidate;
    }
    decade *= 10.0;
  }
  return best;
}

// One decimal place only when `value` is not a whole number -- with
// kScaleSegments = 5 over the {1,2,5}x10^k sequence, that is only the two
// smallest km totals (1 km, 2 km go to 0.2 km steps); every other total
// (>= 5 km, or anything shown in metres) divides into whole numbers.
void formatScaleMark(double value, char* buf, size_t bufSize) {
  const long tenths = lround(value * 10.0);
  if (tenths % 10 == 0) {
    snprintf(buf, bufSize, "%ld", tenths / 10);
  } else {
    snprintf(buf, bufSize, "%ld.%ld", tenths / 10, tenths % 10);
  }
}

// Header status row: battery, BLE signal bars, a small Bluetooth logo, top
// right, above the compass. Battery is drawn through GUI.drawHeader() --
// BaseTheme.cpp:363 -- the same call every other screen makes, so its icon
// position (screenWidth - kHeaderMarginRight - batteryWidth) and text-left
// layout match this device's info-list screens exactly. The BLE half is this
// screen's own: no other activity has a wireless link worth showing, and no
// wifi radio exists on this device for the bars to ever mean anything else.
constexpr int kHeaderMarginTop = 6;
constexpr int kHeaderMarginRight = 12;  // matches BaseTheme::drawHeader's own literal
constexpr int kHeaderIconHeight = 14;
constexpr int kHeaderBleBarCount = 4;
constexpr int kHeaderBleBarWidth = 4;
constexpr int kHeaderBleBarGap = 2;
constexpr int kHeaderBleBarsWidth =
    kHeaderBleBarCount * kHeaderBleBarWidth + (kHeaderBleBarCount - 1) * kHeaderBleBarGap;
constexpr int kHeaderBtLogoWidth = 6;
constexpr int kHeaderBtToBarsGap = 4;
// The transfer icon, left of the Bluetooth logo: data is moving over the link
// right now. Lucide's two-opposite-arrows glyph (arrow-left-right), baked by
// scripts/gen_map_header_icons.py -- see src/components/icons/map_header_icons.h.
// Was a hand-drawn globe (circle, equator, meridian) until 2026-08-31; the
// meaning is unchanged, the device still has no radio that reaches the
// internet and this is honest about the thing that matters to the rider: the
// phone is spending mobile data on their behalf.
constexpr int kHeaderTransferIconSize = kHeaderIconHeight;
constexpr int kHeaderTransferIconToBtGap = 6;
constexpr int kHeaderGroupGap = 10;  // BLE group to battery block, and logo to bars

#ifdef FREEINK_CAP_GNSS
// The on-device receiver's state, three Lucide glyphs from one family:
// locate-off when it is not running, locate while it is looking, locate-fixed
// once it has a solution (map_header_icons.h). Only on a build that has a
// receiver -- on the X4 and the X4 Pro there is nothing to report and the slot
// must not eat a place name's width to say so.
//
// Always drawn, unlike the transfer icon next to it: "off" is one of the three
// states, not the absence of the icon. A rider who cannot tell "no receiver
// running" from "no icon yet" learns nothing from the row.
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
// The LoRa radio, and it is two glyphs rather than one on purpose: an antenna
// while the node only listens, a tower with waves leaving it once the beacon
// is armed. ../../../docs/lora.md's security section asks that the rider can
// see when they are *transmitting*, and "a radio is on" does not answer that.
//
// Drawn only while the radio is up, unlike the GNSS glyph next to it. The
// radio is off on most screens and in most sessions, and a permanent "LoRa
// off" icon would spend a slot of the place name's width to say nothing.
constexpr int kHeaderLoraIconSize = kHeaderIconHeight;
// The gap on this glyph's **right**, whatever happens to be there -- the GNSS
// icon on a receiver session, the Bluetooth logo on a phone one. Named for
// the side rather than for the neighbour because it has two neighbours: the
// old name said `ToGnss` and the Bluetooth case is exactly the one that was
// wrong (see the chain in drawHeaderStatusStrip()).
constexpr int kHeaderLoraIconRightGap = 6;
#endif

constexpr int kHeaderGnssIconSize = kHeaderIconHeight;
constexpr int kHeaderGnssIconToBtGap = 6;
// The suffix the clock carries on a GNSS session while it really is UTC, drawn
// as part of the clock's own string. **Not a separate label with its own gaps.**
// It was one first, and on the panel it sat almost equidistant between the clock
// and the GNSS glyph and read as labelling the glyph -- reported off a shot,
// 2026-09-03. Tuning the two gaps would have hidden that; one string makes it
// impossible, because the suffix cannot be nearer to anything than to the time
// it belongs to.
//
// Plain literal, not tr(): UTC is an international abbreviation and reads the
// same in every language this firmware ships, same precedent as the "+"/"--"
// zoom hints in drawZoomSideHints().
constexpr const char* kHeaderUtcSuffix = " UTC";

// GNSS bars: **how many** bars are filled says how many satellites the antenna
// hears, and **how tall** they all are says how strong the best one is.
//
// The thresholds, the hysteresis and the reasons behind every number live in
// MapGnssBars.h -- pure arithmetic, host-tested, out of this file for the same
// reason MapGnssHeading and MapFixTrust are.
//
// Deliberately not the BLE staircase next to it. Those bars step up in height
// by design, so a glance tells the two blocks apart without reading either.
constexpr int kHeaderGnssBarCount = MapGnssBars::kBarCount;
static_assert(kHeaderGnssBarCount == kHeaderBleBarCount,
              "the GNSS block reuses the BLE block's width and slot pitch (kHeaderBleBarsWidth)");

#endif

// The clock sits leftmost in the status row, between the place name and the
// transfer icon slot. Its width is measured from "00:00" at draw time, not
// guessed -- same rule the battery percentage's allowance already follows
// below.
//
// **The slot is reserved whether or not a time is known**, exactly like the
// transfer icon's: a rect that shrank when the clock went away would leave the
// clock's pixels on the panel with nothing to erase them. Before the phone has
// sent a packet carrying a non-zero utc the device has no clock at all (the X4
// has no RTC), and the slot simply stays blank rather than showing a
// placeholder -- "--:--" reads as a fault, blank reads as "not a thing this
// screen has".
constexpr int kHeaderClockToTransferIconGap = 8;

// Top y of text in this row, matching the battery percentage exactly.
// GUI.drawHeader() hands drawBatteryRight() rect.y + 5 and that function draws
// its percentage string at that same y (BaseTheme.cpp:119) -- the +6 it adds is
// for the icon only (:114). So text sits 4px above the icon row, and a clock
// aligned to the icons would sit 4px below the percentage it stands next to.
constexpr int kHeaderTextTopY = kHeaderMarginTop + 5;

// Width the clock slot reserves. Derived from the widest *digit*, not measured
// from a sample string like "00:00": SMALL_FONT is proportional, so "23:59"
// can be wider than "00:00". The clock is right-aligned in its slot, so a
// string wider than the slot overflows to the **left** -- past the opaque
// backing and outside headerStatusRect(), which is what the windowed repaint
// refreshes. Those pixels would then never be erased.
//
// Sum of parts, no kerning: kerning between digits shortens a real string more
// often than it lengthens one, so this is an over-estimate, which is the safe
// direction. Four digit cells plus a colon covers "23:59"; a single-digit hour
// simply sits further right in the same slot.
int headerClockSlotWidth(const GfxRenderer& renderer) {
  int widestDigit = 0;
  for (char digit = '0'; digit <= '9'; ++digit) {
    const char sample[2] = {digit, '\0'};
    widestDigit = std::max(widestDigit, renderer.getTextWidth(SMALL_FONT_ID, sample));
  }
  return widestDigit * 4 + renderer.getTextWidth(SMALL_FONT_ID, ":");
}

// One coordinate, degrees-minutes-seconds -- the format picked over decimal
// degrees, 2026-08-26. Rounds to the nearest whole second through integer
// arithmetic on total seconds, not by rounding degrees/minutes/seconds
// separately: the naive way can print "60" seconds or "60" minutes on a
// carry (e.g. 47.999999... -> "47°59'60\"" instead of "48°00'00\""), and
// integer division/modulo on a single rounded total cannot.
//
// "\xC2\xB0" is U+00B0 (degree sign) as its literal UTF-8 bytes, not a
// compiler escape -- GfxRenderer::drawText expects UTF-8, and spelling the
// bytes out here does not depend on this source file's own encoding or on
// the toolchain's handling of \u in a narrow string literal.
void formatDms(double deg, bool isLat, char* buf, size_t bufSize) {
  const char hemisphere = isLat ? (deg >= 0 ? 'N' : 'S') : (deg >= 0 ? 'E' : 'W');
  const long totalSeconds = std::lround(std::fabs(deg) * 3600.0);
  const long wholeDegrees = totalSeconds / 3600;
  const long remainderSeconds = totalSeconds % 3600;
  const long wholeMinutes = remainderSeconds / 60;
  const long wholeSeconds = remainderSeconds % 60;
  snprintf(buf, bufSize, "%ld\xC2\xB0%02ld'%02ld\"%c", wholeDegrees, wholeMinutes, wholeSeconds, hemisphere);
}

// Hike mode's second header line's text, shared between the draw and the
// windowed-repaint's change check so the two can never format it differently.
// Altitude first, when known -- it is the number a hiker actually asked for;
// the coordinate is always there because lastLatE7_/lastLonE7_ always are,
// once a fix has landed.
void formatHikeLineText(char* buf, size_t bufSize, bool hasAltitude, int16_t altitudeM, double lat, double lon) {
  char latStr[16];
  char lonStr[16];
  formatDms(lat, /*isLat=*/true, latStr, sizeof(latStr));
  formatDms(lon, /*isLat=*/false, lonStr, sizeof(lonStr));
  // Coordinate first, altitude after -- maintainer's order, 2026-08-26: the
  // fix is always known once a fix has landed, altitude is not.
  if (hasAltitude) {
    snprintf(buf, bufSize, "%s %s   %d m", latStr, lonStr, static_cast<int>(altitudeM));
  } else {
    snprintf(buf, bufSize, "%s %s", latStr, lonStr);
  }
}
// GUI.drawHeader() does not clear anything the strip can rely on: BaseTheme
// wipes only an 80px battery box (BaseTheme.cpp:383), but the shipped Lyra
// theme wipes the **full width** of the rect it is handed (LyraTheme.cpp:112).
// Either way the BLE logo+bars sit over live map lines like the compass and
// marker do, so they need the same opaque backing those give themselves.
constexpr int kHeaderBackingPad = 2;
// The full-width strip GUI.drawHeader() clears for the row above (its own
// Rect{0, kHeaderMarginTop, screenWidth, ...} in drawHeaderStatus()).
constexpr int kHeaderRowHeight = BaseMetrics::values.batteryHeight + 10;

// Left margin shared by the debug window and, two pixels further in, the
// header's place name.
constexpr int kTextX = 8;

// Debug window geometry. Everything about where it lands is now computed per
// frame in layoutDebugOverlay() from mapContentTop() and the compass halo --
// these two are the only tuned numbers left.
//
// It used to be a compile-time `kTextTopY = kHeaderMarginTop +
// kHeaderRowHeight + 14`, which is 42 whatever the mode is. Hike mode's header
// bar ends at 58 (headerBarHeight()), so the first debug line's backing top sat
// at 39, 3px inside the elevation/lat-lon row, and overlapped that row by 19px
// (the row spans [36, 58), the backing [39, 69)). A constant cannot know that;
// mapContentTop() does.
//
// 2, not a rounder number: mapContentTop() is headerBarHeight() + 1 (37 in
// Ride/Tourist), and the old readout put the box's top edge at 39 with its text
// at 42. 2 lands on exactly those two numbers, so the position tuned on
// hardware on 2026-08-08 is preserved rather than approximated. A 5 here --
// what this shipped with for one commit -- pushed the whole box 3px down,
// because it was derived from kHeaderBarHeight (36) and forgot mapContentTop()
// already adds the separator row.
constexpr int kDebugGapBelowHeader = 2;
// Clearance between the window's right edge and the compass's white halo,
// same number drawHeaderPlaceName() already keeps against the icon cluster.
// The window's rows always overlap the halo's vertical band (the halo spans
// y 48..126 and the window starts at 42 in Ride, 64 in Hike), so this bound
// applies unconditionally -- there is no mode in which the box could safely
// run to the screen edge.
constexpr int kDebugGapBeforeCompass = 6;

// Extra clearance below the whole header row (battery box and BLE strip
// alike): both of those clear-rects end right at the icon's own edge, so a
// map line (a road) drawn immediately below reads as touching the icon.
constexpr int kHeaderExtraMargin = 2;

// The header is now a fixed-height contract, not a set of independent
// clear-rects the map happens to get painted over: a single white strip,
// [0, headerBarHeight()), a 1px black separator at its bottom edge
// (headerSeparatorY()), and the map's own content starting only at
// mapContentTop() -- GfxRendererCanvas's minY clips it there, so nothing
// above the line is drawn at all, not drawn-then-covered
// (docs/map-header-status.md).
//
// kHeaderBarHeight mirrors drawHeaderStatus()'s own former per-element
// clear-bottom math (kHeaderMarginTop + 5 + kHeaderRowHeight, the +5 being
// BaseTheme's own internal battery-rect offset) plus the same
// kHeaderExtraMargin breathing room it already used below the icons, plus
// 1 -- so the icon cluster's layout needs no retuning: everything it already
// draws (battery bottom ~28px, BLE strip backing bottom ~31px) fits inside
// with room to spare. This is the single-row height, used unconditionally by
// row one's own layout (place-name centring, the icon strip); the mode-aware
// total lives in MapActivity::headerBarHeight()/headerSeparatorY()/
// mapContentTop(), which add Hike's second line on top of this.
constexpr int kHeaderBarHeight = kHeaderMarginTop + 5 + kHeaderRowHeight + kHeaderExtraMargin + 1;  // 36
constexpr int kHeaderPlaceNameRightGap = 6;  // clearance before the icon cluster's own backing
// 2px past kTextX -- confirmed on hardware 2026-08-11 that the debug
// readout's own left margin read as too tight for this text specifically.
constexpr int kHeaderPlaceNameLeftX = kTextX + 2;

// Hike mode's second header line: elevation and lat/lon, both of which answer
// "where am I" better than a place name at hiking pace, and both of which the
// place-name walk already fails to answer off the road network. Ride and Tourist
// keep the single-row header above untouched -- MapActivity::headerBarHeight()
// is the only thing that reads mode_ here, and it is what
// MapActivity::mapContentTop()/headerSeparatorY() are derived from, so the map
// viewport, the separator and the marker-bounds check all move together.
//
// Exactly one more kHeaderRowHeight, not a new magic number: that row already
// proved it holds a small-font text line plus its own backing pad, so the
// second line reuses it instead of inventing a second constant to retune.
constexpr int kHikeElevationLineHeight = kHeaderRowHeight;
constexpr int kHikeElevationLeftX = kHeaderPlaceNameLeftX;
// Clearance before the mountain icon, separating it from the coordinates --
// judged on the panel 2026-08-26 to want more air than kHeaderPlaceNameRightGap
// gives the icon cluster, hence its own doubled figure rather than that one
// reused. No gap after the icon: it sits directly against the altitude value
// it belongs to, same day's judgement.
constexpr int kHikeIconGapBefore = kHeaderPlaceNameRightGap * 2;

// North indicator geometry, top-right corner. Ported 1:1 (scale 1
// design-unit = 1 pixel) from the user's exact vector spec (2026-08-05): a
// 100x100 normalized canvas with "N" label, two open arcs (real angles, not
// GfxRenderer::drawArc's axis-aligned quadrants -- those can only start/end
// on 90 degree boundaries and a naive mirrored pair of half-circles meets
// into a closed ring, which is not this glyph), a plain solid center
// triangle (no concave cutout -- this spec dropped that from an earlier
// draft) and a small separate accent triangle.
//
// The map is drawn track-up, so the glyph rotates: the whole thing turns about
// the arc centre by the frame's heading, which puts its point at true north
// instead of up the screen. That makes the arc centre the anchor -- the glyph
// sweeps a circle around it, not a fixed bounding box -- and the halo a disc.
//
// Shrunk to 0.75x and moved down on 2026-08-06: the original 46+5 halo (102px
// across) left too much white margin once the header row above needed room.
// Every design-space point below is the original scaled by 0.75 around the
// arc centre (50,47), which stays fixed -- it is the rotation pivot, not a
// point being scaled. kCompassCenterTop clears the header row (bottom at
// kHeaderMarginTop + 23 -- drawHeaderStatus()'s batteryIconTop comment has the
// real battery-icon offset this counts from) plus an 8px gap plus the halo
// (radius 39): 6 + 23 + 8 + 40 = 77, then nudged another 10px down
// (2026-08-08) for more air above the compass.
constexpr int kCompassCenterMarginRight = 56;  // arc centre, in from the right edge
constexpr int kCompassCenterTop = 87;          // arc centre, down from the top edge
// Design-space distance from the arc centre to the furthest thing drawn: the
// "N" glyph's top stroke sits at y=16, 31 above the arc centre (47), so 36
// clears it with a few px of slack. The accent triangle's tip (~21) and the
// arcs (18) are well inside.
constexpr int kCompassGlyphRadius = 36;
constexpr int kCompassLabelLeftX = 46, kCompassLabelRightX = 54;
constexpr int kCompassLabelTopY = 16, kCompassLabelBottomY = 28;
constexpr int kCompassLabelStrokeWidth = 2;
constexpr int kCompassArcCx = 50, kCompassArcCy = 47;
constexpr int kCompassArcRadius = 18;
constexpr float kCompassLeftArcStartDeg = 130.0f, kCompassLeftArcEndDeg = 230.0f;
constexpr float kCompassRightArcStartDeg = 310.0f, kCompassRightArcEndDeg = 360.0f + 50.0f;
constexpr int kCompassArcSegments = 12;  // straight segments approximating each curve
constexpr int kCompassArcLineWidth = 2;
constexpr int kCompassTriTopX = 50, kCompassTriTopY = 33;
constexpr int kCompassTriLeftX = 44, kCompassTriLeftY = 61;
constexpr int kCompassTriRightX = 56, kCompassTriRightY = 61;
constexpr int kCompassAccentX1 = 66, kCompassAccentY1 = 45;
constexpr int kCompassAccentX2 = 66, kCompassAccentY2 = 51;
constexpr int kCompassAccentX3 = 71, kCompassAccentY3 = 48;
constexpr int kCompassHaloMargin = 3;  // white backing, past the glyph's own sweep (was 4, shrunk ~25%)

// Position marker: one family, three modes, "the higher the speed, the more
// directional" -- hike is a plain dot (position over direction), cycle is a
// small arrow (both matter), ride is a large arrow that fills the ring
// (direction over position). All three share the same outline ring.
// Worst-case bytes for that box in panel memory. readFramebufferRegion snaps
// the x extent outward to a multiple of 8, so a 64 px wide box can need 72 px
// (9 bytes) of columns; the +8 rows are slack against the same rounding after
// an orientation rotate. 720 bytes, allocated once -- a full frame is 48,000,
// and re-reading the tiles under the marker instead would cost an SD read and a
// MapRenderer pass, which is the cost this whole path exists to avoid.
constexpr size_t kMarkerPatchBytes = ((kMarkerBoxSize + 16) / 8) * (kMarkerBoxSize + 8);

// Same 16-step direction table as MapRenderer.cpp's kHeadingDir (dx/dy unit
// vectors scaled by 8, avoiding any per-frame trig) -- duplicated rather than
// shared because this marker is drawn straight through GfxRenderer, not
// IMapCanvas (see drawCompass() above: it needs no map data, so it does not
// belong in MapRenderer's pull-from-IMapSource pipeline). Keep the two in
// step if either changes; MapHeading's ordering is what pins the index.
struct HeadingVec {
  int dx, dy;
};
constexpr HeadingVec kMarkerHeadingDir[16] = {
    {0, -8},   // N
    {3, -7},   // NNE
    {6, -6},   // NE
    {7, -3},   // ENE
    {8, 0},    // E
    {7, 3},    // ESE
    {6, 6},    // SE
    {3, 7},    // SSE
    {0, 8},    // S
    {-3, 7},   // SSW
    {-6, 6},   // SW
    {-7, 3},   // WSW
    {-8, 0},   // W
    {-7, -3},  // WNW
    {-6, -6},  // NW
    {-3, -7},  // NNW
};

// Display strings for MapRideMode, indexed the same way as the enum itself
// (MapRideMode.h) -- mapRideModeName() gives the wire name for the console,
// this gives the translated label for the Mode popup.
constexpr StrId kMapModeIds[kMapRideModeCount] = {StrId::STR_RIDE, StrId::STR_HIKE, StrId::STR_TOURIST};

}  // namespace

void MapActivity::drawPositionMarker(int cx, int cy, uint8_t headingStep, MapRideMode mode,
                                     MapFixTrust::MarkerStyle style) {
  // Sized for the rung on the panel right now -- MapViewport::ZoomStep::
  // markerScale8. markerRect() reads the same metrics, so the patch box the
  // move path saves always matches what this paints.
  const MarkerMetrics m = markerMetrics();
  // The box every partial operation is sized by from here on: recorded at the
  // moment the marker is painted, so markerRect() erases exactly what was drawn
  // even if the rung changed in between.
  markerBoxDrawn_ = static_cast<int16_t>(m.box);
  markerStyleDrawn_ = style;
  const int radius = m.ring / 2;
  // White halo first: the ring is only a 2px stroke, so without this the
  // map lines it sits over would show straight through its interior, and a
  // busy junction under the ring reads as clutter, not a marker.
  const int haloRadius = radius + m.haloMargin;
  renderer.fillRoundedRect(cx - haloRadius, cy - haloRadius, haloRadius * 2, haloRadius * 2, haloRadius, Color::White);
  renderer.drawRoundedRect(cx - radius, cy - radius, m.ring, m.ring, m.ringWidth, radius, true);

  if (style.ringBroken) {
    // Draw the ring whole, then punch it. Cheaper and far shorter than an arc
    // primitive: GfxRenderer::drawArc only draws axis-aligned quarter circles
    // (see drawCompassArc() below), so a dashed circle would otherwise need
    // chord sampling and per-frame trig. The halo under the ring is already
    // white, so a white square here restores background rather than painting a
    // hole into the map.
    //
    // Positions come off kMarkerHeadingDir, every other entry: eight points on
    // the ring, no trig, and the same table the heading glyph indexes.
    const int gap = m.ringGap;
    // `g * 16 / count` rather than a stride, so the count is free of the
    // divisors of 16 -- and it has to be, because every one of those is even
    // and four gaps on a circle read as a crosshair (MapMarkerMetrics.h).
    for (int g = 0; g < kMarkerRingGapCount; ++g) {
      const HeadingVec& at = kMarkerHeadingDir[g * 16 / kMarkerRingGapCount];
      const int gx = cx + at.dx * radius / 8;
      const int gy = cy + at.dy * radius / 8;
      renderer.fillRect(gx - gap / 2, gy - gap / 2, gap, gap, false);  // false is white
    }
  }

  if (style.head == MapFixTrust::MarkerStyle::Head::None) {
    // Nothing believable about the heading, so nothing is drawn about it. The
    // ring still says where; the centre says nothing.
    //
    // Hike would otherwise be the loudest liar here: its glyph falls back to
    // step 0 when no heading is known, which draws a hand pointing north at a
    // device that is simply sitting still. The sleep marker has made exactly
    // this argument since 2026-08-19 -- a heading with nothing behind it is a
    // claim dressed as an observation (MapMarkerMetrics.h).
    //
    // Hike keeps its dot, because the dot is position, not direction. Tourist
    // and Ride have no separate position glyph, so for them the ring and halo are
    // the whole marker -- which is correct and is what a bare ring means.
    if (mode == MapRideMode::Hike) {
      renderer.fillRoundedRect(cx - m.hikeDot / 2, cy - m.hikeDot / 2, m.hikeDot, m.hikeDot, m.hikeDot / 2,
                               Color::Black);
    }
    return;
  }

  if (style.head == MapFixTrust::MarkerStyle::Head::Wedge) {
    // One shape for all three modes, deliberately: a wedge is a statement about
    // how much is known, and that must not read differently depending on which
    // ride mode is selected.
    //
    // **Plus and minus one heading step, which is 22.5 degrees, not 11.25.**
    // The render has 16 steps and nothing finer, so a glyph aimed at exactly
    // one step already claims +-11.25 -- that claim *is* Head::Glyph. A wedge
    // narrower than one full step would say the same thing in a vaguer-looking
    // way, which is worse than either.
    //
    // Outlined, never filled. The panel is 1-bit with no alpha, so a filled
    // wedge is a solid black fan over the map exactly where the rider is trying
    // to read what is around them.
    const int stepIdx = headingStep < 16 ? headingStep : 0;
    const HeadingVec& left = kMarkerHeadingDir[(stepIdx + 15) % 16];
    const HeadingVec& right = kMarkerHeadingDir[(stepIdx + 1) % 16];
    const int reach = m.hikeHandReach;
    const int lx = cx + left.dx * reach / 8;
    const int ly = cy + left.dy * reach / 8;
    const int rx = cx + right.dx * reach / 8;
    const int ry = cy + right.dy * reach / 8;
    // Two edges and the chord that closes them: without the chord the pair
    // reads as two separate strokes rather than one region.
    renderer.drawLine(cx, cy, lx, ly, 1, true);
    renderer.drawLine(cx, cy, rx, ry, 1, true);
    renderer.drawLine(lx, ly, rx, ry, 1, true);
    if (mode == MapRideMode::Hike) {
      renderer.fillRoundedRect(cx - m.hikeDot / 2, cy - m.hikeDot / 2, m.hikeDot, m.hikeDot, m.hikeDot / 2,
                               Color::Black);
    }
    return;
  }

  if (mode == MapRideMode::Hike) {
    // Position over direction, but not direction *nowhere*: a dot for where the
    // hiker is, and a thin hand off it for which way they face -- a watch hand
    // against the ring's bezel, not a second arrow.
    //
    // The dot alone was right while the map turned track-up, because then the
    // whole picture carried the heading. With a route holding the frame the map
    // no longer turns (docs/route-navigation.md, "The decision"), so without this
    // a hiker would have no heading on screen at all.
    //
    // Drawn *before* the dot on purpose: the dot then covers the inner end, so
    // the hand grows out of a solid boss instead of meeting it at a seam.
    //
    // The hand's reach is the ring's inner edge, which keeps the whole hand
    // inside the box saveMarkerPatch() stores (MarkerMetrics::box). Anything
    // drawn past that box is not restored when the marker moves and smears a
    // trail across the map -- the reach is a correctness bound, not a style
    // choice.
    const HeadingVec& hand = kMarkerHeadingDir[headingStep < 16 ? headingStep : 0];
    const HeadingVec handPerp{-hand.dy, hand.dx};
    const int tipX = cx + hand.dx * m.hikeHandReach / 8;
    const int tipY = cy + hand.dy * m.hikeHandReach / 8;
    const int hx[4] = {
        cx + handPerp.dx * m.hikeHandHalfW / 8,
        tipX + handPerp.dx * m.hikeHandHalfW / 8,
        tipX - handPerp.dx * m.hikeHandHalfW / 8,
        cx - handPerp.dx * m.hikeHandHalfW / 8,
    };
    const int hy[4] = {
        cy + handPerp.dy * m.hikeHandHalfW / 8,
        tipY + handPerp.dy * m.hikeHandHalfW / 8,
        tipY - handPerp.dy * m.hikeHandHalfW / 8,
        cy - handPerp.dy * m.hikeHandHalfW / 8,
    };
    renderer.fillPolygon(hx, hy, 4, true);

    renderer.fillRoundedRect(cx - m.hikeDot / 2, cy - m.hikeDot / 2, m.hikeDot, m.hikeDot, m.hikeDot / 2, Color::Black);
    return;
  }

  // Tourist and ride both point at the real incoming heading, never the
  // forced-north display heading renderViewport() uses for map rotation
  // (kNoRouteDisplayHeading) -- direction of travel matters at riding speed
  // even though the map underneath stays north-up.
  const int tipLen = mode == MapRideMode::Ride ? m.rideTipLen : m.touristTipLen;
  const HeadingVec& dir = kMarkerHeadingDir[headingStep < 16 ? headingStep : 0];
  const HeadingVec perp{-dir.dy, dir.dx};

  // Vertices come from marker-ride.svg (MapMarkerShape.generated.h, baked by
  // scripts/gen_marker_shape.py), scaled by tipLen and rotated into the
  // current heading here -- see that generated file's own comment for why
  // this shape is computed at runtime rather than a baked icon.
  int xs[kMarkerArrowVertexCount];
  int ys[kMarkerArrowVertexCount];
  for (int i = 0; i < kMarkerArrowVertexCount; ++i) {
    const int forward = tipLen * kMarkerArrowForwardPermille[i] / 1000;
    const int right = tipLen * kMarkerArrowRightPermille[i] / 1000;
    xs[i] = cx + dir.dx * forward / 8 + perp.dx * right / 8;
    ys[i] = cy + dir.dy * forward / 8 + perp.dy * right / 8;
  }
  renderer.fillPolygon(xs, ys, kMarkerArrowVertexCount, true);
}

namespace {

// One design-space point, rotated about the arc centre and dropped on screen.
//
// The map is track-up, so a bearing b appears on screen at (b - heading) from
// straight up: north (b = 0) sits at -heading, and the glyph -- drawn pointing
// north in design space -- has to turn by that much. Screen y is down, so a
// visually clockwise turn by angle a maps (dx, dy) to (dx cos a - dy sin a,
// dx sin a + dy cos a); with a = -theta that is the pair below. Callers pass
// cos/sin of theta so the trig is paid once per frame, not per point.
void compassPoint(int centreX, int centreY, int designX, int designY, float cosTheta, float sinTheta, int& outX,
                  int& outY) {
  const float dx = static_cast<float>(designX - kCompassArcCx);
  const float dy = static_cast<float>(designY - kCompassArcCy);
  outX = centreX + static_cast<int>(std::lround(dx * cosTheta + dy * sinTheta));
  outY = centreY + static_cast<int>(std::lround(-dx * sinTheta + dy * cosTheta));
}

// One open arc, start to end degrees, drawn as kCompassArcSegments straight
// chords -- GfxRenderer::drawArc only draws axis-aligned quarter-circles, and
// this glyph's arcs start/end at arbitrary angles (130/230, 310/50), so they
// have to be sampled by hand. Canvas angle convention: 0 = +x (right), 90 =
// +y (down), matching plain cos/sin with no axis flip since screen y is
// already down.
void drawCompassArc(GfxRenderer& renderer, int cx, int cy, int radius, float startDeg, float endDeg, int lineWidth) {
  constexpr float kDegToRad = 3.14159265f / 180.0f;
  int prevX = cx + static_cast<int>(std::lround(radius * std::cos(startDeg * kDegToRad)));
  int prevY = cy + static_cast<int>(std::lround(radius * std::sin(startDeg * kDegToRad)));
  for (int i = 1; i <= kCompassArcSegments; ++i) {
    const float t = static_cast<float>(i) / static_cast<float>(kCompassArcSegments);
    const float deg = startDeg + (endDeg - startDeg) * t;
    const int x = cx + static_cast<int>(std::lround(radius * std::cos(deg * kDegToRad)));
    const int y = cy + static_cast<int>(std::lround(radius * std::sin(deg * kDegToRad)));
    renderer.drawLine(prevX, prevY, x, y, lineWidth, true);
    prevX = x;
    prevY = y;
  }
}

// Static thresholds, no hysteresis: unlike the WiFi indicator's
// barsForRssi() (CrossPointWebServerActivity.cpp:53), this header redraws
// only on a map redraw (not continuously), so there is no per-frame flicker
// for hysteresis to guard against. Same dBm bands as that WiFi indicator --
// BLE and WiFi share the 2.4 GHz band, so the same signal-to-bars mapping
// reads right for both.
int bleBarsForRssi(int8_t rssi) {
  static constexpr int kThresholdsDbm[] = {-85, -75, -65, -55};
  int bars = 0;
  for (int threshold : kThresholdsDbm) {
    if (rssi >= threshold) ++bars;
  }
  return bars;
}

}  // namespace

void MapActivity::busyRect(int& x, int& y, int& w, int& h) const {
  w = kBusySize;
  h = kBusySize;
  x = renderer.getScreenWidth() - kBusyMarginRight - w;
  y = renderer.getScreenHeight() - kBusyMarginBottom - h;
}

// White box, black border, black hourglass: two triangles meeting at a waist.
// Deliberately not text -- it needs no translation and stays legible at 34 px.
void MapActivity::drawBusyBadge() {
  int x, y, w, h;
  busyRect(x, y, w, h);

  // Opaque, like the compass halo: this lands on live map lines, not margin.
  renderer.fillRect(x, y, w, h, false);
  renderer.drawRect(x, y, w, h, kBusyBorder, true);

  const int left = x + kBusyGlassInset;
  const int right = x + w - kBusyGlassInset;
  const int top = y + kBusyGlassInset;
  const int bottom = y + h - kBusyGlassInset;
  const int midX = (left + right) / 2;
  const int midY = (top + bottom) / 2;

  const int upperX[3] = {left, right, midX};
  const int upperY[3] = {top, top, midY};
  renderer.fillPolygon(upperX, upperY, 3, true);
  const int lowerX[3] = {left, right, midX};
  const int lowerY[3] = {bottom, bottom, midY};
  renderer.fillPolygon(lowerX, lowerY, 3, true);
}

// Ground distance the bar's five segments and the marks under them stand
// for, at the current zoom step's mpp (MapViewport::kZoomLadder). Bottom-left,
// the one corner GUI.drawButtonHints() leaves clear on this side of the
// screen -- its box row starts at x=25 (BaseTheme.cpp's x4ButtonPositions),
// so the bar sits left of that, and kScaleMarginBottom mirrors the busy
// badge's own margin to clear the same band from above.
namespace {

// The scale bar's numbers are drawn straight onto the map, and the map under
// them is whatever happens to be there: a built-up stipple tone, a road casing,
// a contour. Measured on an X4 Pro panel 2026-09-15 over Vinosady -- a road ran
// through the `0` and a thick one through `km`, and the row was unreadable in
// places.
//
// Same answer place names already use (MapLabels.cpp, kHaloRing): the string in
// white around itself, then black on top. A halo rather than a white plate
// because only the pixels the digits need are knocked out, so the map keeps
// showing through between them -- the bar's own box is reserved against labels
// and marks, but roads still draw under it by design, and a plate would erase
// them.
//
// 2, which is the number this project already uses everywhere a white outline
// keeps text off the map: data/mapstyle.json sets `label_halo_px: 2` for place
// names and for contour heights, and `halo_px: 2` for the route's junction
// dots. A 1 px ring was tried first and measured on an X4 Pro panel the same
// day -- it is visible and it is not enough against a built-up stipple, whose
// dots are themselves 1 px on a 1 px pitch. This is a fixed 10 pt UI face at one
// size rather than a style-driven label, so the radius is a constant here rather
// than a style field; it is the style's value, not an independent one.
constexpr int kScaleHaloDx[8] = {-1, 1, 0, 0, -1, 1, -1, 1};
constexpr int kScaleHaloDy[8] = {0, 0, -1, 1, -1, -1, 1, 1};
constexpr int kScaleHaloPx = 2;

void drawHaloedScaleText(GfxRenderer& renderer, const int x, const int y, const char* text) {
  // Ring by ring outward, same shape as MapLabels' halo loop: the offsets are
  // scaled by the radius rather than the ring being recomputed, so a wider halo
  // costs one more pass and no new table.
  for (int radius = 1; radius <= kScaleHaloPx; ++radius) {
    for (int i = 0; i < 8; ++i) {
      renderer.drawText(UI_10_FONT_ID, x + kScaleHaloDx[i] * radius, y + kScaleHaloDy[i] * radius, text, false);
    }
  }
  renderer.drawText(UI_10_FONT_ID, x, y, text, true);
}

}  // namespace

MapActivity::ScaleBarLayout MapActivity::scaleBarLayout() const {
  ScaleBarLayout layout;
  const double mpp = MapViewport::kZoomLadder[zoomStep()].mpp;
  layout.niceMeters = niceScaleValue(kScaleTargetPx * mpp);
  layout.totalPx = static_cast<int>(lround(layout.niceMeters / mpp));
  layout.useKm = layout.niceMeters >= 1000.0;

  // Stacked bottom-up from the same clearance line the busy badge uses
  // (kScaleMarginBottom, mirroring kBusyMarginBottom): label text bottom
  // lands exactly there, with the ticks and bar above it -- not below, or
  // the labels would draw into GUI.drawButtonHints' band.
  layout.clearanceY = renderer.getScreenHeight() - kScaleMarginBottom;
  layout.labelY = layout.clearanceY - renderer.getLineHeight(UI_10_FONT_ID);
  layout.tickBottom = layout.labelY - 2;
  layout.barBottom = layout.tickBottom - kScaleTickHeight;
  layout.barTop = layout.barBottom - kScaleBarHeight;
  layout.tickTop = layout.barTop - kScaleTickHeight;
  return layout;
}

Rect MapActivity::mapScaleRect() const {
  const ScaleBarLayout layout = scaleBarLayout();
  // Grown by the halo radius on every side. The `0` is left-aligned on the bar's
  // first tick and the last mark right-aligned on its last, so without this the
  // outermost ring of their white outline falls outside the reserved box and a
  // place name could be placed onto pixels the bar is about to knock out.
  const int pad = kScaleHaloPx;
  return Rect{kScaleMarginLeft - pad, layout.tickTop - pad, layout.totalPx + 2 * pad,
              layout.clearanceY - layout.tickTop + 2 * pad};
}

// The notice's branch decision, in one place. The frame turns the answer into
// text; the main task compares it against the last one to decide whether the
// panel is out of date. Two copies of this ladder would drift the first time
// one of them moved, and the drift would be invisible -- the panel would simply
// stop being asked to redraw.
MapActivity::NoDataVariant MapActivity::noDataVariantFor(bool cardReady, bool linkUp, bool radioOff, bool autoSyncOn,
                                                         uint32_t pending, uint32_t retryMs) {
  if (!cardReady) return NoDataVariant::NoCard;
  if (linkUp && pending > 0) return NoDataVariant::Fetching;
  // Before linkUp: the link is still there for the tick in which the radio goes.
  if (radioOff) return autoSyncOn ? NoDataVariant::RadioOff : NoDataVariant::AutoSyncOff;
  if (linkUp && autoSyncOn) return retryMs != 0 ? NoDataVariant::RetryPending : NoDataVariant::AutoSyncOn;
  if (linkUp) return NoDataVariant::AutoSyncOff;
  return NoDataVariant::NoLink;
}

void MapActivity::refreshNoDataState() {
  // Nothing to publish unless the last frame actually drew the notice -- which
  // is almost never: a drawn map, the overview, a popup. It keeps the walk over
  // MISSING_TILES (up to 200 entries) off the ordinary tick.
  // The whole-route picture leaves the flag set, and the frame asked for below would
  // replace it with the map.
  if (!noDataNoticeShown_ || overviewShown_) {
    noDataRetryMs_ = 0;
    return;
  }
  const uint32_t now = millis();
  if (noDataPollMs_ != 0 && static_cast<int32_t>(now - noDataPollMs_) < 0) return;
  noDataPollMs_ = now + kNoDataPollMs;

  // Main task only, and only with no frame in flight (see the caller). The
  // frame must not walk MISSING_TILES itself -- noDataRetryMs_'s comment has
  // the reason -- and it must not read lastTileRange_ while the render task is
  // writing it.
  //
  // Restricted to the tiles the last frame drew: the store spans a whole ride,
  // so its soonest retry can belong to ground the rider left an hour ago.
  const uint32_t was = noDataRetryMs_;
  noDataRetryMs_ = lastTileRange_.valid
                       ? MISSING_TILES.msUntilNextRetryIn(lastTileRange_.z, lastTileRange_.col0, lastTileRange_.row0,
                                                          lastTileRange_.col1, lastTileRange_.row1, now)
                       : 0;

  // **And ask for the frame that shows what changed.** A full compose happens
  // only on MapFollow::Action::ReAnchor; Skip and MoveMarker never call
  // composeViewport() (applyFix()). So a rider who stops -- which is what you
  // do when the screen is blank -- gets one frame and then nothing, and the
  // panel keeps whatever sentence it had.
  //
  // Measured on an X4 Pro, 2026-11-15, with an earlier version of this that
  // fired only when the countdown appeared: the panel sat on "Your phone is
  // sending it now (3)" while all three of those tiles were refused over the
  // radio a minute later. The right trigger is the line changing, not one
  // branch of it arming.
  //
  // Variant changes only, never the ticking minutes: a redraw a minute on
  // e-ink is not worth a number nobody is watching.
  const NoDataVariant variant = noDataVariantFor(
      Storage.ready(),
      placeFetchStarting() || (bleInUse_ && freeink::BlePositionServer::getInstance().connIntervalMs() != 0),
      radioKeptOff(), SETTINGS.mapAutoSyncTiles != 0, autoSyncPending_, noDataRetryMs_);
  if (variant != noDataVariant_) {
    LOG_DBG(kLogTag, "no-data notice: line changed (%u -> %u), asking for a frame",
            static_cast<unsigned>(noDataVariant_), static_cast<unsigned>(variant));
    noDataVariant_ = variant;
    // This frame reads the card, so it shows every tile that has landed. The redraw
    // they are owed would be the same picture a few seconds later.
    if (!transfer_.status().active) arrivalRedrawDueMs_ = 0;
    requestFrame(FrameRequest::Current);
  }
}

void MapActivity::drawNoDataNotice(uint32_t missingMask, const MapViewport::TileRange& range) {
  const uint32_t tileCount = range.count();
  // Published for refreshNoDataState(): every early return here means the
  // main task has nothing to compute for this screen.
  noDataNoticeShown_ = false;
  // **A range CAN exceed kMaxTiles, and the mask is what bounds this.** An
  // X4 Pro in Hike mode at rung 6 logged `tile range 1119..1122 x 708..712 =
  // 20 tiles, over the 3x3 worst case` on 2026-11-15, and composeViewport()
  // only LOGS that -- it draws the frame anyway. So the guard cannot be
  // kMaxTiles and cannot be dropped either: `unavailableMask()` carries one
  // bit per tile for index < 32 (MapTileSource), so past 32 the "every tile
  // missing" question has no answer in it, and `1u << 32` is undefined on top.
  // A review called this arm dead on the strength of a bail-out in
  // composeViewport() that is not there; the board settled it.
  if (tileCount == 0 || tileCount > 32u) return;
  // Every tile, not most of them: a partially drawn map explains itself, and a
  // box over one hole would cover the map the rider does have. kMaxTiles is 16,
  // so the shift cannot reach the width of the type.
  const uint32_t allMissing = (tileCount == 32u) ? 0xFFFFFFFFu : ((1u << tileCount) - 1u);
  if ((missingMask & allMissing) != allMissing) return;
  noDataNoticeShown_ = true;

  auto& ble = freeink::BlePositionServer::getInstance();
  const bool linkUp = placeFetchStarting() || (bleInUse_ && ble.connIntervalMs() != 0);
  // A card that never mounted says so, and is told apart from unbuilt ground.
  // A card pulled MID-RIDE is not -- see the limit below.
  //
  // `Storage.ready()` is SDCardManager::initialized, set by begin() and by
  // shutdown()/detachFilesystemForRawAccess(), none of which runs on a ride.
  // So it answers "the card mounted at boot", which is the never-mounted case
  // exactly. Plain bool, free to read from the render task.
  //
  // **An exists() probe does not close the gap, which is why there is not
  // one.** SdFat answers a directory lookup out of FsCache when the sector is
  // already resident, with no SPI transaction at all (FsCache::prepare(), the
  // `m_sector != sector` branch), and a failed read never updates `m_sector`
  // -- so the root sector stays cached after the card is gone and the probe
  // keeps answering true. A 1 Hz version of it bought that wrong answer plus
  // an SD lookup every second on a screen whose power story counts SD traffic
  // per minute (docs/power-idle-sleep.md).
  //
  // **The limit, written down rather than papered over**: with the card pulled
  // mid-ride every tile fails to open, which is pixel-for-pixel what riding
  // onto unbuilt ground looks like, and this notice tells that rider the
  // device is fine. Telling the two apart needs MapTileSource to report *why*
  // an open failed -- I/O error against not-found -- which it does not today.
  const bool cardReady = Storage.ready();

  char fetching[48];
  char retry[48];
  const char* action = nullptr;
  const char* extra = nullptr;
  // No minutes anywhere unless the device knows one. The only figure anybody
  // had written down was the 20 to 40 minutes a WHOLE CITY takes on the sync
  // screen, and one screenful is a reactive-sync tile of 6 kB to 75 kB over a
  // link measured at 8.9 kB/s -- forty times smaller (docs/missing-tiles.md).
  // The one honest number here is the refusal schedule.
  //
  // **The countdown belongs to the range the main task last saw**, and this
  // frame may be the one that moves. lastTileRange_ still holds the PREVIOUS
  // frame's range here (the snapshot further down updates it), so a mismatch
  // means the published figure was computed somewhere else. Measured on an X4
  // Pro, 2026-11-15: parked over the Black Sea until the retry line appeared,
  // then jumped 500 km east to ground nothing had asked for, and the first
  // frame there printed the same countdown.
  const bool retryIsForThisRange = lastTileRange_.valid && lastTileRange_.z == range.z &&
                                   lastTileRange_.col0 == range.col0 && lastTileRange_.row0 == range.row0 &&
                                   lastTileRange_.col1 == range.col1 && lastTileRange_.row1 == range.row1;
  const uint32_t waitMs = retryIsForThisRange ? noDataRetryMs_ : 0;
  const NoDataVariant variant =
      noDataVariantFor(cardReady, linkUp, radioKeptOff(), SETTINGS.mapAutoSyncTiles != 0, autoSyncPending_, waitMs);
  // What the panel says from now on, so refreshNoDataState() does not order the same
  // picture again because the last notice, a while ago, said something else.
  noDataVariant_ = variant;
  switch (variant) {
    case NoDataVariant::NoCard:
      action = tr(STR_MAP_NO_DATA_NO_CARD);
      extra = tr(STR_MAP_NO_DATA_CHECK_CARD);
      break;
    case NoDataVariant::Fetching:
      // The count is the honest part: it says the device asked for something
      // specific and is waiting, rather than that it is thinking.
      snprintf(fetching, sizeof(fetching), "%s (%d)", tr(STR_MAP_NO_DATA_FETCHING), static_cast<int>(autoSyncPending_));
      action = fetching;
      break;
    case NoDataVariant::RetryPending:
      // A refused tile is the phone's 404 against the CDN, which is also what
      // queues the build (../../../docs/tile-autobuild.md). So "not built yet"
      // is the truth and the wait is scheduled.
      if (waitMs < 60u * 1000u) {
        action = tr(STR_MAP_NO_DATA_RETRY_SOON);
      } else {
        snprintf(retry, sizeof(retry), tr(STR_MAP_NO_DATA_RETRY_MIN), static_cast<int>(waitMs / 60000u));
        action = retry;
      }
      break;
    case NoDataVariant::AutoSyncOn:
      action = tr(STR_MAP_NO_DATA_AUTO_ON);
      break;
    case NoDataVariant::AutoSyncOff:
      // Autosync is off by default and spends the rider's mobile data, so the
      // notice says it is off rather than quietly turning it on -- and still
      // names the screen that works without it.
      action = tr(STR_MAP_NO_DATA_AUTO_OFF);
      extra = tr(STR_MAP_NO_DATA_ASK_PHONE);
      break;
    case NoDataVariant::NoLink:
      action = tr(STR_MAP_NO_DATA_CONNECT);
      break;
    case NoDataVariant::RadioOff:
      // The tiles are on the missing list already, which is what that screen works
      // through.
      action = tr(STR_MAP_NO_DATA_ASK_PHONE);
      break;
    case NoDataVariant::None:
      return;
  }
  // Last line whenever the device really is fine, because the fear this notice
  // exists to answer is "I bought a broken device". With the card unreadable it
  // would be a lie, so that branch does without it.
  const char* reassurance = cardReady ? tr(STR_MAP_NO_DATA_WORKS) : nullptr;

  // One step down from the screens this borrows its shape from
  // (composeLoadingTiles uses UI_12 over UI_10). This box sits on a working
  // map rather than replacing it, and at UI_12/UI_10 it read as an alert.
  // Maintainer's call, 2026-11-14.
  const char* title = tr(STR_MAP_NO_DATA_TITLE);
  constexpr int kTitleFont = UI_10_FONT_ID;
  constexpr int kBodyFont = SMALL_FONT_ID;
  const int titleH = renderer.getLineHeight(kTitleFont);
  const int lineH = renderer.getLineHeight(kBodyFont);
  constexpr int kPadX = 12;
  constexpr int kPadY = 10;
  constexpr int kGap = 3;

  // Clear of the side hints, which are painted AFTER this box in the same frame
  // (drawMapButtonHints(), further down composeViewport). So the hints would
  // survive an unclamped box; what would not is the chrome snapshot taken
  // between the two -- captureRegion(chromeSide_[i], ...) would store the notice's
  // white fill as if it were map pixels, and the next swapChrome() on a
  // touch-lock toggle would paint that box back into the hint band.
  //
  // Taken from the theme's box columns rather than kSideHintReservedPx, which was
  // read off an X4 screenshot and does not follow `sideButtonHintsWidth` when a
  // panel scales it -- 1 px of overlap on the T5 S3 Pro at the clamp limit. The
  // columns describe both layouts (stacked right, or one per edge on the X3 and
  // the X4 Pro) and are there whether or not the boxes are drawn, so the notice
  // keeps one width across a lock toggle. The box is centred, so the wider edge
  // decides; the constant stays as a floor.
  int insetLeft = 0, insetRight = 0;
  sideHintEdgeInsets(insetLeft, insetRight);
  const int screenW = renderer.getScreenWidth();
  const int sideReserved = std::max(kSideHintReservedPx, std::max(insetLeft, insetRight));
  const int maxBoxW = screenW - 2 * (sideReserved + 4);
  const int maxTextW = maxBoxW - 2 * kPadX;

  // Each line is fitted to that interior rather than merely measured. Clamping
  // the BOX alone does not clamp the text: every line is centred, so a line
  // wider than the interior spills out of the white fill on both sides, onto
  // the hatch it exists to cover and under the side hints. English fits on
  // every panel today with 380 px to spare; a German or Russian translation of
  // these strings runs 30-40 % longer and would not.
  char titleFit[56];
  char actionFit[56];
  char extraFit[56];
  char reassuranceFit[56];
  // Measured with the fonts that draw, not the ones this box used before the
  // step-down: SMALL is 0.82x UI_10 and ubuntu_10_bold 0.83x ubuntu_12_bold,
  // so fitting against the larger pair truncated lines that fit perfectly well
  // -- which is exactly the long-translation case this function exists for.
  title = fitTextToWidth(kTitleFont, title, maxTextW, titleFit, sizeof(titleFit), EpdFontFamily::BOLD);
  action = fitTextToWidth(kBodyFont, action, maxTextW, actionFit, sizeof(actionFit));
  extra = fitTextToWidth(kBodyFont, extra, maxTextW, extraFit, sizeof(extraFit));
  reassurance = fitTextToWidth(kBodyFont, reassurance, maxTextW, reassuranceFit, sizeof(reassuranceFit));

  int bodyLines = 1;  // action
  if (extra != nullptr) ++bodyLines;
  if (reassurance != nullptr) ++bodyLines;

  int textW = renderer.getTextWidth(kTitleFont, title, EpdFontFamily::BOLD);
  for (const char* line : {action, extra, reassurance}) {
    if (line == nullptr) continue;
    const int w = renderer.getTextWidth(kBodyFont, line);
    if (w > textW) textW = w;
  }

  const int boxW = textW + 2 * kPadX;
  const int boxH = titleH + bodyLines * (lineH + kGap) + 2 * kPadY;
  const int boxX = (screenW - boxW) / 2;
  // Above the marker rather than centred on the panel: the marker is the one
  // thing on this frame that is working, and covering it would say the opposite
  // of what the text says.
  const int contentTop = mapContentTop();
  int boxY = contentTop + (MapViewport::markerYForStep(markerStep()) - contentTop - boxH) / 2;
  if (boxY < contentTop + 8) boxY = contentTop + 8;

  // Opaque, with a frame: the hatch runs under it, and text straight on hatch
  // is unreadable on the panel at this stroke weight.
  renderer.fillRect(boxX, boxY, boxW, boxH, false);
  renderer.drawRect(boxX, boxY, boxW, boxH, 2, true);

  // Centred in the BOX, not on the panel -- drawCenteredText() uses the screen
  // width and knows nothing about boxW.
  auto drawLine = [&](int fontId, int y, const char* text, EpdFontFamily::Style style) {
    const int w = renderer.getTextWidth(fontId, text, style);
    renderer.drawText(fontId, boxX + (boxW - w) / 2, y, text, true, style);
  };

  int y = boxY + kPadY;
  drawLine(kTitleFont, y, title, EpdFontFamily::BOLD);
  y += titleH + kGap;
  drawLine(kBodyFont, y, action, EpdFontFamily::REGULAR);
  y += lineH + kGap;
  if (extra != nullptr) {
    drawLine(kBodyFont, y, extra, EpdFontFamily::REGULAR);
    y += lineH + kGap;
  }
  if (reassurance != nullptr) drawLine(kBodyFont, y, reassurance, EpdFontFamily::REGULAR);
}

// Returns `text` when it already fits `maxWidth`, otherwise a truncated copy in
// `buf` ending in an ellipsis. nullptr in, nullptr out.
//
// GfxRenderer::truncatedText() does the same job and is not used here: it
// builds std::strings and concatenates one per loop iteration, which is heap
// traffic on the render task during compose (CLAUDE.md's string policy). The
// price of the stack version is a different ellipsis -- "..." against that
// one's U+2026 -- because the 8 pt body face is not guaranteed to carry the
// single glyph.
//
// Cuts on a UTF-8 character boundary: trimming to a byte count alone can leave
// half a multi-byte sequence, which the font renderer draws as a replacement
// glyph or nothing at all. Continuation bytes are 0b10xxxxxx.
const char* MapActivity::fitTextToWidth(int fontId, const char* text, int maxWidth, char* buf, size_t bufSize,
                                        EpdFontFamily::Style style) const {
  if (text == nullptr) return nullptr;
  if (maxWidth <= 0 || bufSize < 8) return text;
  if (renderer.getTextWidth(fontId, text, style) <= maxWidth) return text;

  static constexpr char kEllipsis[] = "...";
  size_t len = strlen(text);
  if (len >= bufSize) len = bufSize - 1;
  while (len > 0) {
    --len;
    while (len > 0 && (static_cast<unsigned char>(text[len]) & 0xC0) == 0x80) --len;
    if (len + sizeof(kEllipsis) > bufSize) continue;
    memcpy(buf, text, len);
    memcpy(buf + len, kEllipsis, sizeof(kEllipsis));
    if (renderer.getTextWidth(fontId, buf, style) <= maxWidth) return buf;
  }
  // Even the ellipsis alone is too wide for the box: draw nothing rather than
  // one dot hanging in the middle of it.
  buf[0] = '\0';
  return buf;
}

void MapActivity::drawMapScale() {
  const ScaleBarLayout layout = scaleBarLayout();
  const double niceMeters = layout.niceMeters;
  const int totalPx = layout.totalPx;
  const bool useKm = layout.useKm;
  const int labelY = layout.labelY;
  const int tickBottom = layout.tickBottom;
  const int barTop = layout.barTop;
  const int tickTop = layout.tickTop;

  // Edges computed from the same total rather than a fixed per-segment
  // pixel width, so five segments always add up to exactly totalPx with no
  // rounding gap or overlap at the last one.
  int edgeX[kScaleSegments + 1];
  for (int i = 0; i <= kScaleSegments; ++i) {
    edgeX[i] = kScaleMarginLeft + static_cast<int>(lround(static_cast<double>(i) * totalPx / kScaleSegments));
  }

  for (int i = 0; i < kScaleSegments; ++i) {
    const bool black = (i % 2) == 0;
    renderer.fillRect(edgeX[i], barTop, edgeX[i + 1] - edgeX[i], kScaleBarHeight, black);
  }
  renderer.drawRect(edgeX[0], barTop, totalPx, kScaleBarHeight, true);

  for (int i = 0; i <= kScaleSegments; ++i) {
    renderer.drawLine(edgeX[i], tickTop, edgeX[i], tickBottom, 1, true);
  }

  // Labels, built and measured before any is drawn: a narrow segment at a
  // loose zoom rung can make adjacent numbers wider than the gap between
  // their ticks -- confirmed on hardware 2026-08-11 (CMD:SCREENSHOT at
  // mpp=20), the marks ran together into unreadable overlap. 0 and the final
  // mark always draw -- they are the two numbers a rider actually needs, the
  // endpoints of what the bar covers. An interior mark draws only if it
  // clears both its drawn neighbour to the left and the final label's own
  // left edge; otherwise its tick stays but its number is dropped rather
  // than smeared into the next one.
  char marks[kScaleSegments + 1][16];
  int textX[kScaleSegments + 1];
  int textWidths[kScaleSegments + 1];
  for (int i = 0; i <= kScaleSegments; ++i) {
    if (i == kScaleSegments) {
      char value[12];
      formatScaleMark(useKm ? niceMeters / 1000.0 : niceMeters, value, sizeof(value));
      snprintf(marks[i], sizeof(marks[i]), "%s %s", value, useKm ? "km" : "m");
    } else {
      const double markValue = static_cast<double>(i) * niceMeters / kScaleSegments;
      formatScaleMark(useKm ? markValue / 1000.0 : markValue, marks[i], sizeof(marks[i]));
    }
    textWidths[i] = renderer.getTextWidth(UI_10_FONT_ID, marks[i]);
    textX[i] = edgeX[i] - textWidths[i] / 2;
  }
  // The two ends stay inside the bar's own span, not centred on their tick --
  // "0" cannot draw left of the margin and the final mark cannot run past
  // the bar's right edge.
  textX[0] = edgeX[0];
  textX[kScaleSegments] = edgeX[kScaleSegments] - textWidths[kScaleSegments];

  constexpr int kLabelGap = 3;
  drawHaloedScaleText(renderer, textX[0], labelY, marks[0]);
  int lastLabelRight = textX[0] + textWidths[0];
  for (int i = 1; i < kScaleSegments; ++i) {
    const bool clearsPrev = textX[i] >= lastLabelRight + kLabelGap;
    const bool clearsFinal = textX[i] + textWidths[i] + kLabelGap <= textX[kScaleSegments];
    if (!clearsPrev || !clearsFinal) continue;  // tick stays; number would overlap a neighbour
    drawHaloedScaleText(renderer, textX[i], labelY, marks[i]);
    lastLabelRight = textX[i] + textWidths[i];
  }
  drawHaloedScaleText(renderer, textX[kScaleSegments], labelY, marks[kScaleSegments]);
}

void MapActivity::showBusy() {
  kickFullClock();
  // Since T-2024 the rider can press a button in the middle of a compose -- that
  // is the point of the change -- and the compose owns the framebuffer while it
  // runs. Stamping the badge into it underneath would tear the very frame the
  // rider is waiting for, and that frame announces itself by appearing.
  if (frameInFlight()) return;
  // One badge per burst. Three quick zoom presses are one redraw, so they must
  // also be one refresh -- the badge from the first press is still on screen
  // and says the same thing.
  if (busyShown_) return;

  int x, y, w, h;
  busyRect(x, y, w, h);
  drawBusyBadge();
  // Windowed: the rest of the panel keeps the map that is already on it. A
  // full refresh here would cost the same waveform time and throw the picture
  // away twice.
  if (!queueWindow(x, y, w, h, PowerTelemetry::WindowSite::Chrome)) {
    LOG_ERR(kLogTag, "busy badge window rejected: %d,%d %dx%d", x, y, w, h);
    return;
  }
  busyShown_ = true;
}

void MapActivity::maybeAutoSyncTiles() {
  // Cleared unconditionally: this is a snapshot of one frame's hatching, and a
  // want kept across minutes would fire an ask for tiles the rider has since
  // ridden away from. The next frame over a gap hatches again and asks again --
  // there is nothing to remember.
  uint32_t want = autoSyncWantCount_;
  autoSyncWantCount_ = 0;
  // The last tiles landed and the panel still shows their hatch, for the 5 s that
  // coalesce a burst. lastTileRange_ is of that old frame, and the phone would be
  // told to send them all again. Seen in the simulator on a fetch that outlived the
  // one-minute cap, 2026-12-29. Not while bytes move: then the redraw waits for them
  // without a bound, and only an ask of ours can time that out (expireAutoSync()).
  if (arrivalRedrawDueMs_ != 0 && !transfer_.status().active) return;
  // Nor when the radio is about to go down under the answer.
  if (radioKeptOff()) return;

  if (want == 0) {
    // The common case: MapFollow::Action::MoveMarker slid the marker with no
    // re-render (applyFix()), so nothing hatched this tick. Fall back to the
    // last reset's own mask re-checked against the clock, instead of waiting
    // for the next full re-render -- see recheckHatchedTiles() for why that
    // wait can run to 15+ minutes on a straight leg with a route loaded.
    want = recheckHatchedTiles();
    if (want == 0) return;
  }

  // Stale tiles are NOT counted here, and that is the design rather than an
  // omission. A stale tile is one the phone found by reading the index, so the
  // phone already knows which tile and which content id to fetch -- it pushes
  // it unasked, on the transfer channel this screen already accepts pushes on
  // (docs/tile-freshness.md, ../../docs/ble-map-transfer-protocol.md). Asking
  // for it again would mean the device relaying back a list the phone wrote.

  if (SETTINGS.mapAutoSyncTiles == 0) return;
  // One ask at a time. A second ask while the first is still being answered
  // would double-count the settle arithmetic and ask for tiles already on the
  // wire.
  if (autoSyncPending_ > 0) return;

  const uint32_t now = millis();
  if (autoSyncNextAskMs_ != 0 && now < autoSyncNextAskMs_) return;

  // Nobody to ask. Not an error and not worth a line on screen: the rider
  // turned this on and rode out of range of their own phone, which is the
  // normal end of a ride.
  if (!freeink::BlePositionServer::getInstance().isCommandSubscribed()) return;

  askForViewportTiles(want);
}

uint32_t MapActivity::recheckHatchedTiles() const {
  // Same scope as a fresh hatch: an overview or the observation screen has no
  // autosync, and lastTileRange_ is left stale rather than cleared while
  // either is up (only renderViewport() writes it), so it must not be trusted
  // here just because valid is still true. A place being fetched is the exception:
  // its tiles may need a second ask, once the server has built them.
  if ((screenMode_ != MapScreenMode::Follow && !placeFetch_.active()) || overviewShown_) return 0;
  if (!lastTileRange_.valid || lastTileRange_.unavailableMask == 0) return 0;

  const MapViewport::TileRange range{lastTileRange_.z, lastTileRange_.col0, lastTileRange_.row0, lastTileRange_.col1,
                                     lastTileRange_.row1};
  const uint32_t now = millis();
  // Same walk and the same 32-tile cap as drawMapLayers()'s hatch loop -- the
  // mask is one bit per index and never carried more than that to begin with.
  uint32_t fetchable = 0;
  for (uint32_t index = 0; index < range.count() && index < 32; ++index) {
    if ((lastTileRange_.unavailableMask & (1u << index)) == 0) continue;
    if (!MISSING_TILES.isRefused(range.z, range.colAt(index), range.rowAt(index), now)) ++fetchable;
  }
  return fetchable;
}

void MapActivity::askForViewportTiles(uint32_t count) {
  // Unsolicited indication on the command channel, the same mechanism
  // TileSyncActivity::askForTiles() uses. Its return value is not evidence a
  // phone heard it -- NimBLE accepts a line into its one-slot queue with
  // nobody subscribed -- which is why the caller checks isCommandSubscribed()
  // first and why the ask expires (expireAutoSync()).
  //
  // `view` is what separates this from the sync screen's ask: answer from
  // `tiles`, the tiles on screen right now, not the whole `missing` list.
  char line[48];
  snprintf(line, sizeof(line), "NEED_TILES %lu fmt %u view", static_cast<unsigned long>(count),
           static_cast<unsigned>(MapTileReader::kFormatVersion));
  if (!freeink::BlePositionServer::getInstance().sendCommandReply(line)) {
    LOG_ERR(kLogTag, "autosync: NEED_TILES not delivered");
    return;
  }

  const uint32_t now = millis();
  autoSyncPending_ = count;
  autoSyncArrived_ = false;
  autoSyncDeadlineMs_ = now + kAutoSyncQuietMs;
  // The baseline the quiet timer measures against. Taken now, so a transfer
  // already in flight for something else does not read as this ask's progress.
  lastTransferProgress_ = transfer_.status().completedBytes + transfer_.status().received;
  // From the ask, not from when it settles: the cap is on how often the device
  // may start a conversation, and a slow transfer already blocks the next ask
  // through autoSyncPending_.
  autoSyncNextAskMs_ = now + kAutoSyncIntervalMs;
  LOG_INF(kLogTag, "autosync: asked for %lu tiles on screen", static_cast<unsigned long>(count));
}

void MapActivity::sendViewportDiagonalIfChanged() {
  const bool subscribed = freeink::BlePositionServer::getInstance().isCommandSubscribed();
  if (!subscribed) {
    // Not an error -- the rider may not have the app open. The reconnect
    // edge below is what makes sure the phone gets a fresh value once it is.
    lastDiagSubscribed_ = false;
    return;
  }

  const uint8_t step = zoomStep();
  const bool justSubscribed = !lastDiagSubscribed_;
  lastDiagSubscribed_ = true;
  if (step == lastSentDiagZoomStep_ && !justSubscribed) return;

  // mpp is ground metres per pixel at this rung; the diagonal in pixels is
  // fixed by the panel's own resolution, orientation-aware on purpose so a
  // future landscape or higher-res device (X4 Pro, X3, ...) needs no change
  // here -- see MapActivity.cpp's other renderer.getScreenWidth()/Height()
  // call in renderViewport(), same reasoning.
  const double mpp = MapViewport::kZoomLadder[step].mpp;
  const double widthPx = static_cast<double>(renderer.getScreenWidth());
  const double heightPx = static_cast<double>(renderer.getScreenHeight());
  const double diagonalM = mpp * std::sqrt(widthPx * widthPx + heightPx * heightPx);

  char line[32];
  snprintf(line, sizeof(line), "DIAG_M %.1f", diagonalM);
  if (!freeink::BlePositionServer::getInstance().sendCommandReply(line)) {
    LOG_ERR(kLogTag, "DIAG_M not delivered");
    return;
  }
  lastSentDiagZoomStep_ = step;
}

void MapActivity::drainTransferredTiles() {
  const MapTransferReceiver::Status transfer = transfer_.status();
  if (!transfer.lastTileValid || transfer.tileSeq == lastClearedTileSeq_) return;
  lastClearedTileSeq_ = transfer.tileSeq;

  // Before the missing-list check below, because a stale tile was never on that
  // list: it opened fine, so nothing ever hatched it. This is also what arms
  // the ping-pong guard -- a tile reported stale again after arriving here is
  // one the fetch did not fix, and StaleTilesList gives up on it.
  const bool wasStale = staleTiles_.contains(transfer.lastTile.z, transfer.lastTile.col, transfer.lastTile.row);
  if (wasStale) {
    staleTiles_.onArrived(transfer.lastTile.z, transfer.lastTile.col, transfer.lastTile.row);
    LOG_INF(kLogTag, "freshness: z%u %lu/%lu replaced", static_cast<unsigned>(transfer.lastTile.z),
            static_cast<unsigned long>(transfer.lastTile.col), static_cast<unsigned long>(transfer.lastTile.row));
    // Every arrival owes a redraw -- the panel is showing the old tile.
    arrivalRedrawDueMs_ = millis() + kArrivalRedrawSettleMs;
    if (autoSyncPending_ > 0) {
      --autoSyncPending_;
      autoSyncArrived_ = true;
      if (autoSyncPending_ == 0) autoSyncDeadlineMs_ = 0;
    }
    return;
  }

  if (!MISSING_TILES.forget(transfer.lastTile.z, transfer.lastTile.col, transfer.lastTile.row)) {
    // A tile the device never hatched -- a corridor pushed ahead of a ride,
    // say. Nothing to clear, nothing this screen asked for, and not an error.
    return;
  }
  LOG_INF(kLogTag, "z%u %lu/%lu arrived, dropped from the list", static_cast<unsigned>(transfer.lastTile.z),
          static_cast<unsigned long>(transfer.lastTile.col), static_cast<unsigned long>(transfer.lastTile.row));

  // **Every arrival owes a redraw, whether or not an ask is outstanding.** The
  // panel is hatching a square the card now holds, which is the one thing hatch
  // must never mean. This used to be tied to an ask settling, so a tile that
  // arrived outside one -- pushed by hand, or landing after the ask had already
  // expired -- was filed away and never drawn. Seen on the panel 2026-08-07: a
  // 395 KB tile finished after its ask timed out, and the map kept the hatch.
  //
  // Coalesced on its own, longer settle rather than the button one: arrivals
  // come in bursts, each redraw is the better part of two seconds of waveform,
  // and the redraw that matters is the one after the last tile. Each arrival
  // pushes the deadline out, so a burst costs one frame, not one per tile.
  arrivalRedrawDueMs_ = millis() + kArrivalRedrawSettleMs;

  if (autoSyncPending_ == 0) return;
  --autoSyncPending_;
  autoSyncArrived_ = true;
  if (autoSyncPending_ > 0) return;

  autoSyncDeadlineMs_ = 0;
  LOG_INF(kLogTag, "autosync: settled");
}

void MapActivity::onTileSkipped(uint8_t z, uint32_t col, uint32_t row) {
  // A skip for a stale tile means no replacement arrived: the phone could not
  // read it from the CDN, or read something it refused to push. Dropped from
  // the list, **not** given up on.
  //
  // giveUp() here until 2026-11-05 (T-2069). The ping-pong guard it arms is for
  // one specific loop -- a tile that was fetched, landed, and was reported
  // stale *again*, which no amount of re-fetching fixes (StaleTilesList::add).
  // A fetch that never delivered a byte is the opposite case: nothing has been
  // tried yet. Spending the guard on it retired the tile on its first failure,
  // for the rest of the boot, however transient the cause -- and the cause that
  // produced this line was an app-side content-id bug that failed *every* stale
  // fetch in the fleet for an afternoon.
  staleTiles_.remove(z, col, row);
  // The phone answers from every missing tile on the screen, the ask counted only
  // those not refused already. Counting this one against it settled the ask with a
  // tile still on the wire, and the next ask made the phone start that tile over.
  const bool counted = !MISSING_TILES.isRefused(z, col, row, millis());
  // The supplier does not have this tile. Remembered, so the next frame over
  // the same gap does not ask for it again -- see the class comment.
  // millis() here, not inside the store: the refusal schedule is the store's
  // (MissingTilesStore::refusalDelayMs), the clock is the firmware's.
  MISSING_TILES.markRefused(z, col, row, millis());
  placeFetch_.refused(millis());
  LOG_DBG(kLogTag, "autosync: z%u %lu/%lu refused, not asking again", static_cast<unsigned>(z),
          static_cast<unsigned long>(col), static_cast<unsigned long>(row));

  if (autoSyncPending_ == 0 || !counted) return;
  --autoSyncPending_;
  if (autoSyncPending_ > 0) return;

  autoSyncDeadlineMs_ = 0;
  // No redraw scheduled here even when tiles did land: an arrival already owes
  // one through arrivalRedrawDueMs_. A run where every answer was `skip` owes
  // nothing at all -- the panel's hatch is still the right picture, and a full
  // frame is two seconds of waveform for no pixel change.
}

void MapActivity::onTileStale(uint8_t z, uint32_t col, uint32_t row) {
  // Recorded only. The ask goes out from loop() through maybeAutoSyncTiles(),
  // where the rate cap and the link state live -- a BLE conversation must not
  // start from inside a console drain.
  if (staleTiles_.add(z, col, row)) {
    LOG_INF(kLogTag, "freshness: z%u %lu/%lu is out of date", static_cast<unsigned>(z), static_cast<unsigned long>(col),
            static_cast<unsigned long>(row));
    return;
  }
  // add() refused it: already listed, already given up on, or reported stale a
  // second time after a fetch that did not fix it. The last case is the one
  // worth a line -- it is the loop guard doing its job.
  if (staleTiles_.hasGivenUp(z, col, row)) {
    LOG_INF(kLogTag, "freshness: z%u %lu/%lu still wrong after a fetch, not asking again", static_cast<unsigned>(z),
            static_cast<unsigned long>(col), static_cast<unsigned long>(row));
  }
}

void MapActivity::onCheckFinished(bool known, uint16_t staleCount) {
  freshnessPending_ = false;
  freshnessDeadlineMs_ = 0;
  if (!known) {
    // The phone could not read the index. **Not the same as zero stale tiles.**
    // Nothing is claimed, nothing is marked, and the next check is the ordinary
    // cooldown away -- the phone backs itself off harder than that, so there is
    // no second timer needed here.
    LOG_INF(kLogTag, "freshness: phone could not check (no index)");
    return;
  }
  LOG_INF(kLogTag, "freshness: %u tile(s) out of date", static_cast<unsigned>(staleCount));
}

void MapActivity::seedFakeTiles(uint16_t missing, uint16_t held, uint16_t& seededMissing, uint16_t& seededHeld) {
  seededMissing = 0;
  seededHeld = 0;

  // Anchored on the persisted last fix, the same origin the sync screen's fetch
  // order uses, so the seeded tiles land where that screen's grid window will
  // look for them (MapMissingAnchor.h). No fix ever means no sensible place to
  // put them.
  const MissingTileAnchor anchor = missingTileAnchorFromLastFix();
  if (!anchor.valid) {
    LOG_ERR(kLogTag, "fake: no last fix, nothing to anchor on");
    return;
  }

  // **Both lists are emptied first, and that is destructive on purpose.**
  // Without it `fake` only adds, so a second run draws its own tiles on top of
  // the first run's and two runs with the same counts give different pictures
  // -- which defeats the whole point of comparing one layout against another.
  // Worse, MissingTilesStore persists to the card, so leftovers survive a
  // reboot and a reflash: a stale seeding bug was still on screen two flashes
  // later (seen on the panel 2026-08-13).
  //
  // The cost is that a rider's real missing-tile list goes with it. Acceptable
  // for a command whose only purpose is dressing the screen for a photograph,
  // and the list rebuilds itself the next time the map hatches anything.
  //
  // forget() one at a time because MissingTilesStore has no clear(): its
  // eviction is by hit count and nothing else ever wanted the whole list gone.
  while (!MISSING_TILES.hits().empty()) {
    const MissingTileHit& h = MISSING_TILES.hits().front();
    MISSING_TILES.forget(h.z, h.col, h.row);
  }
  g_heldTiles.clear();

  // Deterministic, not random: two runs with the same counts must produce the
  // same picture, or comparing one dot size against another means comparing two
  // different layouts as well. The clear above is what makes that true.
  //
  // Spread over all three LODs in rotation, because the dot size is derived
  // from the tile's LOD and a grid of one LOD says nothing about whether the
  // three are still distinguishable (TileSyncActivity::kDotDivisor).
  static constexpr uint8_t kSeedZ[] = {11, 12, 13};
  // Everything is placed in **z11 parent units and then converted down**, not
  // offset in each LOD's own tile units. The first version did the latter, and
  // the picture came back scattered: `+1` at z11 is a whole parent of ground
  // while `+1` at z13 is a sixteenth of one, so the three LODs spread over
  // wildly different areas and the grid was not representative of anything a
  // ride would produce (seen on the panel 2026-08-13).
  const uint8_t z11rank = missingTileTierRank(11);
  const uint32_t baseCol = anchor.col[z11rank];
  const uint32_t baseRow = anchor.row[z11rank];

  // **A ride, not a block.** A rider does not collect a rectangle of tiles;
  // they collect a corridor along a road, and the grid window is placed and
  // shrunk around whatever shape that is (chooseWindow). A block never
  // exercised that, and the picture it produced said nothing about what the
  // screen looks like after an actual trip.
  //
  // A bending corridor of z11 parents, inside the 6x8 window cap
  // (kMaxWindowCols/kMaxWindowRows) so the whole ride stays drawable. Hand-laid
  // rather than computed: a formula that looks like a road is more code than
  // sixteen pairs, and these can be read off the page.
  static constexpr uint8_t kRideCol[] = {0, 1, 1, 2, 3, 3, 4, 4, 5, 5, 5, 4, 4, 3, 3, 2};
  static constexpr uint8_t kRideRow[] = {0, 0, 1, 1, 1, 2, 2, 3, 4, 5, 6, 6, 7, 7, 6, 6};
  static constexpr uint32_t kRideLen = sizeof(kRideCol);

  // **The road is split, not shared.** The near stretch is ground the rider
  // covered and the card holds; the far stretch is where they rode off the edge
  // of what was synced. A fixed split rather than one derived from the counts:
  // the first version started the missing tiles at `held / 3` waypoints in,
  // which wrapped straight back to 0 as soon as the held count covered the
  // whole road -- so `--held 48` put every frame on top of the first dots
  // instead of past the last (seen on the panel 2026-08-13).
  constexpr uint32_t kHeldWaypoints = kRideLen * 2 / 3;

  // Three tiles per waypoint, one per LOD. A count therefore packs the stretch
  // denser rather than stretching it thinner, and the two stretches cannot
  // reach each other whatever the counts are.
  auto seedAt = [&](uint16_t i, uint32_t fromWaypoint, uint32_t span, uint8_t& z, uint32_t& col, uint32_t& row) {
    z = kSeedZ[i % 3];
    const uint32_t wp = fromWaypoint + ((i / 3) % span);
    const uint32_t pc = baseCol + kRideCol[wp];
    const uint32_t pr = baseRow + kRideRow[wp];
    // z11 is the parent itself; z12 and z13 sit inside it, so shift down and
    // pick a sub-cell that varies with i, or every tile of one LOD would land
    // on the same spot and hide the others.
    const uint32_t down = z - 11;
    col = (pc << down) + (down ? (i % (1u << down)) : 0u);
    row = (pr << down) + (down ? ((i / 2) % (1u << down)) : 0u);
  };

  for (uint16_t i = 0; i < held; ++i) {
    uint8_t z = 0;
    uint32_t col = 0;
    uint32_t row = 0;
    seedAt(i, 0, kHeldWaypoints, z, col, row);
    // A content_id that is never 0 -- record() drops those, correctly, because
    // a tile that did not open has no content to vouch for.
    g_heldTiles.record(z, col, row, 0xF0000000u + i);
    ++seededHeld;
  }

  // The far end of the same road. A ride that ran off the edge of what was
  // synced is the realistic way both marks appear at once -- the near stretch
  // is on the card and being checked, the far stretch is not there at all --
  // and it puts them on neighbouring ground rather than in two unrelated
  // corners.
  for (uint16_t i = 0; i < missing; ++i) {
    uint8_t z = 0;
    uint32_t col = 0;
    uint32_t row = 0;
    seedAt(i, kHeldWaypoints, kRideLen - kHeldWaypoints, z, col, row);
    MISSING_TILES.record(z, col, row);
    ++seededMissing;
  }

  LOG_INF(kLogTag, "fake: seeded %u missing, %u held (%lu held total)", static_cast<unsigned>(seededMissing),
          static_cast<unsigned>(seededHeld), static_cast<unsigned long>(g_heldTiles.size()));
}

void MapActivity::maybeCheckTileFreshness() {
  if (SETTINGS.mapTileFreshnessMode != CrossPointSettings::MAP_TILE_FRESHNESS_LIVE) return;
  // No new question in Observe: the radio goes down in the tick after it, which
  // spends the ten-minute cap on nothing, or it is up for a found place and has that
  // conversation to hold. One already asked still times out below.
  if (screenMode_ == MapScreenMode::Observe && !freshnessPending_) return;
  if (freshnessPending_) {
    if (freshnessDeadlineMs_ != 0 && millis() >= freshnessDeadlineMs_) {
      LOG_INF(kLogTag, "freshness: unanswered, giving up on this check");
      freshnessPending_ = false;
      freshnessDeadlineMs_ = 0;
    }
    return;
  }

  const uint32_t now = millis();
  // One line per gate, not one line at the end, so a silent device says which
  // condition is holding it rather than just staying silent -- found needing
  // this while chasing a Live-mode device that never asked for 12+ minutes
  // with every gate looking satisfied from the code alone. Throttled: this
  // function runs every tick, and a blocked gate would otherwise print on
  // every loop() instead of at a readable rate.
  const bool logGate = now - freshnessLastGateLogMs_ >= kFreshnessGateLogThrottleMs;
  if (freshnessNextAskMs_ != 0 && now < freshnessNextAskMs_) {
    if (logGate) {
      LOG_DBG(kLogTag, "freshness: cooling down, %lu ms left", static_cast<unsigned long>(freshnessNextAskMs_ - now));
      freshnessLastGateLogMs_ = now;
    }
    return;
  }
  // Nothing drawn yet, or everything already answered for. The second case is
  // the steady state on a ride that stays in one place: the store drains as the
  // phone answers, so a device with nothing new to ask about stops asking
  // instead of re-sending the same screenful every ten minutes.
  if (g_heldTiles.pendingCount() == 0) {
    if (logGate) {
      LOG_DBG(kLogTag, "freshness: nothing pending, nothing to ask about");
      freshnessLastGateLogMs_ = now;
    }
    return;
  }
  // A transfer already in flight owns the link. Asking now would put a `have`
  // reply's worth of indications into the middle of somebody's tile.
  if (autoSyncPending_ > 0) {
    if (logGate) {
      LOG_DBG(kLogTag, "freshness: autosync has %lu tile(s) in flight, waiting",
              static_cast<unsigned long>(autoSyncPending_));
      freshnessLastGateLogMs_ = now;
    }
    return;
  }
  if (!freeink::BlePositionServer::getInstance().isCommandSubscribed()) {
    if (logGate) {
      LOG_DBG(kLogTag, "freshness: no phone subscribed to the command channel");
      freshnessLastGateLogMs_ = now;
    }
    return;
  }

  // `fmt <version>` so the phone can pick the matching index tree without
  // needing a NEED_TILES to have told it first -- found needing this the hard
  // way: a device with nothing missing never sends NEED_TILES at all, so
  // FreshnessChecker's format defaulted to CdnTileSource's stale constant and
  // compared against the wrong /v<N>/ index tree, one version behind, for
  // every check.
  //
  // The count is advisory, not a contract: the phone trusts `have_total` and
  // the lines it actually receives, and a render landing between this line and
  // the phone's `have` can add a pending tile (FreshnessChecker's HaveReader).
  // One round's worth, matching what `have` will actually list -- a listing
  // runs its blocks back to back on this task and each waits on the peer's
  // confirm (HeldTilesStore::kMaxPerListing). The rest keeps for the next
  // cooldown, which is what the store draining is for.
  const unsigned long pending = static_cast<unsigned long>(g_heldTiles.pendingCount());
  const unsigned long round = pending < HeldTilesStore::kMaxPerListing ? pending : HeldTilesStore::kMaxPerListing;
  char line[48];
  snprintf(line, sizeof(line), "CHECK_TILES %lu fmt %u", round, static_cast<unsigned>(MapTileReader::kFormatVersion));
  if (!freeink::BlePositionServer::getInstance().sendCommandReply(line)) {
    LOG_ERR(kLogTag, "freshness: CHECK_TILES not delivered");
    return;
  }
  freshnessPending_ = true;
  freshnessDeadlineMs_ = now + kFreshnessQuietMs;
  // From the ask, not from the answer: the cap is on how often the device may
  // start a conversation.
  freshnessNextAskMs_ = now + kFreshnessIntervalMs;
  LOG_INF(kLogTag, "freshness: asked about %lu of %lu pending, %lu held", round, pending,
          static_cast<unsigned long>(g_heldTiles.size()));
}

void MapActivity::maybeSyncPointsLive() {
  if (g_pointsAskedThisPowerCycle) return;
  // The list would be the place's and not the rider's, and this ask is spent once.
  if (placeFetch_.active()) return;
  if (SETTINGS.mapPointsEnabled == 0) return;
  if (SETTINGS.mapTileFreshnessMode != CrossPointSettings::MAP_TILE_FRESHNESS_LIVE) return;
  // No fix this session yet -- consoleState_ only gains one through a real
  // `pos` (applyFix()'s own path), so this is "never fixed since boot", not
  // "fixed a while ago".
  if (!consoleState_.hasPosition()) return;
  // Same two gates maybeCheckTileFreshness() enforces, missing here in the
  // first cut (code review, 2026-09-13): a transfer already owns the link
  // (autoSyncPending_), or a freshness check has a listing open
  // (freshnessPending_) -- asking now would interleave NEED_POINTS's own
  // `points` conversation into either one, the same collision class
  // `TileSyncActivity`'s hardware-measured 2026-08-11 comment describes.
  if (autoSyncPending_ > 0) return;
  if (freshnessPending_) return;
  if (!freeink::BlePositionServer::getInstance().isCommandSubscribed()) return;

  MapPointShards::Range range;
  if (!consoleState_.pointShardRange(range)) return;  // cannot happen right after hasPosition(); stay honest anyway

  char line[48];
  snprintf(line, sizeof(line), "NEED_POINTS %lu fmt %u", static_cast<unsigned long>(range.count()),
           static_cast<unsigned>(MapPointReader::kFormatVersion));
  if (!freeink::BlePositionServer::getInstance().sendCommandReply(line)) {
    LOG_ERR(kLogTag, "points: NEED_POINTS not delivered");
    return;
  }
  g_pointsAskedThisPowerCycle = true;
  LOG_INF(kLogTag, "points: asked about %lu shard(s) around the fix, once this power cycle",
          static_cast<unsigned long>(range.count()));
}

bool MapActivity::placeMayFetch() const {
  // Auto sync off means the phone's data is not spent unasked, and a jump is not an
  // ask: the notice names the screen that does it (NoDataVariant::RadioOff).
  return placeView_ && bleInUse_ && SETTINGS.mapAutoSyncTiles != 0;
}

bool MapActivity::placeFetchStarting() const {
  if (!placeMayFetch() || placeGaveUp_) return false;
  return !placeFetch_.active() || millis() - placeFetch_.beganMs() < kPlaceLinkGraceMs;
}

uint8_t MapActivity::stepForPlace(int32_t latE7, int32_t lonE7) const {
  constexpr uint8_t kOverviewZ = 11;
  constexpr uint8_t kClosestZ = MapViewport::kZoomLadder[0].z;
  const uint8_t own = zoomStep();
  const uint8_t ownZ = MapViewport::kZoomLadder[own].z;
  double mercX = 0.0;
  double mercY = 0.0;
  MapProjection::lonLatToMerc(latE7 / 1e7, lonE7 / 1e7, mercX, mercY);
  const auto onCard = [mercX, mercY](uint8_t z) {
    uint32_t col = 0;
    uint32_t row = 0;
    MapTileGrid::mercToTileColRow(mercX, mercY, z, col, row);
    char path[64];
    snprintf(path, sizeof(path), "%s/base/%u/%lu/%lu.tib", kTileRoot, static_cast<unsigned>(z),
             static_cast<unsigned long>(col), static_cast<unsigned long>(row));
    return Storage.exists(path);
  };
  // The nearest map of the place that is on the card: from the rider's own rung out,
  // then closer in. A card filled at the closest zoom alone has nothing further out.
  for (uint8_t z = ownZ; z >= kOverviewZ; --z) {
    if (onCard(z)) return std::max(own, MapViewport::firstStepOfLod(z));
  }
  for (uint8_t z = ownZ + 1; z <= kClosestZ; ++z) {
    if (onCard(z)) return MapViewport::lastStepOfLod(z);
  }
  // None. Measured on an X3 with an S10, 2026-12-29: a place at 3 m/px was four tiles
  // of half a megabyte and stood empty for 4 min 48 s, at 12 m/px it took 13 s.
  return std::max(own, MapViewport::firstStepOfLod(kOverviewZ));
}

void MapActivity::beginPlaceFetch() {
  const MapTransferReceiver::Status transfer = transfer_.status();
  placeFetch_.begin(millis(), transfer.completedBytes + transfer.received);
  placeGaveUp_ = false;
  // The cap is against hatching that repeats while riding. This is one press.
  autoSyncNextAskMs_ = 0;
  // Every zoom at a place may start the radio again, and one start that failed for
  // want of heap would otherwise be the last of this map session. A press, not a tick.
  bleStartFailed_ = false;
}

void MapActivity::noticePlaceTiles() {
  if (!placeMayFetch() || overviewShown_ || !lastTileRange_.valid || sameTiles(lastTileRange_, placeRange_)) return;
  // A zoom or a pan at the place, or its first frame.
  placeRange_ = lastTileRange_;
  placeGaveUp_ = false;
  // Nothing to ask for here, so what the phone still sends for the other rung may as
  // well come: the rider is likely to go back to it.
  if (lastTileRange_.unavailableMask == 0) return;
  // And back they are, with it on its way. A new ask would start its tile over.
  if (placeFetch_.active() && autoSyncPending_ > 0 && sameTiles(lastTileRange_, placeAsked_)) return;
  const bool newLod = placeAsked_.valid && placeAsked_.z != lastTileRange_.z;
  placeAsked_ = lastTileRange_;
  beginPlaceFetch();
  // A pan keeps its ask: most of those tiles are still wanted. A zoom does not, and
  // it can be minutes of them.
  if (newLod) dropTileAsk();
}

void MapActivity::dropTileAsk() {
  if (autoSyncPending_ == 0) return;
  autoSyncPending_ = 0;
  autoSyncDeadlineMs_ = 0;
  // The notice may be counting the tiles of the old ask.
  noDataVariant_ = NoDataVariant::None;
}

void MapActivity::endPlaceView() {
  // The rider's own missing tiles must not wait for the place's.
  if (placeView_) {
    dropTileAsk();
    autoSyncNextAskMs_ = 0;
    bleStartFailed_ = false;  // beginPlaceFetch() has the reason
  }
  endPlaceFetch();
  placeView_ = false;
  placeGaveUp_ = false;
  placePointsAsked_ = false;
  placeRange_ = MapTileRangeSnapshot{};
  placeAsked_ = MapTileRangeSnapshot{};
  if (placeZoomStep_ == kNoPlaceStep) return;
  RenderLock lock;
  placeZoomStep_ = kNoPlaceStep;
  publishLadders();
}

void MapActivity::endPlaceFetch() {
  placeFetch_.end();
  consoleState_.clearPointsCentre();
}

void MapActivity::servicePlaceFetch() {
  if (!placeFetch_.active()) return;
  const MapTransferReceiver::Status transfer = transfer_.status();
  if (!placeFetch_.judged() || transfer.completed != placeShardsFiles_) {
    placeShardsFiles_ = transfer.completed;
    placeShardsAbsent_ = 0;
    // The same two settings maybeSyncPointsLive() obeys: they are what lets this
    // screen spend the phone's data on points.
    if (pointsEnabled() && SETTINGS.mapTileFreshnessMode == CrossPointSettings::MAP_TILE_FRESHNESS_LIVE) {
      for (uint32_t col = placeShards_.col0; col <= placeShards_.col1; ++col) {
        for (uint32_t row = placeShards_.row0; row <= placeShards_.row1; ++row) {
          if (!hasPointShard(col, row)) ++placeShardsAbsent_;
        }
      }
    }
  }
  MapPlaceFetch::Now now;
  now.ms = millis();
  now.missing = lastTileRange_.valid && lastTileRange_.unavailableMask != 0;
  now.busy = transfer.active || autoSyncPending_ > 0;
  now.bytes = transfer.completedBytes + transfer.received;
  // Once per place. What the phone refused then it would refuse at every zoom.
  now.absentShards = placePointsAsked_ && !placeFetch_.waitingForPoints() ? 0 : placeShardsAbsent_;
  switch (placeFetch_.step(now)) {
    case MapPlaceFetch::Step::Wait:
      return;
    case MapPlaceFetch::Step::Over:
      LOG_INF(kLogTag, "place: over, %s, %lu point shard(s) absent",
              now.missing ? "tiles still missing" : "map is here", static_cast<unsigned long>(now.absentShards));
      placeGaveUp_ = now.missing;
      endPlaceFetch();
      // Not over the whole-route picture: renderCurrent() would replace it.
      if (placeFetch_.pointsLanded() && !overviewShown_) {
        showBusy();
        renderCurrent();
      }
      return;
    case MapPlaceFetch::Step::AskPoints:
      break;
  }

  // One conversation at a time on this channel, and nobody to ask is not the end:
  // the phone may still be on its way back. The quiet bound counts meanwhile.
  if (freshnessPending_ || !freeink::BlePositionServer::getInstance().isCommandSubscribed()) return;
  // Only now, not at the jump: an ask for the rider's own points may still wait on
  // the phone, and its list has to stay the rider's.
  consoleState_.setPointsCentre(placeLatE7_, placeLonE7_);
  char line[48];
  snprintf(line, sizeof(line), "NEED_POINTS %lu fmt %u", static_cast<unsigned long>(placeShards_.count()),
           static_cast<unsigned>(MapPointReader::kFormatVersion));
  if (!freeink::BlePositionServer::getInstance().sendCommandReply(line)) {
    LOG_ERR(kLogTag, "place: NEED_POINTS not delivered");
    endPlaceFetch();
    return;
  }
  placeFetch_.pointsAsked(now.ms, now.absentShards);
  placePointsAsked_ = true;
  LOG_INF(kLogTag, "place: asked for %lu point shard(s)", static_cast<unsigned long>(now.absentShards));
}

bool MapActivity::hasPointShard(uint32_t col, uint32_t row) const {
  return MapPointShardStorage::exists(kTileRoot, col, row);
}

void MapActivity::onPointShardGone(uint32_t col, uint32_t row) {
  MapPointShardStorage::deleteIfPresent(kLogTag, kTileRoot, col, row);
  placeFetch_.shardRefused(millis());
}

void MapActivity::onPointShardSkipped(uint32_t col, uint32_t row, const char* reason) {
  LOG_INF(kLogTag, "points: phone could not supply %lu/%lu (%s)", static_cast<unsigned long>(col),
          static_cast<unsigned long>(row), reason);
  placeFetch_.shardRefused(millis());
}

void MapActivity::expireAutoSync() {
  if (autoSyncPending_ == 0 || autoSyncDeadlineMs_ == 0) return;

  // **The deadline is on silence, not on the whole fetch.** Bytes still moving
  // means the phone is answering, however slowly, and cutting it off there
  // throws away everything already transferred.
  //
  // The first version put a flat three minutes on the whole ask, which a single
  // tile can exceed on its own: measured 2026-08-07, 395 KB at 2.6 kB/s took
  // 147 s, and detail tiles twice that size exist. It expired mid-transfer, and
  // the tile that landed afterwards had no ask left to settle.
  const uint32_t progress = transfer_.status().completedBytes + transfer_.status().received;
  if (progress != lastTransferProgress_) {
    lastTransferProgress_ = progress;
    autoSyncDeadlineMs_ = millis() + kAutoSyncQuietMs;
    return;
  }

  if (millis() < autoSyncDeadlineMs_) return;

  LOG_INF(kLogTag, "autosync: %lu tiles unanswered for %lus, giving up", static_cast<unsigned long>(autoSyncPending_),
          static_cast<unsigned long>(kAutoSyncQuietMs / 1000));
  autoSyncPending_ = 0;
  autoSyncDeadlineMs_ = 0;

  // Also release any arrival redraw still waiting out loop()'s
  // transfer_.status().active check (the comment block right after
  // kArrivalRedrawSettleMs's definition, and docs/missing-tiles.md, "No
  // bound on that deferral, on purpose"). The check just above this line is
  // exactly the proof that render needs: kAutoSyncQuietMs of the
  // byte counters not moving at all, re-armed on every real byte
  // (the `progress != lastTransferProgress_` branch above), so reaching
  // here means the transfer -- there is only ever one at a time,
  // MapTransferReceiver.h:77 -- is not merely slow, it is not moving.
  //
  // Rendered directly here rather than by clearing the receiver's stuck
  // `active_`: doing that from the activity task would mean writing
  // MapTransferReceiver's state without the host-task handshake detach()
  // uses (waiting on gate_, MapTransferReceiver.cpp's detach()) --
  // exactly the two-tasks-mutate-the-same-state shape T3.2 exists to
  // prevent. This only ever reads transfer_.status() (the established
  // pattern every other call site here already uses) and renders on its
  // own account -- the same call loop()'s branch would make once `active`
  // happened to read false there.
  //
  // Covers autosync asks only. An unsolicited push -- a stale tile the
  // phone sends on its own after a freshness check, with no ask
  // outstanding -- never reaches this function: the guard at the top of
  // expireAutoSync() returns immediately when autoSyncPending_ == 0. That
  // path can still leave arrivalRedrawDueMs_ armed forever if its transfer
  // goes silent the same way. Open; not closed here.
  if (arrivalRedrawDueMs_ != 0) {
    arrivalRedrawDueMs_ = 0;
    LOG_INF(kLogTag, "autosync: releasing the arrival redraw stuck behind it");
    showBusy();
    renderCurrent();
  }
}

// rssi() answers 0 on failure (BlePositionServer.cpp:601-605), not a real
// reading -- BlePositionServer.h:325 says 0 dBm never happens on a live link
// -- and bleBarsForRssi(0) clears every negative threshold, so a failed read
// used to draw full signal (4 bars) instead of no signal. Hold the last bar
// count a real reading produced instead of remapping the failure value.
// lastKnownBleBars_ starts at, and is reset to, 0 -- "no reading has
// succeeded yet" draws identically to "0 bars", which is the right picture
// either way.
int MapActivity::resolveBleBars(int8_t rssi) {
  if (rssi != 0) lastKnownBleBars_ = bleBarsForRssi(rssi);
  return lastKnownBleBars_;
}

bool MapActivity::clockIsCoarse() const {
  // Observe only. In Follow the panel is already repainting for the marker, so a
  // per-minute clock costs nothing extra there -- and a rider following a route
  // has more use for the exact minute.
  if (screenMode_ != MapScreenMode::Observe) return false;
  if (clockFineUntilMs_ == 0) return true;
  return static_cast<int32_t>(millis() - clockFineUntilMs_) >= 0;
}

int16_t MapActivity::clockTick(uint32_t& localNowOut) const {
  // One function for both callers, because the repaint decision and the string
  // have to quantise identically. If they disagree, the header either repaints
  // every minute while showing a coarse string, or shows a stale one.
  //
  // Two sources, one per radio, because the phone is not there to ask when the
  // receiver is the position source (bleInUse_, MapActivity.h). Every GNSS
  // receiver carries UTC, so the row keeps its clock either way.
#ifdef FREEINK_CAP_GNSS
  if (!bleInUse_) {
    if (!gnss.running()) return -1;
    // Unix seconds, zero until a sentence carrying date AND time has arrived
    // (Gnss.h). Not gated on a position fix: RMC brings the date well before
    // the receiver has four satellites, and a clock is useful before a dot is.
    const uint32_t utc = gnss.fix().utc;
    if (utc == 0) return -1;
    // **UTC plus the rider's own offset, because a receiver cannot know the
    // timezone.** NMEA carries no zone and the device is offline by design, so
    // there is nothing to derive one from -- the BLE path gets an offset because
    // the phone sends one (BlePositionServer::localTimeNow()). clockUtcOffsetQ
    // is quarter hours biased by 48, so 48 is UTC+0
    // (CrossPointSettings.h:226), and 48 is also the default: a rider who never
    // visited Settings > Clock offset sees UTC here, which in central Europe is
    // an hour or two slow. That is a wrong-looking clock rather than a wrong
    // position, and the alternative -- guessing a zone from longitude -- is
    // wrong at every land border.
    const int32_t offsetSeconds = (static_cast<int32_t>(SETTINGS.clockUtcOffsetQ) - 48) * 900;
    const int64_t local = static_cast<int64_t>(utc) + offsetSeconds;
    if (local < 0) return -1;
    localNowOut = static_cast<uint32_t>(local);
  } else if (!freeink::BlePositionServer::getInstance().localTimeNow(localNowOut)) {
    return -1;
  }
#else
  if (!freeink::BlePositionServer::getInstance().localTimeNow(localNowOut)) return -1;
#endif
  const uint16_t minuteOfDay = static_cast<uint16_t>((localNowOut % 86400u) / 60u);
  if (!clockIsCoarse()) return static_cast<int16_t>(minuteOfDay);
  return static_cast<int16_t>(minuteOfDay / kClockCoarseMinutes * kClockCoarseMinutes);
}

void MapActivity::updateHeaderStatus() {
  // The frame being composed reads the same values and draws them itself, so a
  // partial repaint here buys nothing and would race its framebuffer.
  if (frameInFlight()) return;
  // Nothing to update before there is a frame to update: onEnter()'s state
  // reset runs before any frame exists, so headerRowDrawn_ is still false for
  // the instant between entering the screen and the first renderWaiting() or
  // renderViewport() call.
  //
  // Gated on headerRowDrawn_, not viewportDrawn_. Those two used to be the same
  // flag, but they answer different questions: viewportDrawn_ is "may an
  // incoming fix move the marker on this frame" (followability), and a
  // persisted-fix frame is deliberately not followable while still carrying a
  // real header row. Reusing viewportDrawn_ here froze the row for the entire
  // time the persisted-fix frame is up, which is exactly the case where the
  // rider most wants to know whether the phone is still there -- see
  // docs/map-header-status.md, "The row freezes while the map shows a
  // persisted fix".
  if (!headerRowDrawn_) return;

  // Polled, not checked per tick: rssi() is a NimBLE host call
  // (ble_gap_conn_rssi), and asking it hundreds of times a second to answer a
  // question about a 14 px icon is not a trade worth making. Half a hertz is
  // still prompt for a link that dropped.
  const uint32_t now = millis();
  if (nextHeaderPollMs_ != 0 && now < nextHeaderPollMs_) return;
  nextHeaderPollMs_ = now + kHeaderPollMs;

  auto& ble = freeink::BlePositionServer::getInstance();
  // All three gated on bleInUse_, matching what drawHeaderStatusStrip() will
  // actually paint. Without the gate this asks a radio that was never started
  // whether a phone is there -- the getters answer safely (0, false) so nothing
  // breaks, but the row would be deciding repaints from a link it does not draw.
  const bool transferIconVisible = bleInUse_ && autoSyncPending_ > 0;
  // Same test drawHeaderStatusStrip() uses, and the comment there says why it is
  // the interval rather than the MTU.
  const bool connected = bleInUse_ && ble.connIntervalMs() != 0;
  const int bars = connected ? resolveBleBars(ble.rssi()) : 0;
  // A plug/unplug is instantaneous, unlike the SoC percentage the minute tick
  // was sized for -- see drawnCharging_'s comment (MapActivity.h). Grouped
  // with destAppeared below rather than with structural: it belongs to the
  // battery, which only the whole-row path (drawHeaderStatus()) draws, and
  // structural changes alone do not trigger that path.
  const bool charging = gpio.isUsbConnected();
  const bool chargingChanged = charging != drawnCharging_;

  // Two classes of change, and they earn different urgency.
  //
  // A link appearing or dropping, or a transfer starting or ending, changes
  // what the row *means* -- repaint at once. This is the one that was missing:
  // the row was drawn only by a full frame, so closing the phone's GPS app left
  // the bars on the panel until something else forced a redraw. Reported from a
  // real session, 2026-08-07.
  bool structural = transferIconVisible != transferIconShown_ || connected != drawnLinkConnected_;
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // Structural for the same reason the GNSS glyph is: the radio moves between
  // its three states a handful of times a ride, and each move is exactly the
  // moment the rider should be told -- most of all the one into Beaconing,
  // which is when this device starts putting its position on the air.
  //
  // Unguarded, unlike the GNSS line below: the LoRa glyph is drawn on any
  // session, and Off means nothing is painted, so the recorded state and the
  // live one always describe the same slot.
  structural = structural || loraHeaderState() != drawnLoraState_;
#endif
#ifdef FREEINK_CAP_GNSS
  // Structural, not rate-capped: the receiver moves between three states a
  // handful of times a ride (start, first fix, sky lost), so there is nothing
  // to cap -- and each of those is exactly the moment the rider wants told.
  // Unlike the bar count next to it, which flips on an RSSI threshold.
  //
  // Only while the glyph is on the row. With the phone as the source the glyph
  // is not drawn, so drawnGnssState_ holds whatever it last painted and would
  // never agree with a live gnssHeaderState() -- every tick would read as
  // structural and repaint the header forever.
  if (!bleInUse_) structural = structural || gnssHeaderState() != drawnGnssState_;
  // The bars move far more often than the glyph does -- a satellite drops in or
  // out every few seconds -- so they are rate-capped with the BLE bars rather
  // than treated as structural. barsMoved below carries them.
#endif
  // A bar count moving while the link holds is the same story told slightly
  // differently, and RSSI sitting on a threshold flips it back and forth.
  // Every flip is a real waveform pass, so it is rate-capped.
  bool barsMoved = connected && bars != drawnBleBars_;
#ifdef FREEINK_CAP_GNSS
  if (!bleInUse_) {
    // Against drawnGnssBlock_, which is both the panel's state and the
    // hysteresis' memory -- resolve() reads it and does not write it, so asking
    // here and drawing later cannot apply the slack twice.
    const MapGnssBars::Block block = MapGnssBars::resolve(gnss.satsWithSignal(), gnss.bestSnr(), drawnGnssBlock_);
    barsMoved = block.bars != drawnGnssBlock_.bars || block.heightStep != drawnGnssBlock_.heightStep;
  }
#endif

  // The minute rolling over. No rate cap of its own -- a minute *is* the cap,
  // and it is 30x slower than the bars' floor. This is the one condition that
  // fires while nothing else on the device is happening, which is exactly the
  // case a clock has to survive: the phone sends a fix only when the rider
  // moves, so without this the row would freeze at the time of the last
  // movement and quietly lie (docs/map-header-status.md, "The clock").
  uint32_t localNow = 0;
  // Quantised in Observe (see clockTick()), so in that mode this fires six times
  // an hour rather than sixty. Leaving or entering the coarse window also changes
  // the value, which is how a button press repaints the exact minute and how it
  // goes back to coarse afterwards -- one repaint each, both caused by the rider.
  const int16_t nowMinute = clockTick(localNow);
  const bool minuteMoved = nowMinute != drawnClockMinute_;

  // The destination readout. Two classes of change again, and the same split:
  // a destination appearing or going away changes what the row *means* and
  // repaints at once, while the printed value moving is capped at once per 30 s.
  // Pin distance prints in 10 m steps, which at 30 km/h would change about once
  // a second -- and every change is a real waveform pass
  // (../../docs/nearby-menu.md, "The header readout").
  const bool destPresent = hasDestination() && hasReceivedAny_;
  const bool destAppeared = destPresent != drawnDestPresent_;
  const bool destMoved = destPresent && drawnDestPresent_ &&
                         (destQuantisedDistance() != drawnDestDistance_ || destSector() != drawnDestSector_);

  if (!structural && !barsMoved && !minuteMoved && !destAppeared && !destMoved && !chargingChanged) return;
  if (!structural && !minuteMoved && !destAppeared && !destMoved && !chargingChanged && now < nextBarsRepaintMs_)
    return;
  // The quantised value moved and nothing more urgent did: hold the row until
  // the floor is up. This is the whole cap -- without it a rider at road speed
  // repaints the header every second or two.
  if (!structural && !barsMoved && !minuteMoved && !destAppeared && destMoved && !chargingChanged &&
      now < nextDestRepaintMs_) {
    return;
  }
  if (barsMoved) nextBarsRepaintMs_ = now + kHeaderBarsRepaintMs;
  if (destMoved || destAppeared) nextDestRepaintMs_ = now + kDestRepaintMs;

  int x, y, w, h;

  // The battery rides the minute tick, and only it. Charge moves slowly enough
  // that it has never earned a repaint of its own, and a minute is a fine rate
  // to notice it at. But the battery belongs to GUI.drawHeader(), and **the
  // active theme's drawHeader() clears the full width of the rect it is given
  // before it draws anything** -- LyraTheme.cpp:112 opens with
  // fillRect(rect.x, rect.y, rect.width, rect.height), i.e. all 480 columns of
  // [kHeaderMarginTop, kHeaderMarginTop + kHeaderRowHeight). Only BaseTheme
  // confines itself to an 80px battery box; Lyra is what ships
  // (CrossPointSettings.h, uiTheme = LYRA).
  //
  // Found on hardware 2026-08-15, the expensive way. The first cut of this
  // called drawHeaderStatusStrip() and *then* GUI.drawHeader(), so the clear
  // wiped the clock, the BLE icons and the place name a moment after drawing
  // them, leaving exactly one scanline of each -- the fill's bottom edge (28)
  // sits one row under the shared text baseline (29). See
  // docs/map-header-status.md, "The clock".
  //
  // So the minute tick redraws the whole row through the one function that
  // already gets the order right, and refreshes the whole band. It costs a
  // 480x36 window once a minute (480x58 in Hike, headerBarHeight()) instead of
  // a strip; the alternative is a second copy of drawHeaderStatus()'s
  // ordering that has to be kept in step with it forever.
  // A destination change is a change to the place-name slot, and
  // drawHeaderStatusStrip() does not draw that slot -- only the whole-row path
  // does (and it is the one that gets the clear-then-draw order right).
  if (minuteMoved || destAppeared || destMoved || chargingChanged) {
    drawHeaderStatus();  // clear, battery, strip, place name, separator
    x = 0;
    y = 0;
    w = renderer.getScreenWidth();
    // headerBarHeight(), not the file-scope kHeaderBarHeight: in Hike mode
    // drawHeaderStatus() moved the separator down a line, and a window sized
    // to the base height would refresh the framebuffer without ever sending
    // the new separator position to the panel.
    h = headerBarHeight();
  } else {
    headerStatusRect(x, y, w, h);
    drawHeaderStatusStrip();  // records what it drew, for the comparisons above
  }

  // Windowed, like the busy badge: the map on the rest of the panel is
  // untouched and a full refresh would cost a second and throw it away twice.
  if (!queueWindow(x, y, w, h, PowerTelemetry::WindowSite::Status)) {
    LOG_ERR(kLogTag, "header status window rejected: %d,%d %dx%d", x, y, w, h);
  }
}

Rect MapActivity::compassRect() const {
  const int centreX = renderer.getScreenWidth() - kCompassCenterMarginRight;
  const int centreY = kCompassCenterTop;
  const int haloRadius = kCompassGlyphRadius + kCompassHaloMargin;
  return Rect{centreX - haloRadius, centreY - haloRadius, haloRadius * 2, haloRadius * 2};
}

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
MapActivity::LoraHeaderState MapActivity::loraHeaderState() {
  const LoraPresenceIndicator lora = loraPresenceIndicator();
  if (!lora.running) return LoraHeaderState::Off;
  return lora.beaconing ? LoraHeaderState::Beaconing : LoraHeaderState::Listening;
}
#endif

Rect MapActivity::headerRect() const {
  // mapContentTop(), not headerBarHeight(): the separator row belongs to the
  // header, and a pin drawn across it makes the band look broken rather than
  // makes the pin look placed.
  return Rect{0, 0, renderer.getScreenWidth(), mapContentTop()};
}

void MapActivity::buildChromeRegister() {
  chrome_.clear();
  pinsHiddenByChrome_ = 0;

  const Rect header = headerRect();
  chrome_.add(header.x, header.y, header.width, header.height, MapChromeTag::Header);

  const Rect compass = compassRect();
  chrome_.add(compass.x, compass.y, compass.width, compass.height, MapChromeTag::Compass);

  const Rect scale = mapScaleRect();
  chrome_.add(scale.x, scale.y, scale.width, scale.height, MapChromeTag::ScaleBar);

  // Only when it is actually on the panel. The window is off by default, and
  // reserving a box nothing draws would cost the top-left corner of every
  // frame to protect a diagnostic that is not there.
  if (SETTINGS.mapDebugInfo) {
    layoutDebugOverlay();
    int dx = 0, dy = 0, dw = 0, dh = 0;
    if (debug_.currentRect(renderer, dx, dy, dw, dh)) {
      chrome_.add(dx, dy, dw, dh, MapChromeTag::DebugWindow);
    }
  }

  // Each button box on its own, never the band it sits in. The band is mostly
  // empty: on an X4 the four 80 px boxes start at x=58 and end at x=422, so a
  // full-width rect throws away two 58 px corners a pin fits in
  // (LyraTheme.cpp, kX4FrontPositions). The theme answers false for a box it
  // does not draw -- a touch panel, a locked panel, a button with no label --
  // so this frees the band on its own wherever the boxes are absent.
  //
  // Portrait logical coordinates, the same pair MappedInputManager::hintBoxAt()
  // uses for the hit test: the boxes are always painted in portrait whatever
  // the reader is rotated to (BaseTheme.h), and the map screen is portrait, so
  // these are the coordinates everything else on this screen is drawn in too.
  const int portraitWidth = renderer.getDisplayHeight();
  const int portraitHeight = renderer.getDisplayWidth();
  Rect box;
  for (int i = 0; i < 4; ++i) {
    if (GUI.frontHintBox(i, portraitWidth, portraitHeight, box)) {
      chrome_.add(box.x, box.y, box.width, box.height, MapChromeTag::Button);
    }
  }
  for (int i = 0; i < 2; ++i) {
    if (GUI.sideHintBox(i, portraitWidth, portraitHeight, box)) {
      chrome_.add(box.x, box.y, box.width, box.height, MapChromeTag::SideButton);
    }
  }

  // The register is sized for the ten pieces above plus room to spare, so this
  // firing means something new started registering -- and the placers would
  // then be drawing under furniture believing it absent.
  if (chrome_.dropped() > 0) {
    LOG_ERR(kLogTag, "chrome register full: %u rect(s) dropped, placers will draw under them",
            static_cast<unsigned>(chrome_.dropped()));
  }
}

void MapActivity::drawCompass(uint8_t headingStep) {
  const int centreX = renderer.getScreenWidth() - kCompassCenterMarginRight;
  const int centreY = kCompassCenterTop;
  // One sin/cos pair per frame, same rule as MapProjection::reset() -- the
  // per-point maths below is plain arithmetic on these two.
  constexpr float kDegToRad = 3.14159265f / 180.0f;
  const float thetaDeg = static_cast<float>(headingStep & 0x0F) * 22.5f;
  const float cosTheta = std::cos(thetaDeg * kDegToRad);
  const float sinTheta = std::sin(thetaDeg * kDegToRad);

  // White halo first, for the same reason the marker gets one: this sits over
  // live map lines, not blank margin. A disc, not a box -- the glyph rotates
  // inside it, so the clearance has to be the same in every direction or the
  // backing would clip the label at some headings and not others.
  const int haloRadius = kCompassGlyphRadius + kCompassHaloMargin;
  const Rect halo = compassRect();
  renderer.fillRoundedRect(halo.x, halo.y, halo.width, halo.height, haloRadius, Color::White);

  // 1. "N", drawn as a 3-stroke monoline glyph -- not a font. GfxRenderer's
  // text renderer only has two orientations (TextRotation::None and a fixed
  // Rotated90CW, GfxRenderer.cpp:301), neither of which tracks an arbitrary
  // heading, so a font glyph here can only ever sit upright. The letter is
  // simple enough (two verticals and a diagonal) to draw as three lines
  // instead, rotated the same way as the triangle and accent below -- so the
  // glyph itself turns with the bezel, not just its position.
  int leftTopX, leftTopY, leftBottomX, leftBottomY;
  int rightTopX, rightTopY, rightBottomX, rightBottomY;
  compassPoint(centreX, centreY, kCompassLabelLeftX, kCompassLabelTopY, cosTheta, sinTheta, leftTopX, leftTopY);
  compassPoint(centreX, centreY, kCompassLabelLeftX, kCompassLabelBottomY, cosTheta, sinTheta, leftBottomX,
               leftBottomY);
  compassPoint(centreX, centreY, kCompassLabelRightX, kCompassLabelTopY, cosTheta, sinTheta, rightTopX, rightTopY);
  compassPoint(centreX, centreY, kCompassLabelRightX, kCompassLabelBottomY, cosTheta, sinTheta, rightBottomX,
               rightBottomY);
  renderer.drawLine(leftTopX, leftTopY, leftBottomX, leftBottomY, kCompassLabelStrokeWidth, true);
  renderer.drawLine(rightTopX, rightTopY, rightBottomX, rightBottomY, kCompassLabelStrokeWidth, true);
  renderer.drawLine(leftTopX, leftTopY, rightBottomX, rightBottomY, kCompassLabelStrokeWidth, true);

  // 2. Left arc, 3. right arc -- both open, not a closed ring: each spans
  // 100 degrees, leaving a gap at the top (under "N") and at the bottom
  // (below the triangle) instead of meeting its mirror.
  //
  // Rotating an arc about its own centre only shifts its angles, and the design
  // angle convention (0 = +x, growing toward +y, which is down) turns clockwise
  // exactly like compassPoint()'s -- so a point at design angle phi lands at
  // phi - theta, and the arcs get the same subtraction.
  drawCompassArc(renderer, centreX, centreY, kCompassArcRadius, kCompassLeftArcStartDeg - thetaDeg,
                 kCompassLeftArcEndDeg - thetaDeg, kCompassArcLineWidth);
  drawCompassArc(renderer, centreX, centreY, kCompassArcRadius, kCompassRightArcStartDeg - thetaDeg,
                 kCompassRightArcEndDeg - thetaDeg, kCompassArcLineWidth);

  // 4. Main center pointer -- a plain solid triangle, drawn after the arcs
  // so it stays the dominant shape on top. This is the part that carries the
  // whole indicator's meaning once the map turns: it points at north.
  int mainXs[3], mainYs[3];
  compassPoint(centreX, centreY, kCompassTriTopX, kCompassTriTopY, cosTheta, sinTheta, mainXs[0], mainYs[0]);
  compassPoint(centreX, centreY, kCompassTriLeftX, kCompassTriLeftY, cosTheta, sinTheta, mainXs[1], mainYs[1]);
  compassPoint(centreX, centreY, kCompassTriRightX, kCompassTriRightY, cosTheta, sinTheta, mainXs[2], mainYs[2]);
  renderer.fillPolygon(mainXs, mainYs, 3, true);

  // 5. Small accent triangle on the right arc.
  int accentXs[3], accentYs[3];
  compassPoint(centreX, centreY, kCompassAccentX1, kCompassAccentY1, cosTheta, sinTheta, accentXs[0], accentYs[0]);
  compassPoint(centreX, centreY, kCompassAccentX2, kCompassAccentY2, cosTheta, sinTheta, accentXs[1], accentYs[1]);
  compassPoint(centreX, centreY, kCompassAccentX3, kCompassAccentY3, cosTheta, sinTheta, accentXs[2], accentYs[2]);
  renderer.fillPolygon(accentXs, accentYs, 3, true);
}

void MapActivity::headerStatusRect(int& x, int& y, int& w, int& h) const {
  // The strip the status row owns: the clock, the transfer icon slot, the
  // Bluetooth logo and the signal bars, plus the opaque backing's padding.
  // Deliberately excludes the battery block -- GUI.drawHeader() clears and
  // draws that itself.
  //
  // **The transfer icon's and the clock's slots are always part of this rect,
  // whether or not either is drawn.** A rect that shrank when one went away
  // would leave its pixels on the panel with nothing to erase them.
  const int screenWidth = renderer.getScreenWidth();
  const int batteryX = screenWidth - kHeaderMarginRight - BaseMetrics::values.batteryWidth;
  const int worstCasePercentWidth = renderer.getTextWidth(SMALL_FONT_ID, "100%");
  const int barsRight = batteryX - worstCasePercentWidth - BaseTheme::batteryPercentSpacing - kHeaderGroupGap;
  const int barsLeft = barsRight - kHeaderBleBarsWidth;
  const int logoLeft = barsLeft - kHeaderBtToBarsGap - kHeaderBtLogoWidth;
  // The right-to-left chain, as a running cursor rather than one expression
  // per build flag. Everything left of a link (the transfer icon, the clock,
  // and the place name that truncates against the clock) shifts by itself,
  // which is why these are links and not hardcoded x values -- and a cursor
  // because two optional links would otherwise need four spellings of the
  // same arithmetic.
  //
  // Reserved unconditionally, both of them: this rect is the widest layout, so
  // the backing drawn from it clears the slots a narrower row leaves empty.
  // See the comment at the top of this function.
  int chainLeft = logoLeft;
#ifdef FREEINK_CAP_GNSS
  chainLeft -= kHeaderGnssIconToBtGap + kHeaderGnssIconSize;
#endif
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  chainLeft -= kHeaderLoraIconRightGap + kHeaderLoraIconSize;
#endif
  const int transferIconLeft = chainLeft - kHeaderTransferIconToBtGap - kHeaderTransferIconSize;
#ifdef FREEINK_CAP_GNSS
  // The "UTC" label is part of the widest layout too, so it is reserved here
  // unconditionally -- including on BLE sessions, which never draw it.
  //
  // **Measured 2026-09-03: without this the label was 4 px short and refused to
  // draw at all** (drawHeaderStatusStrip()'s own fit check said so, twice: once
  // when it tried to squat in the transfer icon's slot, once after it got its
  // own link). This rect is the hard left edge, and a link the chain can take
  // that the rect has not reserved is a link that can never be taken.
  //
  // Not conditional on clockUtcOffsetQ, unlike the drawing: a rect that shrank
  // when the rider set an offset would stop refreshing pixels the previous
  // layout had written, which is the exact failure the comment at the top of
  // this function warns about.
  const int utcLabelReserve = renderer.getTextWidth(SMALL_FONT_ID, kHeaderUtcSuffix);
#else
  const int utcLabelReserve = 0;
#endif
  const int clockLeft =
      transferIconLeft - utcLabelReserve - kHeaderClockToTransferIconGap - headerClockSlotWidth(renderer);
  // Battery's real icon top is kHeaderMarginTop + 11, not +5: drawHeader()
  // hands drawBatteryRight() rect.y+5 (BaseTheme.cpp:374), and
  // drawBatteryRight() adds another +6 of its own (:99) before drawing the
  // outline. Missing that second +6 is what put this row 6px above the
  // battery instead of level with it.
  const int batteryIconTop = kHeaderMarginTop + 5 + 6;
  const int iconBottom = batteryIconTop + BaseMetrics::values.batteryHeight;
  const int iconTop = iconBottom - kHeaderIconHeight;

  // The clock's text sits 4px above the icon row (kHeaderTextTopY), so the
  // rect starts at whichever of the two is higher. Content drawn above the
  // rect would be outside what the windowed repaint refreshes.
  //
  // Safe to raise even though the place name shares those rows: this rect is
  // bounded horizontally to clockLeft..barsRight, and drawHeaderPlaceName()
  // truncates the name against clockLeft before drawing it. A box that reaches
  // further than its own glyphs is what erased this row twice already
  // (2026-08-08, see docs/map-header-status.md) -- this one does not.
  const int contentTop = std::min(iconTop, kHeaderTextTopY);
  x = clockLeft - kHeaderBackingPad;
  y = contentTop - kHeaderBackingPad;
  w = (barsRight - clockLeft) + kHeaderBackingPad * 2;
  h = (iconBottom - contentTop) + kHeaderBackingPad * 2;
}

int MapActivity::headerBarHeight() const {
  return kHeaderBarHeight + (mode_ == MapRideMode::Hike ? kHikeElevationLineHeight : 0);
}

int MapActivity::headerSeparatorY() const { return headerBarHeight(); }

int MapActivity::mapContentTop() const { return headerBarHeight() + 1; }

void MapActivity::drawHeaderStatus() {
  const int screenWidth = renderer.getScreenWidth();

  // One clear for the whole fixed strip, not the old per-element clear-rects
  // this replaced (GUI.drawHeader()'s own battery box, headerStatusRect()'s
  // BLE backing, and a manual pad below both). A place-name string shorter
  // than last frame's leaves no stale tail behind, because everything in
  // [0, kHeaderBarHeight) is wiped before anything is drawn.
  renderer.fillRect(0, 0, screenWidth, kHeaderBarHeight, false);

  // Read before drawing, not after: GUI.drawHeader() below does its own
  // isUsbConnected() read internally (BaseTheme.cpp) to paint the bolt. Two
  // separate reads race if the state flips between them; reading first means
  // a flip in that window is recorded as the *old* value, so the next poll
  // still sees a change and self-corrects with one extra repaint, rather
  // than latching a value that was never actually painted and leaving the
  // stale bolt stuck until the minute tick -- the exact failure this
  // mechanism exists to fix. Found in code review 2026-09-18, before it
  // shipped.
  drawnCharging_ = gpio.isUsbConnected();

  // Battery: same call every other screen makes (BaseTheme.cpp:363), with no
  // title/subtitle -- those draw nothing when null, leaving just the icon and
  // (setting-permitting) the percentage text this screen never had before.
  GUI.drawHeader(renderer, Rect{0, kHeaderMarginTop, screenWidth, kHeaderRowHeight}, nullptr, nullptr);

  drawHeaderStatusStrip();
  drawHeaderPlaceName();

  // The line the map's own content starts below -- GfxRendererCanvas's minY
  // (mapContentTop()) is what actually stops the map drawing above this, not
  // this line; this is only what a rider sees at the boundary.
  //
  // headerSeparatorY(), not the file-scope kHeaderBarHeight/kHeaderSeparatorY:
  // in Hike mode the bar is one line taller, and the separator belongs at its
  // bottom edge, below the elevation line drawHikeElevationLine() owns.
  renderer.fillRect(0, headerSeparatorY(), screenWidth, 1, true);
}

// Left side of the header: the nearest named place to the marker, from the
// same places walk drawMapLayers() already does for the dots
// (MapRenderer.h, MapNearestPlaces) -- no separate lookup, no second SD read.
//
// "Fine, coarse" (e.g. "Karlova Ves, Bratislava") when both a nearby
// village/suburb-tier point and a nearby city/town-tier point are in the
// currently loaded tiles; whichever one alone when only one is; nothing when
// neither is -- the tile format carries no link between the two
// (mapbuilder/build_config.json's place_ranks is a flat rank, not a
// hierarchy), so this is the closest available reading of "where am I"
// rather than a guaranteed "suburb of city" pair.
void MapActivity::drawHeaderPlaceName() {
  char text[MapNearestPlaces::kNameBufferLen * 2 + 4];
  // A destination takes this slot from the place name, and the priority is
  // right: a rider who just chose a spring cares less about being near
  // Solosnica than about which way it is and how far
  // (../../../docs/safety-concept.md, "The header readout").
  if (destHeaderText(text, sizeof(text))) {
    drawnDestDistance_ = destQuantisedDistance();
    drawnDestSector_ = destSector();
    drawnDestPresent_ = true;
  } else if (nearestPlaces_.hasFine && nearestPlaces_.hasCoarse) {
    drawnDestPresent_ = false;
    snprintf(text, sizeof(text), "%s, %s", nearestPlaces_.fineName, nearestPlaces_.coarseName);
  } else if (nearestPlaces_.hasFine) {
    drawnDestPresent_ = false;
    snprintf(text, sizeof(text), "%s", nearestPlaces_.fineName);
  } else if (nearestPlaces_.hasCoarse) {
    drawnDestPresent_ = false;
    snprintf(text, sizeof(text), "%s", nearestPlaces_.coarseName);
  } else {
    drawnDestPresent_ = false;
    return;  // nothing loaded near the marker -- left blank, not a placeholder
  }

  int stripX, stripY, stripW, stripH;
  headerStatusRect(stripX, stripY, stripW, stripH);
  // kHeaderPlaceNameLeftX, not kTextX -- confirmed on hardware 2026-08-11 that
  // this text wants 2px more air from the left edge than the debug readout's
  // own margin gives it.
  const int maxWidth = stripX - kHeaderPlaceNameLeftX - kHeaderPlaceNameRightGap;
  if (maxWidth <= 0) return;

  // Same truncate-until-fits loop the debug window uses (MapDebugOverlay::
  // paint()) -- GfxRenderer::drawText does not clip and drawPixel logs every
  // off-panel pixel, so an untruncated name running into the icon cluster
  // would flood the log as well as overlap it.
  for (size_t len = strlen(text); len > 0 && renderer.getTextWidth(UI_10_FONT_ID, text) > maxWidth; --len) {
    text[len - 1] = '\0';
  }

  // +3: confirmed on hardware 2026-08-11 that the plain centred value (0
  // here, integer division rounding down) put the glyphs' own top pixel
  // flush against row 0 with no air above them; +1 and +2 still read as too
  // tight.
  const int y = (kHeaderBarHeight - renderer.getLineHeight(UI_10_FONT_ID)) / 2 + 3;
  renderer.drawText(UI_10_FONT_ID, kHeaderPlaceNameLeftX, y, text, true);
}

// Hike mode's second header line, below drawHeaderPlaceName()'s row and above
// headerSeparatorY(): elevation, when a fix has ever carried one, and the
// rider's own lat/lon -- riderLatE7()/riderLonE7(), not lastLatE7_/lastLonE7_
// directly. Those track whatever is on screen, and panBy() repoints them at
// the pan target while Observe mode is up (riderLatE7()'s own comment); this
// line answers "where is the rider", which does not change just because they
// panned to look around. Ride and Tourist draw nothing here -- mode_ is the
// only gate, and a rider who switches mode picks the line up or loses it on
// the full frame switchMode() already forces.
void MapActivity::drawHikeElevationLine() {
  if (mode_ != MapRideMode::Hike) return;
  if (!hasReceivedAny_) {
    // A place found by name before any fix: the line says where the rider is,
    // and 0,0 is not that. Cleared so the first fix reads as a change.
    drawnHikeLineText_[0] = '\0';
    return;
  }

  // Full text, coords-then-altitude, is still what drawnHikeLineText_ holds
  // for updateHikeElevationLine()'s change check -- unrelated to whether the
  // icon fits below, which is a drawing-layout question, not a "did anything
  // change" one.
  char fullText[sizeof(drawnHikeLineText_)];
  formatHikeLineText(fullText, sizeof(fullText), hasAltitudeReading_, lastAltitudeM_,
                     static_cast<double>(riderLatE7()) / 1e7, static_cast<double>(riderLonE7()) / 1e7);
  strncpy(drawnHikeLineText_, fullText, sizeof(drawnHikeLineText_) - 1);
  drawnHikeLineText_[sizeof(drawnHikeLineText_) - 1] = '\0';

  // Stays clear of the compass's own white halo (drawCompass(), drawn earlier
  // this frame) -- its left edge is the hard right bound for both this row's
  // backing and its content, not the screen edge. A full-width backing drawn
  // after the compass would erase the compass's halo and glyph underneath it
  // -- judged on the panel 2026-08-26. Same reasoning drawHeaderPlaceName()
  // already uses against the icon cluster's headerStatusRect(), just against
  // a different right-hand neighbour.
  const int compassHaloLeft =
      (renderer.getScreenWidth() - kCompassCenterMarginRight) - (kCompassGlyphRadius + kCompassHaloMargin);
  const int maxContentWidth = compassHaloLeft - kHikeElevationLeftX - kHeaderPlaceNameRightGap;
  if (maxContentWidth <= 0) return;

  // Backing first, same reasoning as the icon strip's and the place name's:
  // this rect can land over last frame's separator or last frame's own
  // shorter/longer content, not blank margin.
  renderer.fillRect(0, kHeaderBarHeight, compassHaloLeft, kHikeElevationLineHeight, false);

  // SMALL_FONT_ID, not UI_10_FONT_ID: this is secondary information, the same
  // weight as the clock/battery percentage in row one, not the primary
  // place-name label -- UI_10 judged too large on the panel, 2026-08-26.
  //
  // No +3 correction here, unlike drawHeaderPlaceName()'s: that offset was
  // tuned on hardware for UI_10_FONT_ID centred in row one
  // (kHeaderPlaceNameLeftX's own comment, 2026-08-11) and does not carry over
  // to a different font in a different row -- judged 2-3px too low on the
  // panel at +3, 2026-08-26. The plain centred value still read 1-2px low on
  // the simulator the same day, hence -2 here.
  const int textY = kHeaderBarHeight + (kHikeElevationLineHeight - renderer.getLineHeight(SMALL_FONT_ID)) / 2 - 2;

  // Coordinates first, maintainer's order, 2026-08-26. Own truncate-until-fits
  // loop, same shape as drawHeaderPlaceName()'s -- coordinates are the one
  // thing this line always has, so they are what survives when the icon and
  // altitude do not fit, not what gets chopped mid-string to make room.
  char coordsStr[32];
  {
    char latStr[16];
    char lonStr[16];
    formatDms(static_cast<double>(riderLatE7()) / 1e7, /*isLat=*/true, latStr, sizeof(latStr));
    formatDms(static_cast<double>(riderLonE7()) / 1e7, /*isLat=*/false, lonStr, sizeof(lonStr));
    snprintf(coordsStr, sizeof(coordsStr), "%s %s", latStr, lonStr);
  }
  for (size_t len = strlen(coordsStr); len > 0 && renderer.getTextWidth(SMALL_FONT_ID, coordsStr) > maxContentWidth;
       --len) {
    coordsStr[len - 1] = '\0';
  }
  renderer.drawText(SMALL_FONT_ID, kHikeElevationLeftX, textY, coordsStr, true);

  if (!hasAltitudeReading_) return;

  // Mountain icon before the altitude value it belongs to, same reading order
  // a rider already gets from a compass rose or a trailhead sign -- picked
  // over a bare "m" suffix, 2026-08-26 (docs/map-header-status.md, "Hike
  // mode's second line"). Dropped whole, not truncated, when the row is
  // already full of coordinates -- a half-drawn icon or a unit with no
  // number is worse than neither.
  char altStr[16];
  snprintf(altStr, sizeof(altStr), "%d m", static_cast<int>(lastAltitudeM_));
  const int coordsWidth = renderer.getTextWidth(SMALL_FONT_ID, coordsStr);
  const int altWidth = renderer.getTextWidth(SMALL_FONT_ID, altStr);
  const int iconSize = icon_mountain_16.w;
  // No gap between the icon and altWidth below -- the icon sits directly
  // against the value it belongs to.
  const int neededWidth = coordsWidth + kHikeIconGapBefore + iconSize + altWidth;
  if (neededWidth > maxContentWidth) return;

  const int iconX = kHikeElevationLeftX + coordsWidth + kHikeIconGapBefore;
  // -2: centred like the text above, then nudged up the same amount --
  // judged 2px low against the text baseline on the panel, 2026-08-26.
  const int iconY = kHeaderBarHeight + (kHikeElevationLineHeight - iconSize) / 2 - 2;
  // drawMono1bpp(), not drawIcon(): drawIcon() applies a quarter-turn meant
  // for forced-Portrait UI themes, which turned the map's own pin glyphs
  // rot270 on this screen (GfxRenderer.h, drawMono1bpp()'s own comment,
  // measured 2026-08-17). This icon sits over the plain white backing this
  // function already filled, not over live map lines, so the single ink pass
  // below is enough -- no silhouette-then-outline mask needed.
  //
  // Holds even when a neighboring call in the same function uses its own
  // extra rotation (drawTextRotated90CW()) for an unrelated, glyph-specific
  // reason -- do not reason from that to drawIcon() being safe nearby.
  // docs/map-observation-mode.md's zoom-icon finding, 2026-10-20, is the exact
  // way that reasoning went wrong for the side-hint box's "+"/"-" icons.
  renderer.drawMono1bpp(icon_mountain_16.bits, iconX, iconY, iconSize, iconSize, true);
  renderer.drawText(SMALL_FONT_ID, iconX + iconSize, textY, altStr, true);
}

// Keeps the hike line honest between full frames -- same windowed-repaint
// shape as updateHeaderStatus(): polled, not checked every tick, and the
// panel is only spent on a real change (drawnHikeLineText_ actually differs),
// rate-capped so a fix arriving every second or two at hiking pace does not
// spend a waveform pass on every one of them.
void MapActivity::updateHikeElevationLine() {
  // The frame being composed reads the same values and draws them itself, so a
  // partial repaint here buys nothing and would race its framebuffer.
  if (frameInFlight()) return;
  // Same gate as updateHeaderStatus(): nothing to keep honest before a frame
  // exists that carries a header row at all.
  if (!headerRowDrawn_ || !hasReceivedAny_ || mode_ != MapRideMode::Hike) return;

  const uint32_t now = millis();
  if (nextHikeLinePollMs_ != 0 && now < nextHikeLinePollMs_) return;
  nextHikeLinePollMs_ = now + kHeaderPollMs;

  char candidate[sizeof(drawnHikeLineText_)];
  formatHikeLineText(candidate, sizeof(candidate), hasAltitudeReading_, lastAltitudeM_,
                     static_cast<double>(riderLatE7()) / 1e7, static_cast<double>(riderLonE7()) / 1e7);
  if (strcmp(candidate, drawnHikeLineText_) == 0) return;
  if (now < nextHikeLineRepaintMs_) return;
  nextHikeLineRepaintMs_ = now + kHikeLineRepaintMs;

  drawHikeElevationLine();

  // Windowed, like the row above: the map on the rest of the panel is
  // untouched and a full refresh would cost a second to redraw something a
  // few characters wide.
  if (!queueWindow(0, kHeaderBarHeight, renderer.getScreenWidth(), kHikeElevationLineHeight,
                   PowerTelemetry::WindowSite::Status)) {
    LOG_ERR(kLogTag, "hike elevation line window rejected");
  }
}

void MapActivity::drawHeaderStatusStrip() {
  const int screenWidth = renderer.getScreenWidth();

  // BLE: bars right-anchored clear of the battery block (icon plus its own
  // worst-case text), then a small Bluetooth logo to their left. "100%" is
  // the widest string drawBatteryRight ever draws (BaseTheme.cpp:118-120) --
  // measured here, not guessed, after a guessed 32px allowance (2026-08-06)
  // turned out too tight for some percentages and let the bars run into the
  // text.
  //
  // Every horizontal position here is a link in a right-to-left chain, so a
  // slot that is not drawn does not leave a hole -- everything left of it moves
  // right by itself.
  //
  // **Which links exist depends on which radio this session runs** (bleInUse_,
  // MapActivity.h). The row shows the source the map actually has and says
  // nothing about the other one -- maintainer's call, 2026-09-03. An icon for a
  // radio that was never started is worse than no icon: it invites the reader to
  // conclude the link is merely down, which is a different and fixable problem.
  //
  // headerStatusRect() deliberately does **not** follow this. It re-derives the
  // widest chain unconditionally (see its own comment), so the opaque backing
  // drawn from it clears whatever slots a narrower row leaves empty. That is the
  // one place the two are allowed to disagree, and it is why they may: the rect
  // must be a superset of what is drawn, never a match for it.
  const int batteryX = screenWidth - kHeaderMarginRight - BaseMetrics::values.batteryWidth;
  const int worstCasePercentWidth = renderer.getTextWidth(SMALL_FONT_ID, "100%");
  const int barsRight = batteryX - worstCasePercentWidth - BaseTheme::batteryPercentSpacing - kHeaderGroupGap;

  // The rect the windowed repaint refreshes, taken before the chain rather than
  // with the backing below: it is the hard left edge, and the UTC label is the
  // one link whose width comes from a font instead of a constant. Nothing may
  // be laid out left of backingX -- those pixels are never refreshed, so they
  // would draw once and then stay.
  int backingX, backingY, backingW, backingH;
  headerStatusRect(backingX, backingY, backingW, backingH);

  // Walks leftwards. Each block that draws something consumes its own width
  // plus the gap to whatever it sits next to.
  int chainRight = barsRight;
  int barsLeft = 0;
  int logoLeft = 0;
  if (bleInUse_) {
    barsLeft = chainRight - kHeaderBleBarsWidth;
    logoLeft = barsLeft - kHeaderBtToBarsGap - kHeaderBtLogoWidth;
    chainRight = logoLeft;
  }
#ifdef FREEINK_CAP_GNSS
  // The receiver's glyph, only when the receiver is the source. kHeaderGnss-
  // IconToBtGap is reused as the gap on its left even when no Bluetooth logo
  // sits there: the constant is the spacing this icon was laid out with, and
  // giving it a second name for the same number would be two numbers to keep
  // level.
  int gnssIconLeft = 0;
  int gnssBarsLeft = 0;
  clockShowsUtc_ = false;
  if (!bleInUse_) {
    // Same slot the BLE bars use on the other kind of session, and the same
    // order: the glyph sits left of its bars exactly as the Bluetooth logo sits
    // left of its own. One row, one grammar.
    gnssBarsLeft = chainRight - kHeaderBleBarsWidth;
    chainRight = gnssBarsLeft - kHeaderBtToBarsGap - kHeaderGnssIconSize;
    gnssIconLeft = chainRight;
    chainRight = gnssIconLeft - kHeaderGnssIconToBtGap;

    // Whether the clock carries the UTC suffix. **Only while it really is UTC.**
    // A GNSS session has no timezone to work from (clockTick()), so with
    // clockUtcOffsetQ at its default of 48 the row shows UTC -- measured
    // 2026-09-03, it read 19:53 at 21:55 CEST, a clock two hours slow with
    // nothing on the panel admitting it. The suffix is what admits it.
    //
    // Once the rider sets an offset the clock is their local time, exactly like
    // the BLE path, and the suffix would be false. Showing it on every GNSS
    // session was considered and rejected on that -- a label that lies about the
    // number it is attached to is worse than no label (maintainer's call).
    //
    // No repaint tracking of its own, and it needs none: the only thing that
    // makes it appear or vanish is clockUtcOffsetQ, and changing that changes
    // the clock's own minute, which updateHeaderStatus() already treats as a
    // repaint reason.
    clockShowsUtc_ = SETTINGS.clockUtcOffsetQ == 48;
  }
#endif
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // The LoRa glyph takes its slot only while the radio is actually up, which
  // on this screen means the map is holding it (src/lora/LoraPresence.h). An
  // icon for a radio nobody started would invite exactly the wrong reading --
  // "the link is merely down" -- which is the argument the transfer icon above
  // already makes for itself.
  const LoraPresenceStatus loraStatus = loraPresenceStatus();
  int loraIconLeft = 0;
  if (loraStatus.meshRunning) {
    // **`chainRight` arrives in one of two conventions, and this is the first
    // link that can follow either.** The Bluetooth branch leaves the logo's
    // *left edge*, with no gap taken yet; the GNSS branch leaves its icon's
    // left edge with the gap to its left already subtracted. Each downstream
    // block today matches whichever predecessor can run before it, so the
    // disagreement was invisible until a link appeared that both of them
    // feed.
    //
    // Reported off the panel 2026-10-23: on a phone session the glyph sat
    // flush against the Bluetooth logo, because this block took no gap and
    // the branch above had not taken one either. So the gap is taken here
    // only when nobody took it, and the convention this block received is the
    // one it passes on -- changing either branch instead would move the clock
    // on a session this icon is not even drawn in. Unifying the two is
    // T-2045.
    loraIconLeft = chainRight - (bleInUse_ ? kHeaderLoraIconRightGap : 0) - kHeaderLoraIconSize;
    chainRight = loraIconLeft - (bleInUse_ ? 0 : kHeaderLoraIconRightGap);
  }
#endif

  // The transfer icon's slot leaves the chain with the icon. Leaving it reserved
  // on a GNSS session is what put 14 px of nothing between the clock and the
  // UTC label, so the label read as belonging to the glyph on its other side
  // (reported off a panel shot, 2026-09-03). A slot nothing can ever draw in is
  // not a slot, it is a hole.
  int transferIconLeft = chainRight;
  if (bleInUse_) {
    transferIconLeft = chainRight - kHeaderTransferIconToBtGap - kHeaderTransferIconSize;
    chainRight = transferIconLeft;
  }
  // The clock is right-aligned against whatever the chain has left, which is the
  // transfer icon on a BLE session and the UTC label (or the GNSS glyph) on a
  // GNSS one.
  const int clockSlotRight = chainRight - kHeaderClockToTransferIconGap;
  const int batteryIconTop = kHeaderMarginTop + 5 + 6;
  const int iconBottom = batteryIconTop + BaseMetrics::values.batteryHeight;
  const int iconTop = iconBottom - kHeaderIconHeight;

  // White backing first, like the compass halo and the busy badge: this can
  // land on live map lines, not blank margin. Rect computed above.
  renderer.fillRect(backingX, backingY, backingW, backingH, false);

  // The clock, leftmost, when the phone has ever sent a non-zero utc. 24-hour
  // only: SETTINGS.clockFormat exists but its menu entry is hidden on hardware
  // with no RTC (StatusBarSettingsActivity.h:26), so honouring it here would
  // read a setting the rider cannot reach.
  //
  // Right-aligned inside its reserved slot so the colon does not walk
  // sideways between "9:05" and "10:05" -- the slot is sized for the widest
  // string ("00:00"), and a narrower one hangs off its right edge, against
  // the transfer icon, rather than shifting the whole field.
  uint32_t localNow = 0;
  const int16_t clockTickNow = clockTick(localNow);
  if (clockTickNow >= 0) {
    const uint32_t secondsOfDay = localNow % 86400u;
    // Sized for "00:00" plus the " UTC" suffix and the terminator.
    char clockText[12];
    if (clockIsCoarse()) {
      // "12:5*": the tens of minutes, then a mark standing in for the withheld
      // digit. Not "12:50", which would claim a minute it does not have.
      //
      // The mark was '_' first. **Judged on the panel 2026-08-22 and rejected**:
      // an underscore at SMALL_FONT_ID is invisible against the baseline, so
      // "8:0_" read as "8:0" -- which the maintainer described as looking like a
      // football score rather than a clock. '*' fills the digit's slot and is
      // roughly round, so the hh:mm shape survives. '?' was ruled out on paper
      // for reading as an error rather than as a withheld digit.
      snprintf(clockText, sizeof(clockText), "%u:%u*", static_cast<unsigned>(secondsOfDay / 3600u),
               static_cast<unsigned>((secondsOfDay % 3600u) / 60u / kClockCoarseMinutes));
    } else {
      snprintf(clockText, sizeof(clockText), "%u:%02u", static_cast<unsigned>(secondsOfDay / 3600u),
               static_cast<unsigned>((secondsOfDay % 3600u) / 60u));
    }
#ifdef FREEINK_CAP_GNSS
    if (clockShowsUtc_) {
      std::strncat(clockText, kHeaderUtcSuffix, sizeof(clockText) - std::strlen(clockText) - 1);
    }
#endif
    int textX = clockSlotRight - renderer.getTextWidth(SMALL_FONT_ID, clockText);
#ifdef FREEINK_CAP_GNSS
    // headerStatusRect() reserves the suffix (see there), so this cannot
    // normally fire -- but the reserve measures " UTC" on its own while this
    // measures one combined string, and the kerning between the last digit and
    // the space is the difference between the two. Drop the suffix rather than
    // draw left of the refresh window, where the pixels are written once and
    // never cleared.
    if (clockShowsUtc_ && textX < backingX) {
      LOG_ERR(kLogTag, "header: clock with '%s' runs %d px outside the refresh window -- suffix dropped",
              kHeaderUtcSuffix, backingX - textX);
      clockText[std::strlen(clockText) - std::strlen(kHeaderUtcSuffix)] = '\0';
      clockShowsUtc_ = false;
      textX = clockSlotRight - renderer.getTextWidth(SMALL_FONT_ID, clockText);
    }
#endif
    // kHeaderTextTopY, not iconTop: this is text standing next to the battery
    // percentage, and the two rows are 4px apart. headerStatusRect() starts at
    // whichever is higher, so this stays inside the refreshed window.
    renderer.drawText(SMALL_FONT_ID, textX, kHeaderTextTopY, clockText, true);
    // The same quantised value the repaint decision compares against.
    drawnClockMinute_ = clockTickNow;

  } else {
    drawnClockMinute_ = -1;
  }

  // The transfer icon, while a transfer this screen asked for is outstanding.
  // Drawn from autoSyncPending_ rather than from transferIconShown_: this
  // function paints what is true, and transferIconShown_ only records what the
  // panel was last told -- which this call is about to make current.
  //
  // drawMono1bpp(), not drawIcon(): drawIcon() bakes in a quarter turn that
  // assumes the forced-Portrait UI themes (GfxRenderer.cpp, drawIcon()'s own
  // comment), and this row renders in whatever orientation the device is held
  // in, same as the compass and the Bluetooth logo it sits next to.
  //
  // Guarded on bleInUse_ as well, though autoSyncPending_ cannot rise without a
  // link: autosync only counts tiles the phone was asked for, and asking goes
  // through isCommandSubscribed(). The guard is here so the row's rule reads as
  // one rule -- BLE icons iff BLE -- rather than as an accident of another
  // counter staying zero.
  const bool showTransferIcon = bleInUse_ && autoSyncPending_ > 0;
  if (showTransferIcon) {
    renderer.drawMono1bpp(icon_transferBle.bits, transferIconLeft, iconTop, icon_transferBle.w, icon_transferBle.h,
                          true);
  }
  transferIconShown_ = showTransferIcon;

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // **Its own block, not inside the transfer icon's.** It lived in there for
  // one build and drew only when a BLE tile transfer happened to be running,
  // which is almost never -- a screenshot caught it and the compiler could
  // not. The two icons share a row and nothing else.
  //
  // Which of the two glyphs says what the rider needs to know: the antenna
  // means the node is listening and telling nobody anything, the tower means a
  // beacon is armed and this device is putting its name and position on the
  // air. Those are different consents and they get different pictures.
  if (loraStatus.meshRunning) {
    const freeink::Icon& loraGlyph = loraStatus.beaconSec != 0 ? icon_loraBeaconing : icon_loraListening;
    renderer.drawMono1bpp(loraGlyph.bits, loraIconLeft, iconTop, loraGlyph.w, loraGlyph.h, true);
  }
  drawnLoraState_ = loraHeaderState();
#endif

#ifdef FREEINK_CAP_GNSS
  // The receiver's state, whenever the receiver is what this session uses.
  // drawMono1bpp() for the same reason as the transfer icon above.
  //
  // **This used to be drawn always, with "off" as one of three states**, so a
  // rider could tell "no receiver running" from "no icon yet". That reasoning
  // expired on 2026-09-03, when the map stopped running both radios at once:
  // the phone path now draws Bluetooth icons and no GNSS icon, so there is no
  // "no icon yet" case left to be confused with. Off still has a glyph, and it
  // now means the one thing worth telling -- the rider asked for the receiver
  // and it is not running (start failed, or `gnss.running()` went false).
  if (!bleInUse_) {
    const GnssHeaderState state = gnssHeaderState();
    const freeink::Icon& glyph = state == GnssHeaderState::Fixed     ? icon_gnssFixed
                                 : state == GnssHeaderState::Seeking ? icon_gnssSearching
                                                                     : icon_gnssOff;
    renderer.drawMono1bpp(glyph.bits, gnssIconLeft, iconTop, glyph.w, glyph.h, true);
    drawnGnssState_ = state;

    // Bars: count = satellites tracked, height = the best one's signal.
    // MapGnssBars owns both ladders and their hysteresis.
    //
    // An empty block is the useful case, not a missing one. On 2026-09-04 the
    // receiver saw nothing at all for fifteen minutes outdoors and the panel
    // said only "searching" -- a state it also shows when a fix is two seconds
    // away. Four empty slots say "it hears nothing", which is a different
    // problem with a different answer, and it needs no cable to read.
    const MapGnssBars::Block block = MapGnssBars::resolve(gnss.satsWithSignal(), gnss.bestSnr(), drawnGnssBlock_);
    const int filled = block.bars;
    const int barHeight = MapGnssBars::barHeightPx(block.heightStep, kHeaderIconHeight);
    for (int i = 0; i < kHeaderGnssBarCount; ++i) {
      const int x = gnssBarsLeft + i * (kHeaderBleBarWidth + kHeaderBleBarGap);
      if (i < filled && barHeight > 0) {
        renderer.fillRect(x, iconBottom - barHeight, kHeaderBleBarWidth, barHeight, true);
      } else {
        // A baseline tick, not an outlined bar: an outline at this size reads as
        // a filled one from arm's length, and "not tracked" has to be legible at
        // a glance or the block says nothing.
        renderer.fillRect(x, iconBottom - 1, kHeaderBleBarWidth, 1, true);
      }
    }
    drawnGnssBlock_ = MapGnssBars::State{block.bars, block.heightStep};
  }
#endif

  // Everything below is the phone link, and this session may not have one.
  // Returning rather than nesting: the bars branch below has its own early
  // return, so a wrapping `if` would put the function's real end in two places.
  // The drawn-state trackers are cleared first, so updateHeaderStatus() compares
  // against a row that shows no link rather than against the last one that did.
  if (!bleInUse_) {
    drawnLinkConnected_ = false;
    drawnBleBars_ = 0;
    lastKnownBleBars_ = 0;
    return;
  }

  // Logo: a small hand-drawn Bluetooth rune -- a vertical spine (the actual
  // Bluetooth glyph's ascender/descender) plus two chevron wings crossing it,
  // same "vector glyph via GfxRenderer primitives" approach as the compass.
  // No bitmap asset exists at this size; the 32x32 menu icon
  // (components/icons/bluetooth.h) is for the home-screen launcher, not a
  // 14px status row. logoLeft is the spine's x -- the wings reach right of it
  // by kHeaderBtLogoWidth, crossing the spine at top, mid and bottom.
  const int logoQuarter = iconTop + kHeaderIconHeight / 4;
  const int logoMid = iconTop + kHeaderIconHeight / 2;
  const int logoThreeQuarter = iconTop + (kHeaderIconHeight * 3) / 4;
  const int logoTipX = logoLeft + kHeaderBtLogoWidth;
  renderer.drawLine(logoLeft, iconTop, logoLeft, iconBottom, 1, true);           // spine
  renderer.drawLine(logoLeft, iconTop, logoTipX, logoQuarter, 1, true);          // upper wing, down to tip
  renderer.drawLine(logoTipX, logoQuarter, logoLeft, logoMid, 1, true);          // upper wing, back to spine
  renderer.drawLine(logoLeft, logoMid, logoTipX, logoThreeQuarter, 1, true);     // lower wing, down to tip
  renderer.drawLine(logoTipX, logoThreeQuarter, logoLeft, iconBottom, 1, true);  // lower wing, back to spine

  auto& ble = freeink::BlePositionServer::getInstance();
  // The connection interval, **not** the MTU.
  //
  // This row answers one question for the rider: is my phone there. The
  // interval is set in `onConnect` and zeroed in `onCentralDisconnect`, so it
  // means exactly that and nothing else.
  //
  // The MTU does not. The *central* initiates the ATT exchange and many never
  // do: measured 2026-08-07, a BlueZ client connected, subscribed, ran `tiles`
  // and read every reply line while `negotiatedMtu()` stayed 0 -- and this row,
  // which used to test the MTU, drew the "no link" X through the whole session.
  // `info` omitting its `mtu` line was what proved it.
  const bool connected = ble.connIntervalMs() != 0;
  // Recorded on both paths, so updateHeaderStatus() compares against what is
  // actually on the panel rather than against the last thing it decided.
  drawnLinkConnected_ = connected;
  if (!connected) {
    // X across the bar slot, same "not present" convention as the WiFi
    // indicator (CrossPointWebServerActivity.cpp:483-486).
    renderer.drawLine(barsLeft, iconTop, barsLeft + kHeaderBleBarsWidth, iconBottom, 2, true);
    renderer.drawLine(barsLeft, iconBottom, barsLeft + kHeaderBleBarsWidth, iconTop, 2, true);
    drawnBleBars_ = 0;
    // A new connection starts owing nothing to the last one's signal.
    lastKnownBleBars_ = 0;
    return;
  }

  const int bars = resolveBleBars(ble.rssi());
  drawnBleBars_ = bars;
  for (int i = 0; i < kHeaderBleBarCount; ++i) {
    const int barHeight = (i + 1) * kHeaderIconHeight / kHeaderBleBarCount;
    const int x = barsLeft + i * (kHeaderBleBarWidth + kHeaderBleBarGap);
    const int y = iconBottom - barHeight;
    if (i < bars) {
      renderer.fillRect(x, y, kHeaderBleBarWidth, barHeight, true);
    } else {
      renderer.drawRect(x, y, kHeaderBleBarWidth, barHeight, true);
    }
  }
}

void MapActivity::drawZoomSideHints() {
  // GUI.drawSideButtonHints(), not a hand-drawn box: every theme (Lyra,
  // RoundedRaff, ...) overrides it with its own rounded, correctly margined
  // box (e.g. LyraTheme.cpp:395-445), and hand-copying one theme's private
  // layout constants here (tried 2026-08-06, reverted) drifts the moment
  // that theme's numbers change and only matches the one theme copied.
  //
  // Symbols, not words: "Zoom In"/"Zoom Out" rotated into a ~30px-wide box
  // reads as a blur. A single glyph is legible at that size and needs no font
  // control to prove it -- same "symbol over word in a tight space" call as
  // KeyboardEntryActivity.cpp:947's ">"/"<".
  //
  // Icons (side_hint_icons.h), not text, as of 2026-10-18 -- maintainer's
  // call. The original plain-text "+"/"--" read too faint on the glass to be
  // sure which box did what, and "--" (two ASCII hyphens, doubled because a
  // single one rendered as barely a dot through this box's rotation -- see
  // docs/map-observation-mode.md's "zoom side hints" finding) was a
  // workaround for that, not a design choice. `icon_plus`/`icon_minus` are
  // Lucide glyphs baked bold (scripts/gen_side_hint_icons.py, stroke-width
  // bumped from Lucide's default 2) specifically to read clearly at this
  // box's size. topBtn/bottomBtn below still carry the plain "+"/"-"
  // characters -- unused for display once an icon is given (BaseTheme.cpp/
  // LyraTheme.cpp's drawSideButtonHints() draws the icon instead and ignores
  // the text), but still read by rememberSideLabels() and the
  // present/disabled checks the box's border and fill rely on.
  //
  // UI_10_FONT_ID stays the fontId argument: it is unused for a drawn icon,
  // but drawSideButtonHints() still takes one (every other caller still
  // needs it), and the pan arrows below show it is the box's established
  // size regardless.
  //
  // Disabled at a ladder end, not hidden: this box has no row to remove, so
  // it takes the same "still there, tucked toward the edge" treatment
  // LyraTheme::drawButtonHints() already gives an empty front-hint label
  // (its SMALL-sized button), via drawSideButtonHints()'s new
  // topDisabled/bottomDisabled -- Base draws it as absent instead, matching
  // its own front-hint convention. The menu's Zoom In/Out rows already hide
  // at these exact bounds (openMapMenu(), zoomStep() > 0 / zoomStep() + 1 <
  // kZoomStepCount) -- this box just didn't check them before. topBtn is
  // Up/stepZoom(-1) (zoom in), bottomBtn is Down/stepZoom(+1) (zoom out).
  const bool atMostZoomedIn = zoomStep() == 0;
  const bool atMostZoomedOut = zoomStep() + 1 >= MapViewport::kZoomStepCount;
  GUI.drawSideButtonHints(renderer, "+", "-", UI_10_FONT_ID, atMostZoomedIn, atMostZoomedOut, /*bold=*/true, &icon_plus,
                          &icon_minus);
}

void MapActivity::drawPanSideHints() {
  // Same box as drawZoomSideHints(), same plain-literal-glyph reasoning --
  // Up/Down pan instead of zooming while Observe is active. Real arrow
  // glyphs (U+2190-U+2193), not ASCII stand-ins: the interval was added to
  // ubuntu_10_regular.h/ubuntu_10_bold.h from OpenDyslexic-Bold.otf, the only
  // builtin source face that actually has them (Ubuntu/NotoSans do not, and
  // OpenDyslexic's Regular cut of the same glyphs read too thin on the
  // panel) -- convert-builtin-fonts.sh's fontstack-fallback pattern, same as
  // the Hebrew/Arabic supplement two faces down the same stack.
  //
  // UI_10_FONT_ID, not the side-hint default SMALL_FONT_ID: two points
  // bigger and the only one of the two with the arrow interval at all.
  // SMALL_FONT_ID is shared by every other screen's side/button hints
  // (boot, sleep, file browser, wifi, keyboard...) -- sizing it up for
  // legible arrows here would resize hints everywhere else too, for no
  // reason those screens asked for. drawSideButtonHints()'s fontId
  // parameter (BaseTheme.h/LyraTheme.h) exists so this screen can pick a
  // different one without touching any of them.
  //
  // Fed sideways on purpose: every drawSideButtonHints() caller's text goes
  // through drawTextRotated90CW() (BaseTheme.cpp), a 90-degree *clockwise*
  // rotation -- fine for "+"/"--" (rotation-symmetric enough to still read),
  // wrong for a directional glyph. Confirmed on hardware: right-arrow
  // rotated CW 90 deg lands pointing up, left-arrow lands pointing down. So
  // the physical Up button (topBtn) gets "->" and Down (bottomBtn) gets
  // "<-" -- what is actually wired to which glyph only makes sense after
  // you account for the rotation, not before.
  GUI.drawSideButtonHints(renderer, "→", "←", UI_10_FONT_ID);
}

void MapActivity::layoutDebugOverlay() {
  // mapContentTop(), never the file-scope kHeaderBarHeight: in Hike mode the
  // header carries a second row and the window has to start below it. This is
  // the bug the old compile-time kTextTopY could not express -- see
  // kDebugGapBelowHeader.
  const int top = mapContentTop() + kDebugGapBelowHeader;
  // The compass's halo left edge, computed the same way drawHikeElevationLine()
  // computes its own right bound. The compass is drawn earlier in the frame,
  // so a box running past this would erase halo and glyph alike.
  const int compassHaloLeft =
      (renderer.getScreenWidth() - kCompassCenterMarginRight) - (kCompassGlyphRadius + kCompassHaloMargin);
  // kScaleMarginBottom is the same clearance line the scale bar and the busy
  // badge already bottom out on, so a window that grew that far would be
  // arguing with them for the same pixels. Nothing reserves that many rows
  // today; this is the guarantee, not the expectation.
  const int bottomLimit = renderer.getScreenHeight() - kScaleMarginBottom;
  // Clear of a side box on the left edge (X3, X4 Pro), whether or not it is drawn
  // now: the window repaints on its own, without the hints, so a box it covered
  // stayed white on the glass until the next full frame (review 2026-12-05).
  // insetLeft + kTextX: the same gap from the box that the text keeps from the
  // screen edge, which is what keeps the window's 3 px pad (MapDebugOverlay.cpp,
  // kPad) off the box.
  int insetLeft = 0, insetRight = 0;
  sideHintEdgeInsets(insetLeft, insetRight);
  const int textLeft = std::max(kTextX, insetLeft + kTextX);
  debug_.setLayout(UI_10_FONT_ID, textLeft, top, compassHaloLeft - kDebugGapBeforeCompass, bottomLimit);
}

// Keeps the debug window current between full frames. Same polled, windowed
// shape as updateHeaderStatus() and updateHikeElevationLine(): the panel is
// only spent when a slot's text actually differs from what is on it.
//
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
// What the radio is doing, in the one window a walker can see it from.
//
// **Rate limited to the debug window's own poll, and that is not tidiness.**
// `loraPresenceStatus()` and `loraPresenceSnapshot()` both take the chip
// mutex, which is held by the radio task for the whole of a serviced receive
// -- so calling either one per `loop()` tick would put the UI task behind the
// radio several hundred times a second to decide whether a text row changed.
// That is the exact cost `loraPresenceIndicator()` exists to avoid for the
// header glyph (`LoraPresence.h`); the glyph needs no lock and this row does,
// so this one pays for it once a second instead of never.
//
// Only one peer is copied. The snapshot is newest-heard-first, so peer zero
// is the last node that spoke, and a `max` of one costs a single record
// rather than the 1.2 kB a full table copy would move under that lock.
void MapActivity::updateLoraDebugRow() {
  if (!SETTINGS.mapDebugInfo) return;
  const uint32_t now = millis();
  if (nextLoraDebugMs_ != 0 && now < nextLoraDebugMs_) return;
  nextLoraDebugMs_ = now + kLoraDebugPollMs;

  const LoraPresenceStatus st = loraPresenceStatus();
  if (!st.meshRunning) {
    // **Off means gone, not a row saying "off".** Maintainer's call,
    // 2026-10-23, overriding a first version that printed `lora off` so a
    // walker could tell a quiet channel from a radio that never came up.
    // That reading is answered by the header glyph, which is absent for
    // exactly the same reason, and the window is for what the radio is
    // doing -- a switched-off radio is doing nothing and costs no ink
    // saying so.
    debug_.clear(debugLoraSlot_);
    return;
  }

  // **No clock outranks the cadence, because it overrides it.** An armed
  // beacon on a node that cannot transmit is the state that reads as a broken
  // radio, and printing `bcn70s` there would be the panel claiming something
  // the node is refusing to do (src/lora/LoraPresence.h).
  char beacon[16];
  if (!st.hasWallClock) {
    snprintf(beacon, sizeof(beacon), "noclock");
  } else if (st.beaconSec == 0) {
    snprintf(beacon, sizeof(beacon), "rx");
  } else {
    snprintf(beacon, sizeof(beacon), "bcn%us", static_cast<unsigned>(st.beaconSec));
  }

  LoraPeer last{};
  const bool haveLast = loraPresenceSnapshot(&last, 1) == 1;
  if (!haveLast) {
    debug_.set(debugLoraSlot_, "lora on %s peers=0 bad=%u", beacon, static_cast<unsigned>(st.advertsRejected));
    return;
  }

  // Wrap-safe, same as everywhere else that subtracts two millis() stamps.
  const uint32_t ageS = (st.nowUptimeMs - last.heardUptimeMs) / 1000;
  debug_.set(debugLoraSlot_, "lora on %s peers=%u last %d/%d %us bad=%u", beacon, static_cast<unsigned>(st.peerCount),
             static_cast<int>(last.rssiDbm), static_cast<int>(last.snrDb), static_cast<unsigned>(ageS),
             static_cast<unsigned>(st.advertsRejected));
}
#endif  // ENABLE_LORA_MESH

// This is what makes reserve()/set() worth having. A feature writing its slot
// once a second from its own loop -- a GNSS fix count, a transfer byte
// counter -- reaches the panel through here without triggering a frame and
// without knowing anything about waveform cost.
void MapActivity::updateDebugOverlay() {
  // The frame being composed reads the same values and draws them itself, so a
  // partial repaint here buys nothing and would race its framebuffer.
  if (frameInFlight()) return;
  // Same gate as the header row's: nothing to keep honest before a full frame
  // has put the window on the panel in the first place.
  if (!SETTINGS.mapDebugInfo || !headerRowDrawn_) return;

  const uint32_t now = millis();
  if (nextDebugPollMs_ != 0 && now < nextDebugPollMs_) return;
  nextDebugPollMs_ = now + kDebugPollMs;

  if (!debug_.dirty()) return;
  if (now < nextDebugRepaintMs_) return;

  layoutDebugOverlay();
  int x = 0, y = 0, w = 0, h = 0;
  if (!debug_.repaint(renderer, x, y, w, h)) return;
  nextDebugRepaintMs_ = now + kDebugRepaintMs;

  // windowRefreshAffordable() first, same as the busy badge and the follow
  // frame's union window: displayBufferWindow() allocates a buffer per call
  // and a refused allocation aborts the device rather than failing.
  if (!windowRefreshAffordable(w, h) || !queueWindow(x, y, w, h, PowerTelemetry::WindowSite::Overlay)) {
    LOG_ERR(kLogTag, "debug window rejected: %d,%d %dx%d", x, y, w, h);
  }
}

MapActivity::MapActivity(GfxRenderer& renderer, MappedInputManager& mappedInput, const char* routePath,
                         bool resumedFromSleep, bool adoptRunningGnss, bool forcePhonePosition)
    : Activity("Map", renderer, mappedInput),
      // The live panel, for the wallet-asset gate on the ingest path
      // (MapTransferReceiver.h, "A wallet asset is sealed on the way in").
      transfer_(kTileRoot, &renderer),
      resumedFromSleep_(resumedFromSleep),
      adoptRunningGnss_(adoptRunningGnss),
      forcePhonePosition_(forcePhonePosition) {
  if (routePath != nullptr && routePath[0] != '\0') {
    // Truncation would open the wrong file or none, so a path that does not fit
    // is refused outright rather than shortened.
    const size_t len = std::strlen(routePath);
    if (len < sizeof(routePath_)) {
      std::memcpy(routePath_, routePath, len + 1);
    } else {
      LOG_ERR(kLogTag, "route path too long, ignored: %s", routePath);
    }
  }

  // ## The debug window's rows, reserved once, here
  //
  // In the constructor and not in onEnter(), because onEnter() runs again on
  // every return to the map and reserving twice would burn the table
  // (MapDebugOverlay::kMaxSlots) for no new rows.
  //
  // **The order of these calls is the order on the panel.** That is the whole
  // reason they sit together in one block instead of next to the code that
  // writes each of them: reading this list is how anyone finds out what the
  // window can show and in what order, without grepping for set() calls.
  //
  // A feature that wants a line of its own adds a reserve() here and a set()
  // in its own loop. It does not pick a y, does not know the font, and cannot
  // collide with a neighbour -- which is what the old `line1Y`/`line2Y`
  // ladder could not promise once more than one path was writing into it.
  debugFixSlot_ = debug_.reserve("fix");
  debugGnssSlot_ = debug_.reserve("gnss");
  debugRenderSlot_ = debug_.reserve("render");
  debugRouteNameSlot_ = debug_.reserve("route");
  debugRouteFitSlot_ = debug_.reserve("routefit");
  debugRouteRefusedSlot_ = debug_.reserve("routeerr");
  debugTransferSlot_ = debug_.reserve("transfer");
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // Last, and only on a board whose radio exists. **This row is the
  // instrument the range walk is made of** (`lora-mesh.md`, the hardware
  // pass, step 6): the walk happens with the map open, because the map is
  // what holds the radio up, so the only place a walker can read RSSI is
  // here. The LoRa nodes screen has the same numbers and the radio does not
  // stay up on the way between the two.
  //
  // That fills the table: kMaxSlots is 8 and this is the eighth. The next
  // feature that wants a row raises the limit rather than sharing one.
  debugLoraSlot_ = debug_.reserve("lora");
#endif
}

// The fix off the card, as this session's opening picture.
//
// **The marker must claim nothing about it.** It is a position from a previous
// session -- possibly days old, which is why pinFixAgeWarning() already says
// "fix from last session" -- and a heading from whenever that was. Both entry
// branches used to leave `trust_` at Unstated, and Unstated draws a whole ring
// and a sharp arrow: the marker said "you are here, facing that way" about data
// that supports neither half.
//
// Reported off the panel 2026-09-10, on a receiver that had never had a fix:
// `gnss on q0 u0 v1 t1 s23` in the debug window, a solid ring and an arrow on
// the glass. The satellite wait screen is what made it visible -- it hands
// riders into the map with no fix on purpose -- but the defect is as old as the
// persisted-fix path.
//
// Loose and Unknown, not Unstated: Unstated means "this source does not speak
// accuracy", and the card does speak. It says the position is from another
// session, which is exactly the claim the broken ring exists to make.
void MapActivity::seedFromPersistedFix() {
  hasReceivedAny_ = true;
  showingPersistedFix_ = true;
  lastLatE7_ = SETTINGS.mapLastLatE7;
  lastLonE7_ = SETTINGS.mapLastLonE7;
  lastHeading_ = SETTINGS.mapLastHeading;
  updateManualHeadingCapture(lastHeading_);
  trust_.pos = MapFixTrust::Pos::Loose;
  trust_.dir = MapFixTrust::Dir::Unknown;
  // The latch too, or the first real fix's hysteresis measures against a state
  // the panel never showed.
  trustState_.pos = MapFixTrust::Pos::Loose;
}

void MapActivity::onEnter() {
  // Whoever runs onEnter() runs loop() (ActivityManager::loop()), and that is the
  // only task allowed to ask for a frame -- see requestFrame().
  loopTaskHandle_ = xTaskGetCurrentTaskHandle();
  Activity::onEnter();
  LOG_DBG(kLogTag, "onEnter start");

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // **An open map is the ride, pocket included**, so this is one of the two
  // screens the LoRa node is allowed to run under. Everywhere else it neither
  // transmits nor listens -- maintainer's rule, 2026-10-21. Costs nothing when
  // the rider has not enabled the radio: the call checks that itself
  // (src/lora/LoraPresence.h).
  loraPresenceHoldRadio(true);
#endif

  // NimBLEDevice::init() hangs at a low clock, and this screen can be entered
  // from an idle Home screen that is already throttled (verified 2026-08-04,
  // docs/power-management.md). HalPowerManager's BLE_SAFE_FREQ floor only
  // applies once the controller is enabled -- which is what the next line
  // does -- so the window before it needs closing here.
  powerManager.setPowerSaving(false);

  // One position source per map session, and the other radio does not run.
  // See bleInUse_'s comment (MapActivity.h) for what this costs and why the
  // trade was taken.
#ifdef FREEINK_CAP_GNSS
  // forcePhonePosition_ is the rider's own answer to that question, taken on the
  // acquisition screen while the receiver was still searching: the sky is not
  // opening, use the phone. It only ever moves the choice towards BLE -- the
  // setting still decides every entry that did not come through that screen.
  bleInUse_ = SETTINGS.mapGnssPosition == 0 || forcePhonePosition_;
#else
  bleInUse_ = true;
#endif

  if (bleInUse_) {
    bleStartFailed_ = !freeink::BlePositionServer::getInstance().begin();
    if (bleStartFailed_) {
      LOG_ERR(kLogTag, "BlePositionServer.begin() failed");
    }
    LOG_DBG(kLogTag, "BlePositionServer.begin() returned");
    // After begin(), so the characteristics exist before anything can be
    // written to them. Only on success, same as the loop's restart below: an
    // attached receiver with no stack under it reads "attached" while nothing
    // can reach it, which is the state T-2111 was about. bleStartFailed_ keeps
    // the loop from retrying, and onExit()'s detach() is a no-op on a closed
    // gate.
    if (!bleStartFailed_) transfer_.attach();
  } else {
    // Not a failure -- nobody asked for it. bleStartFailed_ drives the waiting
    // banner's error line, and there is no error to report.
    bleStartFailed_ = false;
    LOG_INF(kLogTag, "ble: not started, position comes from the receiver");
  }

#ifdef FREEINK_CAP_GNSS
  // The receiver comes up with the map and goes down with it, when the rider
  // asked for it. Deliberately not at boot: the rail it sits on also powers the
  // LoRa radio (main.cpp's gnssPowerEnable()), so it is not something to leave
  // on behind a screen that is not using a position.
  //
  // The price is that leaving the map and coming back drops the rail and pays
  // acquisition again -- tens of seconds from cold, not the sub-second figure
  // Gnss::timeToFirstFixMs() reports for a receiver that was already tracking.
  // Whether that is the right trade is the duty-cycle question in step 5 of
  // docs/gnss-to-map-plan.md, and it needs step 2b's numbers before anyone
  // decides it. Until then: no silent power drain is the safer default of the
  // two.
  gnssStartedHere_ = false;
  haveGnssFixMs_ = false;
  if (!bleInUse_) {
    if (gnss.running()) {
      // Already up, and who owns it decides whether onExit() may drop the rail.
      // adoptRunningGnss_ means the acquisition screen started it and handed it
      // over, so this session finishes the job. Without that flag the owner is
      // a host `CMD:GNSS ON` session and onExit() must leave it exactly as it
      // found it.
      gnssStartedHere_ = adoptRunningGnss_;
      LOG_INF(kLogTag, "gnss: already running, %s", adoptRunningGnss_ ? "adopted from the acquire screen" : "not ours");
    } else if (gnssStart()) {
      gnssStartedHere_ = true;
      LOG_INF(kLogTag, "gnss: started, rx ring %lu bytes", static_cast<unsigned long>(gnss.rxBufferSize()));
    } else {
      // Same class of failure as bleStartFailed_ above, and the same
      // consequence: the waiting banner stays up with no explanation of why.
      // Logged rather than drawn, because this build is a bring-up build.
      LOG_ERR(kLogTag, "gnss: start failed, power rail or expander unavailable");
    }
  }
#endif
  hasReceivedAny_ = false;
  lastDrawnSeq_ = 0;
  redrawDueMs_ = 0;
  saveDueMs_ = 0;
  showingPersistedFix_ = false;
  viewportDrawn_ = false;
  headerRowDrawn_ = false;
  markerPatchValid_ = false;
  partialMoves_ = 0;
  screenMode_ = MapScreenMode::Follow;
  endPlaceView();
  pendingEntryCleanRefresh_ = true;
  observeHoldZoomed_ = false;

  // Autosync starts from nothing every time this screen opens. The rate cap in
  // particular is per session on purpose: a rider who left the map and came
  // back is asking for the picture again, and making them wait out a cap armed
  // before they left would look like the feature is off.
  autoSyncWantCount_ = 0;
  autoSyncPending_ = 0;
  autoSyncArrived_ = false;
  autoSyncNextAskMs_ = 0;
  autoSyncDeadlineMs_ = 0;
  // A stale range from whatever was on screen before must not feed
  // recheckHatchedTiles() a mask that no longer matches this session's tile
  // source.
  lastTileRange_ = MapTileRangeSnapshot();
  lastClearedTileSeq_ = 0;
  arrivalRedrawDueMs_ = 0;
  lastTransferProgress_ = 0;
  transferIconShown_ = false;
  drawnLinkConnected_ = false;
  drawnBleBars_ = -1;
  lastKnownBleBars_ = 0;
  nextHeaderPollMs_ = 0;
  nextBarsRepaintMs_ = 0;

  // Ladder state comes back off the card exactly as it was left, per mode.
  mode_ = static_cast<MapRideMode>(SETTINGS.mapMode < kMapRideModeCount ? SETTINGS.mapMode : 0);
  for (uint8_t mode = 0; mode < kMapRideModeCount; ++mode) {
    zoomStep_[mode] = SETTINGS.mapZoomStep[mode] < MapViewport::kZoomStepCount ? SETTINGS.mapZoomStep[mode]
                                                                               : kDefaultZoomStepForMode[mode];
    markerStep_[mode] = SETTINGS.mapMarkerStep[mode] < MapViewport::kMarkerStepCount ? SETTINGS.mapMarkerStep[mode]
                                                                                     : kDefaultMarkerStepForMode[mode];
  }

  publishLadders();

  // Published for the wake-side routing, which has no other way to learn it:
  // routePath_ dies with this activity and the route picker is a separate screen.
  // Not saved here -- enterDeepSleep() writes the whole state file on the way out,
  // and this value is only ever read when lastSleepActivity says the sleep came
  // from the map.
  APP_STATE.lastSleepRoutePath = routePath_;
  // The `missing` command's list, read straight out of the store rather than
  // copied in -- MISSING_TILES was loaded from the card in setup() and keeps
  // growing while this screen is open, so a copy would go stale mid-session.
  consoleState_.setMissingTilesSource(&g_missingTilesConsoleSource);
  // `skip` has to reach this screen per tile, not as a tally: two skips
  // between two loop() ticks would settle one ask and leave the other tile
  // unmarked, and an unmarked refusal is asked for again on the next frame.
  // Cleared in onExit() -- the console outlives nothing here, but a dangling
  // observer is not a thing to leave lying around either.
  consoleState_.setSkipObserver(this);
  // The freshness half of the same conversation: `tiles` flags a stale tile off
  // this list, and `stale`/`checked` land on this activity.
  consoleState_.setStaleTiles(&staleTiles_);
  consoleState_.setStaleObserver(this);
  // What `have` lists and `checked` settles. Wired once, not per reset: the
  // store outlives both this activity and the sync screen, which is the whole
  // reason the accumulation survives leaving the map (HeldTilesStore).
  consoleState_.setHeldTilesStore(&g_heldTiles);
  // Where `fake` lands. Only this screen offers it -- it is the one with the
  // projection and MISSING_TILES.
  consoleState_.setFakeSink(this);
  // What `info` answers `screen=map` from. The two screens run the same BLE
  // server and the same console grammar, so without this the phone cannot tell
  // them apart -- and it has to, because a long batch pushed over this screen
  // dies: the post-arrival redraw fires on a settle timer with no check on
  // whether bytes are moving (kArrivalRedrawSettleMs), so any file that takes
  // longer than the settle has the previous arrival's timer expire mid-flight
  // (../../../docs/ble-map-transfer-protocol.md, "The hard half").
  //
  // No push observer is installed here on purpose: `push` then answers
  // `INFO push=unavailable`, which is the honest answer for a screen that
  // cannot show a batch.
  consoleState_.setScreenName("map");
  // The pins come back off the card before anything can ask for them. A failed
  // replay leaves the set empty *and* refuses every save, rather than appending
  // onto a history it never read (MapPins::pinSet).
  pins_.begin();
  consoleState_.setPinsSource(&lockedPins_);
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  // The roster, then everyone's last known position off the black box. A member
  // who was heard on the previous ride is on the panel before anybody transmits
  // again, which is the state a rider opens the map in after a reboot.
  group_.begin();
#if defined(ENABLE_GROUP_CMD) && ENABLE_GROUP_CMD
  // Through the lock, for the same reason the pins are: drawGroup() walks this
  // store on the render task, and a `group pos` arriving over a radio or a cable
  // rewrites it from the activity task.
  consoleState_.setGroupSource(&lockedGroup_);
#endif
#endif
  // `points`/`gone`/point-shard `skip` -- wired only when the rider has
  // turned the point layer on. Same revision as TileSyncActivity's, and the
  // same reason: `gone` is an unauthenticated delete, and this repo's
  // security rule defaults a new write command to devel-only unless it is
  // read-only (CLAUDE.md, "Security"). With nothing wired, `points`/`gone`
  // simply answer `unavailable`.
  if (SETTINGS.mapPointsEnabled != 0) {
    consoleState_.setPointShardsSource(this);
    consoleState_.setGoneObserver(this);
    consoleState_.setPointSkipObserver(this);
  }
  // Constant for the build, so once here rather than per reset. `info` reports
  // it; the tile sync screen quotes the same number in NEED_TILES.
  consoleState_.setTileFormatVersion(MapTileReader::kFormatVersion);
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // `INFO panel=`: the phone builds wallet assets for this panel at import
  // (T-185). Read off the live renderer, the same geometry every asset is
  // checked against (wallet::livePanel). No wallet in the build, no line.
  {
    static_assert(MapConsoleState::kPanelFieldBytes >= wallet::kPanelFieldBufBytes, "panel field would be cut");
    char panel[wallet::kPanelFieldBufBytes];
    if (wallet::formatPanelField(wallet::livePanel(renderer), panel, sizeof(panel))) consoleState_.setPanelField(panel);
  }
#endif
  consoleState_.setLinkMtuProvider(
      +[]() -> uint16_t { return freeink::BlePositionServer::getInstance().negotiatedMtu(); });
  consoleState_.setLinkIntervalProvider(
      +[]() -> uint16_t { return freeink::BlePositionServer::getInstance().connIntervalMs(); });
  // `stats`: the power meter. Same numbers the SD card's power.csv carries
  // (src/PowerLog.cpp), answered live over whichever channel asked -- which on
  // a ride is BLE, because a device measuring its own draw cannot have USB
  // plugged in (VBUS charges the cell, and the reading stops meaning anything).
  consoleState_.setPowerStatsProvider(&fillMapPowerStats);
  // So `info` answers with real numbers before the first fix arrives rather
  // than reporting a 0 m/px viewport that has simply never been drawn.
  consoleState_.setZoomInfo(zoomStep(), MapViewport::kZoomLadder[zoomStep()].z,
                            MapViewport::kZoomLadder[zoomStep()].mpp);

  // The whole streaming path's RAM cost, paid once here rather than per tile
  // or per way. Logged as a before/after pair so the resident half of the
  // O(1) claim is a measured number and not an assertion about sizeof.
  const uint32_t heapBeforeAlloc = ESP.getFreeHeap();
  file_ = makeUniqueNoThrow<HalFileSource>();
  if (!file_) {
    LOG_ERR(kLogTag, "OOM: HalFileSource");
  } else {
    source_ = makeUniqueNoThrow<MapTileSource>(*file_, proj_);
    if (!source_) LOG_ERR(kLogTag, "OOM: MapTileSource (%u bytes)", static_cast<unsigned>(sizeof(MapTileSource)));
  }
  // The marker's background patch, in the same one-allocation-per-session
  // bracket as the tile source: a marker move must not allocate (CLAUDE.md's
  // heap-fragmentation rule), and this is far too big for a stack local. On OOM
  // follow is simply off and every fix redraws in full -- correct picture, slow
  // picture, no crash.
  // The place-name pass's working set, in the same bracket and for the same
  // reason: ~3.2 KB is far past the 256-byte stack rule, and a per-frame
  // allocation of it would fragment the heap on every viewport reset
  // (MapLabels.h). Allocated only when the compiled style actually draws labels,
  // so a style with max_labels 0 costs nothing. On OOM the map keeps its place
  // dots and loses the names -- a correct picture, one layer poorer, no crash.
  if (mapStyleAnyDrawsPlaceLabels()) {
    labels_ = makeUniqueNoThrow<MapLabelScratch>();
    if (!labels_) LOG_ERR(kLogTag, "OOM: label scratch (%u bytes)", static_cast<unsigned>(sizeof(MapLabelScratch)));
  }
  markerPatch_ = makeUniqueNoThrow<uint8_t[]>(kMarkerPatchBytes);
  markerPatchCapacity_ = markerPatch_ ? kMarkerPatchBytes : 0;
  if (!markerPatch_) LOG_ERR(kLogTag, "OOM: marker patch (%u bytes)", static_cast<unsigned>(kMarkerPatchBytes));
  const uint32_t heapAfterAlloc = ESP.getFreeHeap();
  LOG_DBG(kLogTag, "heap: %lu before source alloc, %lu after, delta %ld (sizeof MapTileSource = %u)",
          static_cast<unsigned long>(heapBeforeAlloc), static_cast<unsigned long>(heapAfterAlloc),
          static_cast<long>(heapBeforeAlloc) - static_cast<long>(heapAfterAlloc),
          static_cast<unsigned>(sizeof(MapTileSource)));

  // The POI marks' own source and file handle. Allocated whether or not a layer
  // is switched on: it is 1.3 KB, it is allocated once, and `Nearby -> Show on
  // map` must not have to allocate on a button press. With no layer on, the
  // render skips it entirely (nearbyCategoryMask_ == 0), so it costs no card
  // read either.
  //
  // Not allocated at all when the rider switched the whole layer off
  // (SETTINGS.mapPointsEnabled): then nothing can open a shard, the `Nearby`
  // row is dimmed, and the 1.3 KB goes back to the heap the map screen is
  // always short of.
  if (mapStyleAnyDrawsPointMarks() && pointsEnabled()) {
    pointFile_ = makeUniqueNoThrow<HalFileSource>();
    if (!pointFile_) {
      LOG_ERR(kLogTag, "OOM: HalFileSource for the point layer");
    } else {
      points_ = makeUniqueNoThrow<MapPointSource>(*pointFile_, proj_);
      if (!points_) {
        LOG_ERR(kLogTag, "OOM: MapPointSource (%u bytes)", static_cast<unsigned>(sizeof(MapPointSource)));
        pointFile_.reset();
      }
    }
  }

  // The route the rider picked, if any. Its own file handle next to the tile
  // source's: both stream during a render (MapRouteSource.h). About 1.2 KB, and
  // only when a route was actually chosen -- a skipped picker allocates neither.
  overviewShown_ = false;
  if (routePath_[0] != '\0') {
    routeFile_ = makeUniqueNoThrow<HalFileSource>();
    if (!routeFile_) {
      LOG_ERR(kLogTag, "OOM: HalFileSource for the route");
    } else {
      route_ = makeUniqueNoThrow<MapRouteSource>(*routeFile_, proj_);
      if (!route_) {
        LOG_ERR(kLogTag, "OOM: MapRouteSource (%u bytes)", static_cast<unsigned>(sizeof(MapRouteSource)));
      } else if (!route_->load(routePath_)) {
        // Header or point crc failed. Nothing is drawn rather than part of a
        // route: half a route ends somewhere it does not, which is the same class
        // of lie as drawing a missing tile white.
        LOG_ERR(kLogTag, "route refused: %s", routePath_);
        route_.reset();
        routeFile_.reset();
      } else {
        LOG_INF(kLogTag, "route \"%s\" loaded: %lu points, %lu bytes", route_->name(),
                static_cast<unsigned long>(route_->pointCount()), static_cast<unsigned long>(route_->bytesRead()));
      }
    }
  }

  // A route that loaded gets the overview as its first frame, whether or not
  // there is a fix: the rider just chose it and the whole point is seeing where
  // it goes. Without a route this is unchanged -- last known fix, or the waiting
  // banner.
  if (route_) {
    // Remembered so a later button press can re-render around it, exactly as the
    // no-route path does.
    if (SETTINGS.mapHasLastFix) seedFromPersistedFix();
    renderRouteOverview();
    LOG_DBG(kLogTag, "onEnter done");
    return;
  }

  // Show where the rider was last seen instead of a blank screen, if the
  // card has one -- a real fix still latches in over the next loop() and
  // clears the banner (see the BLE/console branches in loop()).
  LOG_DBG(kLogTag, "onEnter: mapHasLastFix=%d", (int)SETTINGS.mapHasLastFix);
  if (SETTINGS.mapHasLastFix) {
    seedFromPersistedFix();
    LOG_DBG(kLogTag, "onEnter: rendering persisted fix %d,%d", (int)lastLatE7_, (int)lastLonE7_);
    // Before the read, not after: this is the only viewport reset with no
    // feedback of any kind in front of it (a zoom or menu redraw gets the busy
    // badge through showBusy()). See renderLoadingTiles().
    //
    // Except on a wake into the map, where that premise is false and the frame is
    // expensive. False, because e-ink is still holding the sleep screen -- the map
    // with its moon -- for the whole boot, which says "where you were, waking up"
    // better than a logo does. Expensive, because the driver promotes the first
    // paint after a wake (_needsInitialFull, Ssd1677Driver.cpp), so this frame's
    // FAST request becomes a whole-panel HALF: measured 1,683 ms on 2026-08-19
    // against 500 ms for the same frame on an ordinary map entry, spent on a
    // picture that lives ~2.2 s before renderViewport() replaces it.
    if (!resumedFromSleep_) {
      // Painted here and now, not requested: two requests in one breath coalesce
      // to the last one (requestFrame()), and this frame's whole job is to be on
      // the panel *before* the expensive one starts. Cheap and card-free, so the
      // main task can afford it, and onEnter() runs with no lock held
      // (ActivityManager::loop(), "onEnter may acquire its own lock").
      RenderLock lock;
      composeLoadingTiles();
    }
    renderViewport(lastLatE7_, lastLonE7_, lastHeading_, lastDrawnSeq_);
  } else {
    renderWaiting();
  }
  LOG_DBG(kLogTag, "onEnter done");
}

void MapActivity::onExit() {
  Activity::onExit();

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // Radio down, rail released, chip parked with NRESET low so the SD card gets
  // its MISO line back. Leaving the map is leaving the ride.
  loraPresenceHoldRadio(false);
#endif

  // Before anything is torn down: on the way into a quick-resume sleep the frame
  // on the panel right now is the frame that sits there for the whole sleep, so
  // the live marker gets swapped for one that does not claim a heading. Gated on
  // the same bool the clean-frame request at the end of this function reads --
  // enterDeepSleep() writes it before goToSleep() runs (main.cpp).
  if (!APP_STATE.showBootScreen) {
    // A paint queued in the last loop() before sleep has not reached the panel:
    // ActivityManager handles the exit before the tail notification that would
    // wake the render task. Pushed here, under the exit's own RenderLock, so the
    // sleep marker does not land beside a marker the glass never lost (T-266
    // step 2 review).
    pushQueuedPanel();
    drawSleepMarker();
  }

  // A step landed on in the last few seconds before leaving must survive.
  // This is the one save that is not debounced, because there is no next
  // loop() to debounce into -- and it is still guarded by the value check,
  // so leaving the map without touching a button writes nothing.
  saveLaddersIfChanged();

  // An autosync still being answered has to be called off. The device cannot
  // stop the phone from its end -- the transfer protocol's abort opcode (0x03)
  // is a frame the *central* writes -- so the cancel is a word on the command
  // channel, the same one TileSyncActivity::leave() sends.
  if (autoSyncPending_ > 0 && freeink::BlePositionServer::getInstance().isCommandSubscribed()) {
    // Same skip TileSyncActivity::leave() makes: a peer that already let a
    // confirm time out will not hear FETCH_CANCEL either, so the 3 s wait for
    // it here is pure UI freeze on the way out with nothing delivered
    // (docs/ble-review-2026-08.md, "Console flush can freeze the activity
    // task").
    if (freeink::BlePositionServer::getInstance().lastConfirmTimedOut()) {
      LOG_ERR(kLogTag, "autosync: FETCH_CANCEL skipped: last confirm already timed out");
    } else if (!freeink::BlePositionServer::getInstance().sendCommandReply("FETCH_CANCEL")) {
      LOG_ERR(kLogTag, "autosync: FETCH_CANCEL not delivered");
    }
  }
  autoSyncPending_ = 0;
  consoleState_.setSkipObserver(nullptr);
  consoleState_.setStaleObserver(nullptr);
  consoleState_.setStaleTiles(nullptr);
  consoleState_.setFakeSink(nullptr);
  // The pins source is a member of this activity, which main.cpp deletes right
  // after this returns -- the console must not be left pointing into it.
  consoleState_.setPinsSource(nullptr);
#if defined(ENABLE_GROUP_CMD) && ENABLE_GROUP_CMD
  consoleState_.setGroupSource(nullptr);
#endif
  consoleState_.setPointShardsSource(nullptr);
  consoleState_.setGoneObserver(nullptr);
  consoleState_.setPointSkipObserver(nullptr);
  MISSING_TILES.flushIfDirty();

  // Before end(): the hooks point at a member of this activity, and this
  // activity is about to be deleted (main.cpp's exitActivity). A transfer
  // still in flight loses its .part file here rather than surviving into a
  // screen that has no BLE link.
  // Both are unconditional even when bleInUse_ is false and begin() never ran:
  // end() returns immediately on !begun_ (BlePositionServer.cpp:429) and
  // detach() clears hooks that were never set. A branch here would be a second
  // place to keep in step with onEnter()'s, for no gain.
  transfer_.detach();
  freeink::BlePositionServer::getInstance().end();

#ifdef FREEINK_CAP_GNSS
  // Only what this session owns -- what it started, or what the acquisition
  // screen handed it (adoptRunningGnss_, onEnter()). A CMD:GNSS ON session from
  // the host runs on past the map, which is what a bring-up expects.
  // Whatever is buffered belongs to the ride that just ended (GnssLog.h).
#ifdef FREEINK_CAP_GNSS
  GnssLog::flush();
#endif
  if (gnssStartedHere_) {
    gnss.end();
    gnssStartedHere_ = false;
    LOG_INF(kLogTag, "gnss: stopped");
  }
#endif

  // Release order is the reverse of onEnter(): the source holds a reference
  // to the file source, so it goes first. HalFileSource's destructor closes
  // the member HalFile -- DESTRUCTOR_CLOSES_FILE only covers locals.
  source_.reset();
  file_.reset();
  // Same order for the route: the source holds a reference to its file source.
  route_.reset();
  routeFile_.reset();
  markerPatch_.reset();
  labels_.reset();
  markerPatchCapacity_ = 0;
  markerPatchValid_ = false;

  // The map leaves a dense frame on the glass, and every screen it can exit
  // into paints FAST (HomeActivity.cpp, TileSyncActivity.cpp,
  // RouteSelectActivity.cpp) -- a differential mode cannot clear this frame, so
  // its ghost would sit under the menu. This used to be `clearScreen()` plus a
  // whole-panel HALF here: a 1,684 ms refresh painting white that the next
  // screen overwrote 500 ms later, for two refreshes and a visible flash
  // between them. Handing the clean forward instead costs one refresh total and
  // the arriving screen is what the rider sees appear.
  //
  // Not requested when a quick-resume sleep is what we are exiting into:
  // SleepActivity keeps the frame on purpose there and only adds a moon to it.
  // enterDeepSleep() has already written that decision to
  // APP_STATE.showBootScreen before goToSleep() runs this (main.cpp), so this is
  // the same bool, read one activity later.
  if (APP_STATE.showBootScreen) {
    renderer.requestCleanNextFrame();
  }
}

void MapActivity::loopWhileCovered() {
  auto& ble = freeink::BlePositionServer::getInstance();
  // Both are owed by any screen a transfer can reach (BlePositionServer.h): a
  // parked status line holds back every later one, and a disconnect whose
  // restart failed is retried from here or not at all.
  if (bleInUse_) ble.serviceAdvertising(transfer_.status().active);
  ble.flushTransferStatus();
  // Status keeps the last tile only, so each arrival has to be taken as it lands
  // or it stays on the missing list although the card has it.
  drainTransferredTiles();
}

void MapActivity::loop() {
  Activity::loop();

  // The wake-into-map guard is spent here rather than at the end of onEnter():
  // reaching a loop() tick proves onEnter() returned, which a hang inside the
  // first render would not. Value-checked so this is one SD write per wake and
  // nothing at all on an ordinary map entry (CLAUDE.md, write throttling).
  if (APP_STATE.mapActivityLoadCount != 0) {
    APP_STATE.mapActivityLoadCount = 0;
    APP_STATE.saveToFile();
    LOG_DBG(kLogTag, "wake-into-map guard cleared");
  }

  // The pin confirmation goes away on its own timer, or on the first button --
  // whichever comes first. Before the popup below gets the input: a rider who
  // presses CONFIRM to open the menu should get the map back under it, not a
  // stale "Camp saved" sitting behind a fresh dialog.
  // A row callback cannot open the next popup itself (see PinPopup), so this is
  // where the one it asked for actually opens -- before the popup below gets this
  // frame's input, so the new popup is the one that sees the next press.
  // A press means the rider is looking at the screen, so Observe's clock shows the
  // exact minute for a while (clockIsCoarse()). Read, not consumed -- the checks
  // below and the input handling further down all still see this frame's press.
  if (mappedInput.wasAnyPressed()) clockFineUntilMs_ = millis() + kClockFineAfterInputMs;

  // Not while anything is in flight: the pin and nearby paths paint the menu
  // backdrop into the framebuffer, and doing that under a running push breaks
  // paint/push alternation (queueWindow()) -- on an X4 Pro the push would then
  // record the backdrop as already on the glass. Held, not dropped: the pending
  // value stays set and the next idle tick opens the popup.
  if (!frameInFlight()) {
    if (pendingPinPopup_ != PinPopup::None) servicePendingPinPopup();
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
    if (pendingGroupPopup_ != GroupPopup::None) servicePendingGroupPopup();
#endif
    if (pendingNearbyPopup_ != NearbyPopup::None) servicePendingNearbyPopup();
    if (pendingPlaceSearch_) {
      openPlaceSearch();
      return;
    }
  }

  if (pinNoticeUntilMs_ != 0 &&
      (static_cast<int32_t>(millis() - pinNoticeUntilMs_) >= 0 || mappedInput.wasAnyPressed())) {
    clearPinNotice();
  }

  // Menu owns input while open, same idiom as every other OptionPopup
  // consumer (TextSettingsActivity.cpp:179) -- the callback draws the popup
  // through paintPopup() rather than asking for a frame, because a frame is the
  // map and the map must not land on top of an open menu (see optionPopup_'s
  // comment in MapActivity.h).
  //
  // OptionPopup closes on Back's *press* edge (OptionPopup.h), but the exit
  // check below fires on Back's *release* edge -- two different frames for
  // the same physical press. Left alone, the press closes the menu and the
  // release that follows it a frame or two later then also leaves the map.
  // Latch that one release so it is swallowed once, not treated as a second,
  // independent Back.
  //
  // Select has the identical problem on CONFIRM: it fires on the *press*
  // edge too, and handleButtons() opens the menu on CONFIRM's *release* edge.
  // gpio.update() only runs once per outer loop() (main.cpp), so a Select
  // whose row spends the better part of two seconds rendering never saw the
  // release until this activity's next loop() call -- by which point the
  // popup is already closed, so handleButtons() runs and reopens it. No
  // extra redraw needed here the way Back's case gets one: every Select
  // branch (openMapMenu()) already renders the map itself.
  // Before the popup block below, which returns early for as long as a menu is
  // open: a menu asked for during a compose is painted here, on the first tick
  // after the frame lands. Measured on an X4 Pro 2026-09-17, before this call
  // existed: CONFIRM during a redraw left the menu invisible until an unrelated
  // press happened to repaint it.
  servicePendingPaints();

  const bool popupWasActive = optionPopup_.isActive();
  if (optionPopup_.handleInput(mappedInput, [this] { paintPopup(); })) {
    if (popupWasActive && mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      suppressBackRelease_ = true;
    }
    if (popupWasActive && mappedInput.wasPressed(MappedInputManager::Button::Confirm)) {
      suppressConfirmRelease_ = true;
    }
    const bool justClosed = popupWasActive && !optionPopup_.isActive();
    // A row callback that queued the next popup (PinPopup, NearbyPopup) closed
    // this one as a *step* inside one dialog, not as a dismissal: loop() opens
    // the next one a few lines from here, over the same rect. Putting the map
    // back in between is wrong twice over -- the map appears for one frame,
    // which reads as the dialog flickering on the way in, and
    // restoreMenuBackdrop() drops the backdrop it just spent, so the popup that
    // followed had none and *its* close paid a full re-render off the card.
    //
    // Measured on the T5 S3 Pro 2026-09-07: menu -> Pins -> Back rendered the
    // viewport from scratch, 2,331 ms with the busy badge up, while the log
    // showed the backdrop had been taken normally at menu open (19,100 bytes,
    // 119 kB free). Nothing was failing; the backdrop had simply been used up
    // one popup too early.
    //
    // A chained handler that draws a real frame instead of a popup
    // (showPinOnMap(), savePin()) drops the backdrop itself, so keeping it here
    // cannot strand a stale one.
    const bool chaining = pendingPinPopup_ != PinPopup::None || pendingNearbyPopup_ != NearbyPopup::None ||
                          pendingPlaceSearch_
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
                          || pendingGroupPopup_ != GroupPopup::None
#endif
        ;
    if (justClosed && chaining) {
      // Deliberately nothing: the popup's pixels stay on the panel until the
      // next one draws over them.
    } else if (justClosed && mapMenuModeChanged_) {
      // The Mode row cycled mode_ while the menu stayed open (openMapMenu()'s
      // modeIdx is exempt from OptionPopup's auto-close) -- however the menu
      // just closed, Back or a tap outside, menuBackdrop_ is the frame from
      // before that change. Restoring it would put the old mode's map back,
      // so a real redraw settles it instead.
      mapMenuModeChanged_ = false;
      dropMenuBackdrop();
      redrawDueMs_ = 0;
      showBusy();
      renderCurrent();
    } else if (justClosed && mappedInput.wasPressed(MappedInputManager::Button::Back)) {
      // handleInput() already set active=false and fired the redraw callback
      // above, but that callback is optionPopup_.processRender(), which is a
      // no-op once inactive -- nothing repaints the map underneath, and the
      // panel just keeps showing the popup's last pixels.
      //
      // A dismiss changed nothing, so the frame the menu covered is still the
      // right one: put the saved pixels back and refresh that window only
      // (captureMenuBackdrop()). Milliseconds, no card read. Only when there
      // is no backdrop does this cost a full redraw.
      if (!restoreMenuBackdrop()) {
        redrawDueMs_ = 0;
        showBusy();  // the popup's pixels are still up; say the redraw started
        renderCurrent();
      }
    } else if (justClosed) {
      // Dismissed by a tap outside the dialog (touch panels): no row callback ran
      // and no button edge lands in the branch above.
      //
      // A held backdrop used to be the only sign the map was sitting under the
      // popup's pixels -- true while a missing backdrop meant OOM. Since T-2024 a
      // capture is also refused whenever the menu opened during a compose, which
      // is an ordinary thing to do, and then this branch had nothing to restore
      // and asked for nothing: the popup's pixels stayed on the glass until some
      // later full frame, which a marker move does not provide.
      if (!restoreMenuBackdrop()) {
        redrawDueMs_ = 0;
        showBusy();
        renderCurrent();
      }
    }
    return;
  }

  // The touch mode decides what chrome is on screen -- the hint boxes, or the
  // padlock that stands in for them when the panel is locked -- and it changes
  // from under this screen: the home key's tap toggles the lock in main.cpp's
  // loop(), which cannot reach in here. Every other screen picks that up from
  // the activityManager.requestUpdate() the toggle fires. That request does now
  // reach this screen's render(), but it names no frame -- and a whole frame is
  // the wrong answer anyway, because only two strips of chrome changed. So the
  // mode is polled here and swapChrome() repaints those strips. Measured on
  // hardware 2026-09-05, before the render task moved: the lock took effect and
  // the boxes stayed on the panel.
  //
  // Below the popup's early return on purpose. A menu open over the map owns
  // the panel, and repainting the map under it would strand the popup's pixels;
  // the check fires on the first frame after it closes instead.
  // The EFFECTIVE mode, not SETTINGS.touchMode: the lock is its own flag now and
  // it overrides the stored preference (TouchPolicy::mode()). Polling the stored
  // field would have missed every lock and unlock.
  const uint8_t effectiveTouchMode = static_cast<uint8_t>(TouchPolicy::mode());
  // Not while anything is in flight, and retried next tick rather than refused.
  // A queued push means the panel is still showing the last paint, and painting
  // the chrome now would break paint/push alternation (queueWindow()). A
  // compose used to make swapChrome() refuse and the caller order a second full
  // frame; waiting it out instead lets the swap work from the snapshots that
  // frame takes, and a lock toggle right after a marker move no longer costs a
  // whole redraw. drawnTouchMode_ is left alone so the mismatch is still there.
  if (drawnTouchMode_ != effectiveTouchMode && !frameInFlight()) {
    const bool firstFrame = drawnTouchMode_ == 0xFF;
    // TouchPolicy::hintsVisible() on a panel board, for the old and the new mode.
    constexpr uint8_t kButtons = CrossPointSettings::TOUCH_BUTTONS_ONLY;
    const bool sideChanged = (drawnTouchMode_ == kButtons) != (effectiveTouchMode == kButtons);
    drawnTouchMode_ = effectiveTouchMode;
    if (!firstFrame) {
      // Two strips of chrome changed, not the map. swapChrome() puts the
      // snapshotted map back and refreshes only those strips; the full render is
      // the fallback for when there is no snapshot to work from (no full frame
      // yet, or the heap refused one).
      if (!swapChrome(sideChanged)) {
        redrawDueMs_ = 0;
        showBusy();  // the old chrome is still up; say the redraw started
        // The screen that is up, not renderCurrent(): that request clears
        // overviewShown_ (requestFrame()), so a lock toggle on the route overview
        // -- which keeps no chrome snapshots (dropChromeSnapshots()) and always
        // lands here -- replaced the overview with the street map (review
        // 2026-12-05).
        if (overviewShown_) {
          renderRouteOverview();
        } else {
          renderCurrent();
        }
      }
      return;
    }
  }

  // Not while a frame is in flight, and the reason is subtler than "it races the
  // compose": the branch below writes trust_, the altitude and lastDrawnSeq_
  // *before* applyFix() gets to decide anything, and the compose reads all three.
  // Held at applyFix() alone, a fix would leave its marker style and its "last
  // known" flag applied to the frame drawing the previous position.
  //
  // Skipping costs nothing: getLatest() does not consume (BlePositionServer.cpp),
  // so the packet is still there on the next idle tick, and the seq dedup below
  // is what decides whether it is new.
  // One idle tick in two after a marker push goes to everything else
  // (fixYieldPending_ has why).
  fixTurnYielded_ = fixYieldPending_ && !frameInFlight();
  if (fixTurnYielded_) fixYieldPending_ = false;

  freeink::PositionUpdate update;
  if (!fixTurnYielded_ && !frameInFlight() && freeink::BlePositionServer::getInstance().getLatest(update)) {
    // showingPersistedFix_ is in the condition because onEnter() seeds
    // lastDrawnSeq_ = 0 and hasReceivedAny_ = true for the card's last fix. A
    // phone whose rolling counter happens to sit at 0 would then have its first
    // real packet read as "already drawn" and the panel would keep showing the
    // persisted position until the counter moved -- and nothing moves it while
    // the rider is parked (SendPolicy.kt).
    if (!hasReceivedAny_ || showingPersistedFix_ || update.seq != lastDrawnSeq_) {
      hasReceivedAny_ = true;
      showingPersistedFix_ = false;
      lastDrawnSeq_ = update.seq;
      // heading is 0-15 straight off the wire now: the 19-byte packet
      // carries a MapHeading value, so the *2 fudge the old 8-step packet
      // needed is gone (BlePositionServer.h).
      //
      // speed and utc are carried and stored, and nothing reads them yet --
      // auto zoom and the on-screen fix time are later phases. Altitude now
      // feeds Hike mode's header line (drawHikeElevationLine()). Logged so
      // the still-unused fields can be seen arriving before anything depends
      // on them.
      char altStr[8];
      if (update.hasAltitude) {
        snprintf(altStr, sizeof(altStr), "%d", static_cast<int>(update.altitudeM));
        lastAltitudeM_ = update.altitudeM;
        hasAltitudeReading_ = true;
      } else {
        snprintf(altStr, sizeof(altStr), "unset");
      }
      LOG_DBG(kLogTag, "ble fix: seq %u, heading %u, speed %u km/h, utc %lu, accuracy %u m, alt %s",
              static_cast<unsigned>(update.seq), static_cast<unsigned>(update.heading),
              static_cast<unsigned>(update.speedKmh), static_cast<unsigned long>(update.utc),
              static_cast<unsigned>(update.accuracyM), altStr);
      // Resolved before the fix is applied, so the redraw that applyFix()
      // may trigger already draws this fix's own claim rather than the
      // previous one's.
      trust_.pos = MapFixTrust::posTrustFor(update.accuracyM, trustState_);
      trust_.dir = MapFixTrust::dirTrustFromWireCode(
          static_cast<uint8_t>((update.flags & MapFixTrust::kDirTrustFlagMask) >> MapFixTrust::kDirTrustFlagShift));
      applyFix(update.lat, update.lon, update.heading, update.seq);
      // Debounced into the same save this fires for zoom/marker/mode --
      // CLAUDE.md rule 8 rules out a per-fix SD write just as much as a
      // per-press one.
      armSave();
    }
  }

#ifdef FREEINK_CAP_GNSS
  // The third position source, after the BLE packet above and the console
  // below. Deliberately after the BLE read rather than before it: with both
  // sources live the later one wins the iteration, and choosing between them
  // properly is step 5 of docs/gnss-to-map-plan.md, which needs the receiver's
  // power numbers and a device-side heading first. This order is the smallest
  // thing that is not that decision -- and the case step 3 is built for has no
  // phone connected at all.
  // Same gate, same reason as the BLE branch above: this one also writes the
  // marker's trust and the altitude before applyFix() decides. The receiver
  // keeps its own buffer and produces another sample a second later, so a
  // skipped tick costs nothing the panel could show anyway.
  if (!fixTurnYielded_ && !frameInFlight()) pollGnssFix();

  // The receiver's own numbers, written every loop. set() is a vsnprintf into
  // the slot's buffer -- no drawing, no panel, no allocation -- and
  // updateDebugOverlay() only repaints when the text actually changed, so
  // writing the same string a hundred times a second costs nothing.
  //
  // **`run` comes first because every number after it is ambiguous without
  // it**: the accessors answer 0 both for a stopped receiver and for a running
  // one hearing nothing, and those are opposite findings. `used`, `inview` and
  // `tracked` are three different counts and the gaps between them are the
  // diagnosis -- inview off the almanac, tracked from a non-zero C/N0, used in
  // the solution.
  //
  // Worth its slot: on 2026-09-05 this row read `q0 u0 v10 t10 s30` for a long
  // stretch at the start of a walk. Ten satellites tracked at 30 dB-Hz and no
  // fix is not a weak-signal story, it is the receiver failing to decode the
  // ephemeris off the air -- which needs about 31 dB-Hz. Nothing else on the
  // panel could have said that.
  if (bleInUse_) {
    debug_.clear(debugGnssSlot_);
  } else {
    const GnssFix& debugFix = gnss.fix();
    debug_.set(debugGnssSlot_, "gnss %s q%u u%u v%u t%u s%u", gnss.running() ? "on" : "off",
               static_cast<unsigned>(debugFix.quality), static_cast<unsigned>(debugFix.satsUsed),
               static_cast<unsigned>(gnss.satsInView()), static_cast<unsigned>(gnss.satsWithSignal()),
               static_cast<unsigned>(gnss.bestSnr()));
  }
#endif

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  updateLoraDebugRow();
#endif

  // The command console, over both channels. Same parser, same state, same
  // replies -- only the transport differs (MapCommandConsole.h). poll()
  // returns true only for a command that changed something, so every true
  // here is a real redraw request.
  //
  // **Always polled, never gated.** An earlier version of this skipped the polls
  // while a frame was in flight, to keep console writes away from the compose.
  // It lost commands: main.cpp drains a serial head byte that nothing has
  // consumed for five seconds ("unconsumed for 5 s -- draining it"), so pausing
  // the only consumer for the length of a frame fed the pending lines to that
  // drain one byte at a time. Measured on a T5 S3 Pro 2026-09-18: 12 `redraw`
  // commands at 8 s spacing, 4 replies. On `develop`, 12 of 12.
  //
  // So the bytes are always read, and what needs protecting is protected where
  // it lives: pin writes go through lockedPins_ (MapActivity.h), and the state
  // this screen changes in response is deferred below when a frame is in flight.
  const bool serialWants = serial_.poll();
  const bool bleWants = ble_.poll();
  if (serialWants || bleWants) {
    if (frameInFlight()) {
      pendingLadderSync_ = true;
    } else {
      syncLaddersFromConsole();
    }
    // Console commands redraw immediately rather than through the button
    // coalescer: they arrive one at a time from a script that is waiting for
    // the reply, so there is nothing to coalesce and a delay would only make
    // `mapcmd.py pos ...` feel broken.
    redrawDueMs_ = 0;
    if (consoleState_.hasPosition()) {
      const bool moved = consoleState_.latE7() != lastLatE7_ || consoleState_.lonE7() != lastLonE7_;
      hasReceivedAny_ = true;
      showingPersistedFix_ = false;
      // Same field the BLE fix above stores, so `mapcmd.py pos ... alt <m>`
      // exercises Hike mode's header line the same way a real fix does.
      // Unconditional on `moved`: an altitude-only console update must still
      // register, since altitude has no follow decision of its own to gate it.
      if (consoleState_.hasAltitude()) {
        lastAltitudeM_ = consoleState_.altitudeM();
        hasAltitudeReading_ = true;
      }
      // Same two claims a BLE fix carries, through the same arithmetic, so a
      // `pos ... acc 40 dirq 2` on the bench produces the exact marker a bad
      // fix over BLE would -- including the hysteresis latch, which is the part
      // a hand-drawn mock could not show.
      if (consoleState_.hasAccuracy()) {
        trust_.pos = MapFixTrust::posTrustFor(consoleState_.accuracyM(), trustState_);
      }
      if (consoleState_.hasDirQuality()) {
        trust_.dir = MapFixTrust::dirTrustFromWireCode(consoleState_.dirQuality());
      }
      if (moved) {
        // A `pos` goes through the same follow decision as a BLE fix: a metre
        // away must cost what a real fix a metre away costs, or the console
        // stops being a way to exercise this path. A `pos` that is skipped as
        // too small says so in the log and leaves the panel alone -- that is
        // the behaviour under test, not a dropped command.
        applyFix(consoleState_.latE7(), consoleState_.lonE7(), consoleState_.heading(),
                 static_cast<uint8_t>(consoleState_.seq()));
      } else {
        // `zoom`/`marker`/`mode`/`heading`/`redraw` with the position unchanged.
        // Every one of them is an explicit instruction to change the picture, so
        // none of them goes through the follow decision -- a `heading` command
        // that only nudged the marker's arrow would look like a dead console.
        lastHeading_ = consoleState_.heading();
        renderCurrent();
      }
      armSave();
    } else {
      // `zoom`/`marker`/`mode` before any fix: the step is taken and stored,
      // there is simply nothing to draw it around yet.
      renderCurrent();
    }
  }

  handleButtons();

  // Autosync, in the order the state moves: land what arrived, settle what the
  // phone refused (that happens in ble_.poll() above, through onTileSkipped),
  // give up on what neither, then ask for whatever the last frame hatched, and
  // finally put the transfer icon on or off to match.
  //
  // All of it is a handful of integer compares per tick when the feature is
  // off or idle -- the same cost class as the redraw and save deadlines below.
  //
  // All of it, plus recording what the last frame hatched, is main-task-only
  // work on state the compose also touches (MISSING_TILES, lastTileRange_), so
  // it stands aside while a frame is in flight rather than reading a list the
  // render task is still filling.
  if (!frameInFlight()) {
    recordHatchedTiles();
    drainTransferredTiles();
    expireAutoSync();
    // Before the ask, which would otherwise go out under the old rung's rules.
    noticePlaceTiles();
    maybeAutoSyncTiles();
    // Same reason as the four above, and it was outside this block until a
    // review asked the right question: refreshNoDataState() reads
    // lastTileRange_, which the render task writes field by field with no lock
    // (composeViewport()'s snapshot). A read torn across that write yields a
    // rectangle that is neither frame's -- wider than the screen, able to cover
    // a refused tile that is not on it -- and the frame after that one matches
    // the range, so the guard in drawNoDataNotice() waves the stale number
    // through. The window is only open while a frame is in flight, so standing
    // aside closes it completely.
    servicePlaceFetch();
    refreshNoDataState();
  }
  maybeCheckTileFreshness();
  maybeSyncPointsLive();
  // Also the link state and the signal bars, which have nothing to do with
  // autosync -- this is simply the one place that repaints that row.
  updateHeaderStatus();
  // Hike mode's elevation/lat-lon line, kept current the same way: a no-op in
  // Ride/Tourist (mode_ gate inside).
  updateHikeElevationLine();
  // And the debug window, same shape again: a no-op with mapDebugInfo off,
  // which is its default.
  updateDebugOverlay();

  // Advertising state and connection parameter requests, once per tick. A
  // restart that failed inside the NimBLE disconnect callback cannot be
  // retried there -- that callback runs on the host task, and the event that
  // clears the usual failure cause is queued on the same task
  // (BlePositionServer.h, "Advertising state"). This task is a different one,
  // so its retry can actually succeed. Costs one bool read when there is
  // nothing to do.
  //
  // transfer_.status().active is read fresh here (drainTransferredTiles()'s
  // own read above is not reused -- it ran before autosync could have started
  // a new transfer this same tick) and is this method's only view into
  // whether a file transfer is moving bytes: the BLE library carries bytes
  // only and does not know MapTransferReceiver exists (BlePositionServer.h,
  // TransferHooks), so the activity answers.
  //
  // Radio is only needed in Follow, or mid-transfer regardless of mode: a fix
  // received while observing does not redraw (applyFix() just records
  // observeReturnLatE7_ -- "Two coordinates, not one",
  // docs/map-observation-mode.md), and autosync is already Follow-only
  // (recheckHatchedTiles()). The exception is a place the name search went to: its
  // map is what the rider is waiting for (MapPlaceFetch.h). Otherwise Observe with
  // nothing moving has no use for
  // advertising or a live connection -- stop it exactly like onExit() would,
  // and bring it back the moment either condition changes. Never touches
  // bleStartFailed_ here except to set it on a fresh begin(): a genuinely
  // failed init must not be retried every tick, only on the transition that
  // asks for the radio again.
  //
  // Skipped whole when this session never started the radio (bleInUse_,
  // MapActivity.h). Without the guard, needBle is true in Follow and this
  // block would begin() the very radio onEnter() deliberately left down -- the
  // rider would get an advertising device the moment they entered Follow.
  if (bleInUse_) {
    const bool transferActive = transfer_.status().active;
    auto& ble = freeink::BlePositionServer::getInstance();
    // A radio that is down waits for the place's first frame: only that says
    // whether anything is missing, and a start costs some 59 kB of heap.
    const bool forPlace = placeFetch_.active() && (ble.isRunning() || placeFetch_.judged());
    const bool needBle = screenMode_ == MapScreenMode::Follow || transferActive || forPlace;
    if (needBle) {
      if (!ble.isRunning() && !bleStartFailed_) {
        // The same window onEnter() closes, and here it is not a rare case but
        // the normal one: Observe called ble.end() just above, which removes
        // HalPowerManager's BLE_SAFE_FREQ floor (HalPowerManager.cpp,
        // lowPowerFloorMhz()), so the 3 s idle throttle takes the CPU to 10 MHz
        // while the radio is off. Leaving Observe then asks for the radio back
        // at that clock, and NimBLEDevice::init() hangs there -- the panel
        // freezes, the log stops, and no button on the device can reset it
        // (../../../docs/device-notes.md).
        //
        // Measured 2026-08-22 from a serial capture: throttle to 10 MHz at
        // t+301821 ms, `begin: calling NimBLEDevice::init` at t+301893 ms, and
        // nothing ever again. The hang itself was already known and documented
        // 2026-08-04 (docs/power-management.md); this call site was added later
        // and did not carry the guard onEnter() has.
        powerManager.setPowerSaving(false);
        bleStartFailed_ = !ble.begin();
        // end() below cleared the transfer hooks, so a radio brought back
        // without this takes position fixes and drops every transfer frame
        // until the screen is left (T-2111). Only on success: a failed begin()
        // leaves no stack to deliver frames, and an attached receiver with no
        // stack is the same lie T-2111 was -- the gate saying "attached" while
        // nothing can reach it.
        if (!bleStartFailed_) transfer_.attach();
      } else if (ble.isRunning() && !transfer_.attached()) {
        // A radio this screen did not start, under a receiver that is not
        // attached: onEnter()'s begin() failed (no attach), and then CMD:BLE ON
        // (main.cpp, devel builds) brought the stack up. Without this every
        // frame is dropped until the screen is left. The branch above cannot
        // be the only attach: after CMD:BLE OFF the gate still reads attached
        // while end() cleared the hooks, so "not attached" alone would miss
        // that case, and the begin() above is what re-registers them.
        transfer_.attach();
      }
    } else if (ble.isRunning()) {
      // The same pair as onExit(), in the same order and for the same reason:
      // detach() waits out a frame already inside, then end() takes the stack
      // down. Without the detach, end() clears the hooks behind the receiver's
      // back and its gate goes on reading "attached" (T-2111). needBle is false
      // only with no transfer active, so this normally abandons nothing. A
      // begin frame that lands in this window is abandoned with ERR "radio
      // off", but that line is only attempted: end() on the next line wipes a
      // parked status line and can drop an accepted indication, so the phone
      // may see nothing but the disconnect. onExit()'s "screen closed" has the
      // same limit.
      transfer_.detach("radio off");
      ble.end();
    }
    ble.serviceAdvertising(transferActive);
  }

  // A transfer status line (`RDY`, `OK`, `ERR`) that found the connection's one
  // indication slot held by a command-channel reply. Same task-ownership reason
  // as serviceAdvertising above -- the host task cannot wait for the confirm
  // that frees the slot, because it is the task that delivers it
  // (BlePositionServer.h, sendTransferStatus). A separate call, not folded into
  // serviceAdvertising: that one owns advertising, this is the indication slot.
  // Costs one counter compare per tick when nothing is parked.
  // Not gated on bleInUse_: a devel CMD:BLE ON can bring the stack up under a
  // GNSS-positioned map and the receiver attaches to it (loop, above). Since a
  // status line now waits behind a parked one, a screen that never flushes
  // would strand every reply. The call returns at once with no stack.
  freeink::BlePositionServer::getInstance().flushTransferStatus();

  // Presses taken while the panel was busy, now that it is not (T-2024).
  serviceDeferredInput();

  const uint32_t now = millis();
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  serviceGroupAges(now);
#endif
  if (redrawDueMs_ != 0 && now >= redrawDueMs_) {
    redrawDueMs_ = 0;
    renderCurrent();
  }
  // Reuses `now` above -- this is one more integer compare per loop() tick,
  // same cost class as the redraw/save checks either side of it, not a new
  // per-tick expense.
  if (missingTilesSaveDueMs_ != 0 && now >= missingTilesSaveDueMs_) {
    missingTilesSaveDueMs_ = 0;
    MISSING_TILES.flushIfDirty();
  }
  // A tile landed and the panel is still hatching where it goes. Deliberately
  // its own deadline rather than armRedraw()'s: this settles on the last
  // arrival, and a button press must not be made to wait behind it.
  //
  // Bytes may still be landing for the *next* tile of the same fetch when
  // this settle expires -- at the measured ~9.0 kB/s, any tile over ~45 KB
  // outlasts kArrivalRedrawSettleMs (5 s), so the timer armed by the previous
  // arrival routinely expires mid-transfer. Deferring here is not just about
  // wasting a waveform: forcing a redraw mid-transfer has been reproduced on
  // hardware to kill the transfer outright (see the constant block above),
  // so this re-arms the settle for as long as transfer_.status().active
  // stays true, with **no bound of its own** -- nothing in this branch ever
  // forces a redraw if `active` never goes false. expireAutoSync() releases
  // it independently once an outstanding ask proves the transfer has gone
  // silent; an unsolicited push with no ask behind it is still uncovered.
  // See docs/missing-tiles.md, "The settle can expire mid-transfer".
  if (arrivalRedrawDueMs_ != 0 && now >= arrivalRedrawDueMs_) {
    if (transfer_.status().active) {
      arrivalRedrawDueMs_ = now + kArrivalRedrawSettleMs;
    } else {
      arrivalRedrawDueMs_ = 0;
      LOG_INF(kLogTag, "tiles arrived, redrawing");
      showBusy();
      renderCurrent();
    }
  }
  // Checked after the redraw, never before it: the redraw is what the rider
  // is waiting for, and this is an SD write.
  if (saveDueMs_ != 0 && millis() >= saveDueMs_) {
    saveDueMs_ = 0;
    saveLaddersIfChanged();
  }

  if (mappedInput.wasReleased(MappedInputManager::Button::Back)) {
    if (suppressBackRelease_) {
      suppressBackRelease_ = false;
    } else {
      onGoHome(HomeMenuItem::MAP);
    }
  }
}

void MapActivity::handleButtons() {
  // Logical buttons, never HalGPIO::BTN_* -- the front four are remappable
  // in settings and the mapping is orientation-aware (firmware CLAUDE.md).
  //
  // Follow: the ladder steps below. Observe: the same four buttons pan
  // instead (panBy()) -- see MapScreenMode's comment for why this is a
  // separate switch rather than folded into the ladder-step calls.
  switch (screenMode_) {
    case MapScreenMode::Follow:
      // Up is toward the closest rung: step 0 is 1 m/px, step 4 is 20
      // (MapViewport.h:61-68). Zooming in is going up the ladder.
      //
      // Worth keeping in mind when a rung looks broken: step 0 shows 480x800
      // **metres**, so over sparse countryside an empty panel there is the
      // honest answer, not a missing tile. Mistaken for a render bug once,
      // 2026-08-07.
      if (mappedInput.wasPressed(MappedInputManager::Button::Up)) stepZoom(-1);
      if (mappedInput.wasPressed(MappedInputManager::Button::Down)) stepZoom(+1);

      // Right increases look-ahead, which moves the marker *down* the screen
      // -- docs/architecture-plan.md. Read the pair as a look-ahead slider,
      // not as a marker position, or the direction reads backwards.
      if (mappedInput.wasPressed(MappedInputManager::Button::Left)) stepMarker(-1);
      if (mappedInput.wasPressed(MappedInputManager::Button::Right)) stepMarker(+1);
      break;
    case MapScreenMode::Observe:
      // Pan fires on **release**, not on press, because the same two side
      // buttons carry a second meaning here: held past kObserveZoomHoldMs,
      // Up/Down step the zoom ladder instead of panning. A press cannot be
      // read as a pan until it is over, or every zoom would pan first.
      //
      // Left/Right have no hold meaning and could still fire on press, but
      // they do not: half a direction pad answering on press and the other
      // half on release is a difference the hand feels and no comment can
      // explain away.
      //
      // One zoom step per hold, not a repeat. Keeping the button down does
      // nothing more -- the step arms a redraw that blocks loop() for the
      // better part of two seconds anyway (armRedraw()), so a repeat rate
      // would be a fiction, and the ladder is seven rungs wide
      // (MapViewport::kZoomStepCount, 1..45 m/px).
      if (!observeHoldZoomed_ && mappedInput.getHeldTime() >= kObserveZoomHoldMs) {
        if (mappedInput.isPressed(MappedInputManager::Button::Up)) {
          observeHoldZoomed_ = true;
          LOG_DBG(kLogTag, "observe: hold zoom in");
          stepZoom(-1);
        } else if (mappedInput.isPressed(MappedInputManager::Button::Down)) {
          observeHoldZoomed_ = true;
          LOG_DBG(kLogTag, "observe: hold zoom out");
          stepZoom(+1);
        }
      }
      // The release that ends a hold-zoom belongs to the zoom, not to a pan --
      // same idiom as suppressConfirmRelease_ below. Only Up/Down can have
      // zoomed, so only their release is swallowed; a Left/Right tap while
      // Up is still down is an ordinary pan and stays one.
      if (observeHoldZoomed_) {
        if (mappedInput.wasReleased(MappedInputManager::Button::Up) ||
            mappedInput.wasReleased(MappedInputManager::Button::Down)) {
          observeHoldZoomed_ = false;
          break;
        }
        // Nothing left to release: the latch has outlived its press (a
        // release event that never arrived, an activity re-entry mid-hold).
        // Clearing it here costs nothing and stops it eating the next pan.
        if (!mappedInput.isPressed(MappedInputManager::Button::Up) &&
            !mappedInput.isPressed(MappedInputManager::Button::Down) && !mappedInput.wasAnyReleased()) {
          observeHoldZoomed_ = false;
        }
      }
      if (mappedInput.wasReleased(MappedInputManager::Button::Up)) panBy(PanDirection::Up);
      if (mappedInput.wasReleased(MappedInputManager::Button::Down)) panBy(PanDirection::Down);
      if (mappedInput.wasReleased(MappedInputManager::Button::Left)) panBy(PanDirection::Left);
      if (mappedInput.wasReleased(MappedInputManager::Button::Right)) panBy(PanDirection::Right);
      break;
  }

  // Opens the map menu: Refresh, Mode (ride/hike/cycle) and Observation
  // mode/Follow mode -- none of that changes with screenMode_, CONFIRM always
  // opens the same menu.
  //
  // suppressConfirmRelease_ swallows the one release that belongs to the
  // press a Select already consumed (loop()) -- without it, every Select
  // reopens the menu it just acted from. Same idiom as suppressBackRelease_
  // just below it in loop().
  if (mappedInput.wasReleased(MappedInputManager::Button::Confirm)) {
    if (suppressConfirmRelease_) {
      suppressConfirmRelease_ = false;
    } else {
      openMapMenu();
    }
  }

  // The same menu, by finger. A board can ship without a CONFIRM button at all
  // -- the LilyGo T5 S3 Pro assigns none of the six logical buttons, only
  // power on BOOT (`docs/lilygo-t5s3-bringup.md`) -- and CONFIRM is the only
  // way to the zoom ladder, because Zoom in and Zoom out live in this menu
  // (`docs/map-menu.md`). Without this a rider on such a board can enter the
  // map, see it and leave it (Back is a left-edge swipe, Home a bottom-edge
  // one, both synthesized below this activity) and change nothing about the
  // view.
  //
  // wasMenuGesture() is a downward swipe from the top edge and already existed
  // for the reader (`MappedInputManager.cpp:283`, `ReaderUtils.h:110`); this is
  // its second consumer, not a new input model. It cannot collide with the two
  // gestures that already work here: Back starts inside the left 25% and runs
  // horizontally, Home starts in the bottom 14% and runs up.
  //
  // Guarded on hasTouch() so a button-only device cannot reach it at all.
  if (mappedInput.hasTouch() && mappedInput.wasMenuGesture()) {
    LOG_DBG(kLogTag, "menu gesture: opening map menu");
    openMapMenu();
  }
}

void MapActivity::drawMapButtonHints() {
  // Follow: Up/Down zoom, Left/Right step the marker ladder -- words, since
  // "zoom in/out" and "look further ahead/back" have no obvious single glyph.
  // Observe: the four buttons are a pure direction pad, and a direction pad
  // reads faster as arrows than as the words "Left"/"Right" -- same
  // symbol-over-word call as drawZoomSideHints()'s "+"/"--"; plain literals,
  // not tr(), for the same reason (an arrow is not language-dependent).
  // CONFIRM says "Options", not "Select": it opens a menu, it does not pick
  // anything. "Select" belongs inside the popup, where a row really is picked.
  // Exhaustive switch, no default, so a third mode cannot land here silently
  // unlabeled (control-flow-clarity).
  switch (screenMode_) {
    case MapScreenMode::Follow: {
      const auto labels = mappedInput.mapLabels(tr(STR_EXIT), tr(STR_MAP_OPTIONS), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
      drawZoomSideHints();
      break;
    }
    case MapScreenMode::Observe: {
      const auto labels = mappedInput.mapLabels(tr(STR_EXIT), tr(STR_MAP_OPTIONS), "←", "→");
      // btn3/btn4 only (Exit/Options stay at the theme's normal size): the
      // arrow glyphs need drawPanSideHints()'s UI_10_FONT_ID (10pt) to match
      // the side hints, but Exit/Options are ordinary words that should look
      // like every other screen's -- found on hardware 2026-08-08, first as
      // "all four boxes grew" (a shared fontId argument), then as "why is
      // the whole row bigger, only the arrows should be."
      GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4, 0, UI_10_FONT_ID,
                          UI_10_FONT_ID);
      drawPanSideHints();
      break;
    }
  }
}

bool MapActivity::captureRegion(RegionSnapshot& snap, const Rect rect) {
  snap.bits.reset();
  snap.size = 0;
  snap.rect = Rect{0, 0, 0, 0};
  if (rect.width <= 0 || rect.height <= 0) return false;
  const size_t size = renderer.getRegionByteSize(rect.x, rect.y, rect.width, rect.height);
  if (size == 0) return false;
  // Same reserve the menu backdrop keeps, and for the same reason: a convenience
  // must not be able to starve the work. Doing without it costs a full render on
  // the next chrome change, which beats an allocation failure elsewhere.
  const uint32_t freeHeap = ESP.getFreeHeap();
  if (size + kMenuBackdropHeapReserve > freeHeap) {
    LOG_DBG(kLogTag, "region snapshot skipped: %u bytes, free heap %u", static_cast<unsigned>(size),
            static_cast<unsigned>(freeHeap));
    return false;
  }
  auto buffer = makeUniqueNoThrow<uint8_t[]>(size);
  if (!buffer) {
    LOG_ERR(kLogTag, "region snapshot unavailable: %u bytes, free heap %u", static_cast<unsigned>(size),
            static_cast<unsigned>(freeHeap));
    return false;
  }
  if (!renderer.copyRegionToBuffer(rect.x, rect.y, rect.width, rect.height, buffer.get(), size)) {
    LOG_ERR(kLogTag, "region snapshot read rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return false;
  }
  snap.bits = std::move(buffer);
  snap.size = size;
  snap.rect = rect;
  return true;
}

bool MapActivity::restoreRegion(const RegionSnapshot& snap) const {
  if (!snap.bits) return false;
  const Rect rect = snap.rect;
  if (!renderer.copyBufferToRegion(rect.x, rect.y, rect.width, rect.height, snap.bits.get(), snap.size)) {
    LOG_ERR(kLogTag, "region snapshot write rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return false;
  }
  return true;
}

void MapActivity::dropChromeSnapshots() {
  // Only composeViewport() takes them, and they are pictures of that frame. A
  // waiting, loading or route-overview frame is a different picture, and a lock
  // toggle on it would paste strips of the last street map into it -- the front
  // band always could, and since 2026-12-05 the side columns too (review
  // 2026-12-05). Without snapshots swapChrome() refuses and the caller renders
  // a full frame, which is correct for these screens.
  chromeFront_.bits.reset();
  for (auto& side : chromeSide_) side.bits.reset();
  chromeSideCount_ = 0;
}

bool MapActivity::swapChrome(const bool sideChanged) {
  // A compose in flight draws the chrome for whatever mode is current when it
  // reaches that line, and if it started before the mode changed it draws the old
  // one. This shortcut cannot tell which, so it refuses and the caller renders a
  // full frame -- the same fallback as having no snapshot at all.
  if (frameInFlight()) return false;
  // Nothing was snapshotted (the screen never drew a full frame, or the heap said
  // no), so there is no map to put back and the caller has to re-render.
  if (!chromeFront_.bits) return false;
  // The side boxes only when they actually appear or disappear -- BUTTONS mode
  // locking or unlocking. In ANYWHERE or OFF they are hidden on both sides of
  // the toggle, and restoring their columns anyway would erase anything drawn
  // there after the capture (the marker) and widen the window from the front
  // band to most of the panel for nothing (review 2026-12-05).
  //
  // When they do change, every side snapshot is required. They are taken over
  // the boxes' footprints in every mode (composeViewport()), so a missing one
  // means the heap refused it -- and a swap without it would draw the boxes
  // into the framebuffer and refresh only the front band, which is the "+/-
  // gone from the glass but present in CMD:SCREENSHOT" bug this replaced.
  if (sideChanged) {
    if (chromeSideCount_ == 0) return false;
    for (uint8_t i = 0; i < chromeSideCount_; ++i) {
      if (!chromeSide_[i].bits) return false;
    }
  }
  const Rect front = chromeFront_.rect;

  if (!restoreRegion(chromeFront_)) return false;
  if (sideChanged) {
    for (uint8_t i = 0; i < chromeSideCount_; ++i) {
      if (!restoreRegion(chromeSide_[i])) return false;
    }
  }

  // Draws whatever the mode wants over the restored map: the boxes, or the
  // padlock, or nothing at all. The snapshots are deliberately kept -- their
  // bits are still a clean picture of the map under these rectangles, so the
  // next swap needs no new capture.
  drawMapButtonHints();

  // ONE window over both rects when the driver can afford it, not two.
  //
  // A windowed refresh costs the same panel time as a full one whatever its area
  // -- ~1,081 ms on this panel, measured over a 4h36m walk 2026-09-05
  // (docs/map-follow.md, "A windowed refresh blocks the loop"). So two windows
  // cost two refreshes, about 2.2 s, where one union costs 1.08 s. Area is free;
  // the count is not.
  //
  // This flips when this panel gets a real partial-window refresh (planned,
  // 2026-09-06): once a window costs in proportion to its area, two small
  // far-apart rects beat one union spanning mostly untouched panel.
  //
  // What is NOT free is the driver's buffer: displayBufferWindow() allocates one
  // per window, and an unbounded union of two far-apart boxes is the whole panel,
  // which aborted the device on a map screen (measured 2026-08-17,
  // Ssd1677Driver::displayWindow -> operator new -> bad_alloc). Hence the
  // affordability test, and hence the fallback below rather than a bigger try.
  Rect window = front;
  for (uint8_t i = 0; sideChanged && i < chromeSideCount_; ++i) {
    const Rect side = chromeSide_[i].rect;
    const int x0 = std::min(window.x, side.x);
    const int y0 = std::min(window.y, side.y);
    const int x1 = std::max(window.x + window.width, side.x + side.width);
    const int y1 = std::max(window.y + window.height, side.y + side.height);
    window = Rect{x0, y0, x1 - x0, y1 - y0};
  }
  if (!windowRefreshAffordable(window.width, window.height)) {
    // The union does not fit. Two windows are two refreshes, the same panel time
    // as the full render the caller falls back to -- and the full render is at
    // least correct about the layout, so let the caller do that instead.
    LOG_DBG(kLogTag, "chrome swap union %dx%d unaffordable -- full render instead", window.width, window.height);
    return false;
  }
  if (!queueWindow(window.x, window.y, window.width, window.height, PowerTelemetry::WindowSite::Chrome)) {
    LOG_ERR(kLogTag, "chrome swap window rejected: %d,%d %dx%d", window.x, window.y, window.width, window.height);
    return false;
  }
  return true;
}

bool MapActivity::captureMenuBackdrop() {
  // Reading the framebuffer while a compose writes it captures half a frame, and
  // the backdrop's whole job is to be a clean picture of the map. No backdrop is
  // an understood state: the menu's close path pays one full re-render.
  //
  // The old one goes with it. Kept across a refusal, it would be blitted back by
  // some later close -- a rectangle of a frame with a different anchor and a
  // different rung, stamped into the middle of the current map and held there by
  // e-ink until the next full frame.
  // A new menu owns the panel; a restore still pending from the last close
  // would paint the map under it, or over it.
  pendingBackdropRestore_ = false;
  // A compose, not any work in flight: a queued or running panel push only
  // READS the framebuffer, so copying out of it meanwhile is read against read,
  // and a queued window's pixels are already there -- the copy is exactly what
  // the glass is about to show. Gating on frameInFlight() here refused the
  // backdrop for every menu opened during a marker push once those pushes moved
  // to the render task (T-266 step 2), 0.6 s of every 2 on a moving map, and
  // each such close paid the full card re-render (branch review, 2026-12-14).
  if (composeInFlight()) {
    dropMenuBackdrop();
    return false;
  }
  dropMenuBackdrop();
  const Rect rect = optionPopup_.frameRect(renderer);
  const size_t size = renderer.getRegionByteSize(rect.x, rect.y, rect.width, rect.height);
  if (size == 0) return false;
  // A convenience must not be able to starve the work. Measured on the panel
  // 2026-08-12: the map screen sits at ~54 KB free at the widest rung, and BLE
  // tile transfers keep running while the menu is up. If taking the backdrop
  // would leave less than the reserve, do without it -- the close is then slow,
  // which is strictly better than an allocation failure somewhere else.
  const uint32_t freeHeap = ESP.getFreeHeap();
  if (size + kMenuBackdropHeapReserve > freeHeap) {
    LOG_DBG(kLogTag, "menu backdrop skipped: %u bytes, free heap %u", static_cast<unsigned>(size),
            static_cast<unsigned>(freeHeap));
    return false;
  }
  auto buffer = makeUniqueNoThrow<uint8_t[]>(size);
  if (!buffer) {
    // Not fatal: every close path still has renderCurrent() behind it.
    LOG_ERR(kLogTag, "menu backdrop unavailable: %u bytes, free heap %u", static_cast<unsigned>(size),
            static_cast<unsigned>(freeHeap));
    return false;
  }
  LOG_DBG(kLogTag, "menu backdrop %u bytes (%dx%d), free heap %u", static_cast<unsigned>(size), rect.width, rect.height,
          static_cast<unsigned>(freeHeap));
  if (!renderer.copyRegionToBuffer(rect.x, rect.y, rect.width, rect.height, buffer.get(), size)) {
    LOG_ERR(kLogTag, "menu backdrop read rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return false;
  }
  menuBackdrop_ = std::move(buffer);
  menuBackdropSize_ = size;
  menuBackdropRect_ = rect;
  return true;
}

void MapActivity::dropMenuBackdrop() {
  menuBackdrop_.reset();
  menuBackdropSize_ = 0;
  menuBackdropRect_ = Rect{0, 0, 0, 0};
}

bool MapActivity::paintMenuBackdrop() {
  if (!menuBackdrop_) return false;
  const Rect rect = menuBackdropRect_;
  if (!renderer.copyBufferToRegion(rect.x, rect.y, rect.width, rect.height, menuBackdrop_.get(), menuBackdropSize_)) {
    LOG_ERR(kLogTag, "menu backdrop paint rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return false;
  }
  // No displayBufferWindow() here on purpose: every popup open ends in
  // OptionPopup::processRender(), which refreshes the whole panel anyway.
  return true;
}

bool MapActivity::restoreMenuBackdrop() {
  // Writing the map back underneath a compose would tear the frame it is drawing,
  // and the frame is about to replace these pixels anyway. Refuse, and the caller
  // falls back to a full render -- and drop the pixels, because a backdrop that
  // outlives its own frame is a stale rectangle waiting for a later close to
  // paste it onto a newer map.
  if (composeInFlight()) {
    dropMenuBackdrop();
    return false;
  }
  // Only a panel push in flight: the picture under the menu is still the right
  // one, but painting it now would break paint/push alternation
  // (queueWindow()). Put it back once the panel is idle; the popup's pixels
  // stay up until then, the same wait the synchronous push used to impose.
  if (frameInFlight() && menuBackdrop_) {
    pendingBackdropRestore_ = true;
    return true;
  }
  if (!menuBackdrop_) return false;
  const Rect rect = menuBackdropRect_;
  const bool written =
      renderer.copyBufferToRegion(rect.x, rect.y, rect.width, rect.height, menuBackdrop_.get(), menuBackdropSize_);
  dropMenuBackdrop();
  if (!written) {
    LOG_ERR(kLogTag, "menu backdrop write rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return false;
  }
  // The popup drew its own four hints over the map's, in the band at the bottom
  // of the panel. Repaint ours.
  drawMapButtonHints();
  // Two windows, not one band from the dialog's top edge to the bottom of the
  // panel. The band was the cheaper thing to write and the more expensive thing
  // to run: Ssd1677Driver allocates (w/8)*h bytes for a window, and a
  // full-width band from a centred dialog is (ScreenW/8) * (ScreenH + DialogH)/2
  // -- 45,696 bytes at 540x960, past what windowRefreshAffordable() allowed on a
  // map screen. Refused, every close fell back to a full re-render, which is
  // exactly the redraw the backdrop exists to avoid. (The T5 S3 Pro's driver
  // allocates nothing per window since 2026-12-14, so the gate no longer refuses
  // there; two small windows are still less panel work than one tall band.)
  //
  // The popup only ever dirties three places: its own frame, the hint band, and
  // the side-hint strip below. Refreshing those three costs a third of the band
  // and nothing in between them was touched.
  const Rect hints = GUI.buttonHintsRect(renderer);
  if (!windowRefreshAffordable(rect.width, rect.height) ||
      !queueWindow(rect.x, rect.y, rect.width, rect.height, PowerTelemetry::WindowSite::Chrome)) {
    LOG_ERR(kLogTag, "menu close window rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return false;
  }
  // Empty when the panel is locked and the band carries the padlock strip
  // instead -- drawMapButtonHints() drew that, and it lives in the same rect,
  // so an empty rect here means there is genuinely nothing to refresh.
  if (hints.width > 0 && hints.height > 0) {
    if (!queueWindow(hints.x, hints.y, hints.width, hints.height, PowerTelemetry::WindowSite::Chrome)) {
      LOG_ERR(kLogTag, "menu close hint window rejected: %d,%d %dx%d", hints.x, hints.y, hints.width, hints.height);
    }
  }
  // A popup with row actions drew the two side-hint boxes, and those sit outside
  // the dialog -- on the right edge, at the theme's own y. drawMapButtonHints()
  // above has already repainted this screen's own hints over them
  // (drawSideButtonHints() lays a white backing first); this refreshes just that
  // strip so the panel stops showing the popup's arrows.
  //
  // A second small window, never one big one. Refreshing the whole panel here
  // instead aborted the device: displayBufferWindow() allocates a buffer per
  // window inside the driver, and 480x800 does not fit a map screen's heap
  // (measured 2026-08-17 -- Ssd1677Driver::displayWindow -> operator new ->
  // bad_alloc -> terminate, with 38 KB free and a 34 KB largest block).
  if (popupDrewSideHints_) {
    popupDrewSideHints_ = false;
    const Rect side = GUI.sideButtonHintsRect(renderer);
    // No `y` test any more: the dialog window above covers only the dialog, so
    // the side strip needs its own refresh wherever it sits.
    if (side.width > 0 && side.height > 0) {
      if (!queueWindow(side.x, side.y, side.width, side.height, PowerTelemetry::WindowSite::Chrome)) {
        LOG_ERR(kLogTag, "side hint window rejected: %d,%d %dx%d", side.x, side.y, side.width, side.height);
      }
    }
  }
  // The panel now holds exactly the frame that was up before the menu, marker
  // included: the backdrop was taken after that frame was composited, so
  // follow state (markerPatchValid_, viewportDrawn_, busyShown_) still
  // describes what is on the glass and none of it is touched here.
  return true;
}

void MapActivity::openMapMenu() {
  // The search is waiting for the panel to go idle. A menu opened now would sit
  // under it and be painted over whatever it finds.
  if (pendingPlaceSearch_) return;
  // Labels and values are separate columns now, not one "Label: value" string:
  // the popup left-aligns the labels and boxes the value on the selected row,
  // the same "this is the changeable part" cue the Settings list gives
  // (OptionPopup::showWithValues(), BaseTheme::drawOptionPopup()). A row with
  // an empty value is a plain action.
  std::vector<std::string> options;
  std::vector<std::string> values;
  // 15: the ladder is Observe/Follow, two zoom rows, Whole route, Pins, Group,
  // Mode, three toggles, Find a place, Nearby, Refresh, LoRa and Debug info.
  // Group and LoRa are build-flag rows, and env:t5s3pro sets both, so a route
  // loaded in Observe there reaches all fifteen. A reserve that is one short reallocates
  // both vectors on the last push (CLAUDE.md, Resource Protocol 7); counting
  // only the rows every build has is how this was 13 until 2026-12-03.
  options.reserve(15);
  values.reserve(15);
  // Only once a fix has actually drawn a frame -- same "no row that cannot do
  // anything" rule as Whole route below. A rider with nothing on screen yet
  // has nothing to look around in.
  //
  // Observe without any fix is possible since the name search: it can take a map
  // that has never had a position to a place. The way out has to be here then.
  int observeIdx = -1;
  if (hasReceivedAny_ || screenMode_ == MapScreenMode::Observe) {
    observeIdx = static_cast<int>(options.size());
    options.push_back(
        I18N.get(screenMode_ == MapScreenMode::Observe ? StrId::STR_MAP_FOLLOW_MODE : StrId::STR_MAP_OBSERVE_MODE));
    values.emplace_back();
  }
  // Observe only. In Follow the two side buttons *are* the zoom ladder and a
  // menu row for them would be a second way to press a button the rider is
  // already holding; in Observe those buttons pan, and the ladder is only
  // reachable by holding them (kObserveZoomHoldMs) -- which nothing on the
  // panel says. These rows are where a rider finds out zoom still exists.
  //
  // Hidden at the ends of the ladder rather than shown doing nothing, same
  // rule as Whole route below and the same hard stops stepZoom() enforces.
  int zoomInIdx = -1;
  int zoomOutIdx = -1;
  if (screenMode_ == MapScreenMode::Observe) {
    if (zoomStep() > 0) {
      zoomInIdx = static_cast<int>(options.size());
      options.push_back(tr(STR_MAP_ZOOM_IN));
      values.emplace_back();
    }
    if (zoomStep() + 1 < MapViewport::kZoomStepCount) {
      zoomOutIdx = static_cast<int>(options.size());
      options.push_back(tr(STR_MAP_ZOOM_OUT));
      values.emplace_back();
    }
  }
  // Only with a route loaded. A row that cannot do anything is worse than no
  // row: it reads as a feature that is broken rather than one that needs a route
  // picked at the door.
  const bool hasRoute = route_ != nullptr;
  int wholeRouteIdx = -1;
  if (hasRoute) {
    wholeRouteIdx = static_cast<int>(options.size());
    options.push_back(tr(STR_MAP_WHOLE_ROUTE));
    values.emplace_back();
  }
  // Pins. High in the list on purpose: it is the row a rider reaches for while
  // moving ("park here", "camp here"), unlike the settings toggles below it. The
  // value column carries how many are saved, so the rider does not have to open
  // the list to find out (0 is still worth a row -- it is where a pin is made).
  const int pinsIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_PINS));
  {
    char count[8];
    snprintf(count, sizeof(count), "%u", static_cast<unsigned>(pins_.pinCount()));
    values.emplace_back(count);
  }
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  // Group, right under Pins: both are marks on the map the rider reaches for
  // while moving, and the value column says how many members are approved -- not
  // how many are on the panel, which changes with every position that arrives.
  const int groupIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_GROUP));
  {
    char count[8];
    snprintf(count, sizeof(count), "%u", static_cast<unsigned>(group_.groupCount()));
    values.emplace_back(count);
  }
#endif
  const int modeIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_MODE));
  values.push_back(I18N.get(kMapModeIds[static_cast<uint8_t>(mode_)]));
  // Quick toggles for settings the rider wants to flip mid-ride without
  // leaving the map -- zoom/rotation/heading mode. The Settings screen
  // entries for the same three fields (SettingsList.h) decide what the map
  // opens with, next time; this menu changes the same CrossPointSettings
  // fields live, so the two never disagree about the current value.
  const int rotationIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_ROTATION_MODE));
  values.push_back(I18N.get(SETTINGS.mapRotationMode == CrossPointSettings::MAP_ROTATION_NORTH_UP
                                ? StrId::STR_MAP_ROTATION_NORTH_UP
                                : StrId::STR_MAP_ROTATION_HEADING_UP));
  const int headingIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_HEADING_MODE));
  values.push_back(I18N.get(SETTINGS.mapHeadingMode == CrossPointSettings::MAP_HEADING_MANUAL
                                ? StrId::STR_MAP_HEADING_FROZEN
                                : StrId::STR_AUTO));
  const int zoomModeIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_ZOOM_MODE));
  values.push_back(
      I18N.get(SETTINGS.mapZoomMode == CrossPointSettings::MAP_ZOOM_AUTO ? StrId::STR_AUTO : StrId::STR_MANUAL));
  // Next to `Useful places`: one finds a place by name, the other by what it is.
  const int findIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_FIND_PLACE));
  values.emplace_back();
  // `Useful places` sits low, just above Refresh: it is a screen a rider opens
  // when they need water or a hut, which is rarely, and the rows above it are
  // the ones touched every ride. Muscle memory belongs to the frequent rows.
  // The value column carries how many categories are drawn on the map right
  // now, because that is the only part of this feature still switched on after
  // the popup closes.
  const int nearbyIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_NEARBY));
  if (!pointsEnabled()) {
    // The row stays, dimmed, and says what it is: switched off in Settings. It
    // is not removed, because a row that vanished reads as a firmware that lost
    // a feature (../../docs/point-layer-lifecycle.md, decision 2). Dimming and
    // the skip come from setDisabledRows() below.
    values.push_back(I18N.get(StrId::STR_STATE_OFF));
  } else if (nearbyCategoryMask_ != 0) {
    int shown = 0;
    for (uint8_t c = 0; c < kSafetyCategoryCount; ++c) {
      if ((nearbyCategoryMask_ & (1u << c)) != 0) ++shown;
    }
    char layers[8];
    snprintf(layers, sizeof(layers), "%d", shown);
    values.emplace_back(layers);
  } else {
    values.emplace_back();
  }
  const int reloadIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_REFRESH));
  values.emplace_back();
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // The radio, flipped from the ride rather than from a bench screen. It is
  // the same CrossPointSettings field the LoRa node list and the Settings
  // screen write, so the three can never disagree -- the pattern the rotation
  // and zoom rows above already follow.
  //
  // The value says what the radio is doing, not what the switch is set to:
  // with the map open the two are the same thing, because this screen is one
  // of the two that hold the radio up (src/lora/LoraPresence.h).
  const int loraIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_LORA));
  values.push_back(I18N.get(loraPresenceStatus().meshRunning ? StrId::STR_LORA_RADIO_ON : StrId::STR_LORA_RADIO_OFF));
#endif
  // Taken here, right before its own push, and never above a conditional row:
  // read before the LoRa block, it equalled loraIdx on every build with
  // ENABLE_LORA_MESH (env:t5s3pro), so the LoRa branch caught the pick and the
  // real "Debug info" row matched nothing -- the overlay could not be switched
  // off from this menu (found 2026-12-03 on a T5 S3 Pro).
  const int debugInfoIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_MAP_DEBUG_INFO));
  values.push_back(I18N.get(SETTINGS.mapDebugInfo ? StrId::STR_STATE_ON : StrId::STR_STATE_OFF));
  optionPopup_.showWithValues(
      StrId::STR_MAP, options, values, 0,
      [this, observeIdx, zoomInIdx, zoomOutIdx, wholeRouteIdx, pinsIdx,
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
       groupIdx,
#endif
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
       loraIdx,
#endif
       findIdx, nearbyIdx, modeIdx, rotationIdx, headingIdx, zoomModeIdx, reloadIdx, debugInfoIdx](int idx) {
        // Rows that redraw the map do not need the backdrop; rows
        // that change nothing on it (zoom mode) put it back
        // instead of re-rendering, and so does a plain dismiss
        // (loop()). Freed first for every redraw row, so the
        // buffer is not held across a tile read.
        // The pins list opens over the same map, so it keeps the backdrop --
        // openPinsMenu() gives it up itself if its own dialog outgrows the rect.
        bool keepsBackdrop = idx == zoomModeIdx || idx == pinsIdx || idx == nearbyIdx || idx == modeIdx;
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
        // The group list opens over the same map, exactly like the pins list.
        keepsBackdrop = keepsBackdrop || idx == groupIdx;
#endif
        if (!keepsBackdrop) dropMenuBackdrop();
        if (idx == observeIdx) {
          toggleObserveMode();
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
        } else if (idx == loraIdx) {
          // Takes effect now, not on the next screen: the map is holding the
          // radio, so the setter brings it up or parks it immediately. The
          // header gains or loses its glyph on the repaint that follows.
          bool persisted = false;
          loraPresenceSetMesh(!loraPresenceStatus().meshRunning, persisted);
#endif
        } else if (idx == pinsIdx) {
          // Recorded, not opened: this callback is running *inside* the popup's
          // own handleInput(), and show()ing from here reassigns the
          // std::function currently executing. loop() opens it next iteration.
          pendingPinPopup_ = PinPopup::List;
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
        } else if (idx == groupIdx) {
          // Recorded, not opened -- same reason as the pins list above.
          pendingGroupPopup_ = GroupPopup::List;
#endif
        } else if (idx == findIdx) {
          pendingPlaceSearch_ = true;
        } else if (idx == nearbyIdx) {
          // Same deferral, same reason. The radius search runs when the popup
          // opens, not here: it reads up to nine files off the card and this is
          // still inside the previous popup's input handler.
          pendingNearbyPopup_ = NearbyPopup::Menu;
        } else if (idx == zoomInIdx || idx == zoomOutIdx) {
          // The ladder step itself, then render now rather than on
          // stepZoom()'s settle timer: the settle exists to collapse a burst
          // of button presses, and a menu row cannot be pressed in a burst --
          // the popup is gone. Same reasoning as switchMode()'s own redraw.
          // The pixels the popup left behind need that frame anyway.
          //
          // Unless a frame is already in flight: stepZoom() then holds the step
          // (serviceDeferredInput()), and asking for a frame here would compose
          // the *old* rung first and the new one seconds later. Let the held step
          // bring its own frame through armRedraw().
          const bool rungHeld = frameInFlight();
          stepZoom(idx == zoomInIdx ? -1 : +1);
          if (rungHeld) return;
          redrawDueMs_ = 0;
          showBusy();
          renderCurrent();
        } else if (idx == wholeRouteIdx) {
          // Back to the whole route, at any point in a ride. Costs one full refresh
          // and one pass over the route file, the same as the frame the picker drew.
          redrawDueMs_ = 0;
          showBusy();
          renderRouteOverview();
        } else if (idx == modeIdx) {
          // Steps ride->hike->cycle->ride, one CONFIRM per step, and the menu
          // stays open (setKeepOpenRows() below) -- a rider steps to the mode
          // they want and leaves deliberately (Back, or any other row), rather
          // than one press picking blind and reloading behind it. mode_ is
          // committed and saved right away; the map redraw itself is deferred
          // to loop()'s menu-close handling, off mapMenuModeChanged_.
          const uint8_t next = (static_cast<uint8_t>(mode_) + 1) % kMapRideModeCount;
          switchMode(static_cast<MapRideMode>(next));
          optionPopup_.setRowValue(modeIdx, I18N.get(kMapModeIds[static_cast<uint8_t>(mode_)]));
          mapMenuModeChanged_ = true;
        } else if (idx == zoomModeIdx) {
          // No new frame: the setting has no runtime effect yet (auto zoom is
          // not wired up, docs/map-data-spec.md), so the map underneath is
          // still correct. Put the saved pixels back instead of re-reading
          // tiles for a picture that would come out identical.
          SETTINGS.mapZoomMode = SETTINGS.mapZoomMode == CrossPointSettings::MAP_ZOOM_MANUAL
                                     ? CrossPointSettings::MAP_ZOOM_AUTO
                                     : CrossPointSettings::MAP_ZOOM_MANUAL;
          SETTINGS.saveToFile();
          if (!restoreMenuBackdrop()) {
            // Without a backdrop the popup's pixels are still up and only a
            // real frame clears them.
            redrawDueMs_ = 0;
            showBusy();
            renderCurrent();
          }
        } else if (idx == rotationIdx) {
          SETTINGS.mapRotationMode = SETTINGS.mapRotationMode == CrossPointSettings::MAP_ROTATION_HEADING_UP
                                         ? CrossPointSettings::MAP_ROTATION_NORTH_UP
                                         : CrossPointSettings::MAP_ROTATION_HEADING_UP;
          SETTINGS.saveToFile();
          redrawDueMs_ = 0;
          showBusy();
          renderCurrent();
        } else if (idx == headingIdx) {
          SETTINGS.mapHeadingMode = SETTINGS.mapHeadingMode == CrossPointSettings::MAP_HEADING_AUTO
                                        ? CrossPointSettings::MAP_HEADING_MANUAL
                                        : CrossPointSettings::MAP_HEADING_AUTO;
          // Freeze on the heading the frame is showing right now, not a stale
          // or default one -- same capture updateManualHeadingCapture() does
          // from a fresh fix, called here because a menu pick is not a fix.
          updateManualHeadingCapture(lastHeading_);
          SETTINGS.saveToFile();
          redrawDueMs_ = 0;
          showBusy();
          renderCurrent();
        } else if (idx == reloadIdx) {
          redrawDueMs_ = 0;
          showBusy();  // Reload is the slowest thing on this screen; acknowledge it
          renderCurrent();
        } else if (idx == debugInfoIdx) {
          SETTINGS.mapDebugInfo = SETTINGS.mapDebugInfo ? 0 : 1;
          SETTINGS.saveToFile();
          redrawDueMs_ = 0;
          showBusy();
          renderCurrent();
        }
      });
  // The `Nearby` row when the whole point layer is switched off: dimmed and
  // unselectable, so it cannot open a screen that has nothing to search. Set
  // after show(), which clears the mask (OptionPopup::setDisabledRows()).
  if (!pointsEnabled()) {
    std::vector<uint8_t> disabled(options.size(), 0);
    disabled[static_cast<size_t>(nearbyIdx)] = 1;
    optionPopup_.setDisabledRows(std::move(disabled));
  }
  // Mode is the one row a rider steps through rather than picks once --
  // see the modeIdx branch above.
  {
    std::vector<uint8_t> keepOpen(options.size(), 0);
    keepOpen[static_cast<size_t>(modeIdx)] = 1;
    optionPopup_.setKeepOpenRows(std::move(keepOpen));
  }
  // The menu box, and every list opened from it, is the same rect (setSize()).
  // Two things follow: a list lands as the next step of this menu rather than as
  // a differently shaped box, and this one backdrop stays valid for the whole
  // chain -- menu, pin list, confirmation -- because the confirm box is smaller
  // and centred inside it.
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  // After show() (which resets the size class) and before the first draw: the
  // framebuffer still holds the map, which is what the backdrop is.
  captureMenuBackdrop();
  paintPopup();
}

// ---------------------------------------------------------------------- pins
//
// The Pins UI is popups over this screen (../../../docs/pins-plan.md, phase 3).
// Nothing here draws a pin on the map -- that is phase 4, in the marker pass.

size_t MapActivity::pinSlotForRow(size_t row) const {
  size_t seen = 0;
  for (size_t slot = 0; slot < PinStore::kSlotCount; ++slot) {
    if (!pins_.store().at(slot).present) continue;
    if (seen == row) return slot;
    ++seen;
  }
  return PinStore::kSlotCount;
}

bool MapActivity::pointsEnabled() const {
  // One read of one setting, and every point path goes through it: the shard
  // source's allocation, the render's mark walk, and the map menu's `Nearby`
  // row (../../docs/point-layer-lifecycle.md, decision 2). Read live rather
  // than cached in onEnter(): the Settings screen can flip it while this
  // activity is alive, and a cached copy would keep drawing marks the rider
  // just switched off.
  return SETTINGS.mapPointsEnabled != 0;
}

int32_t MapActivity::riderLatE7() const {
  // Observe mode repoints lastLatE7_ at whatever the rider panned to, so it is
  // the wrong answer to "where am I". The route overview does not: it holds the
  // fix in lastLatE7_ (applyFix()).
  return screenMode_ == MapScreenMode::Observe ? observeReturnLatE7_ : lastLatE7_;
}

int32_t MapActivity::riderLonE7() const {
  return screenMode_ == MapScreenMode::Observe ? observeReturnLonE7_ : lastLonE7_;
}

uint8_t MapActivity::riderHeading() const {
  return screenMode_ == MapScreenMode::Observe ? observeReturnHeading_ : lastHeading_;
}

const char* MapActivity::pinSaveRefusal() const {
  // Never write 0,0. With no fix at all there is nothing to save *at*, and a pin
  // off the coast of Ghana is worse than no pin.
  if (!hasReceivedAny_) return tr(STR_PIN_NO_FIX);
  return nullptr;
}

bool MapActivity::pinFixAgeWarning(char* buf, size_t bufLen) const {
  if (buf == nullptr || bufLen == 0) return false;
  buf[0] = '\0';
  // The fix restored off the card in onEnter() is where the rider was when they
  // last had a phone, which can be days ago -- and it has no age in minutes to
  // quote, only a session boundary.
  if (showingPersistedFix_ || lastFixMs_ == 0) {
    snprintf(buf, bufLen, "%s", tr(STR_PIN_FIX_LAST_SESSION));
    return true;
  }
  const uint32_t ageMs = millis() - lastFixMs_;
  if (ageMs < kPinStaleFixMs) return false;
  snprintf(buf, bufLen, tr(STR_PIN_FIX_AGE), static_cast<int>(ageMs / 60000u));
  return true;
}

void MapActivity::pinDistanceText(const PinEntry& entry, char* buf, size_t bufLen) const {
  if (buf == nullptr || bufLen == 0) return;
  if (!hasReceivedAny_) {
    // Nothing to measure from. "-" and never "0 m": zero is a real distance and
    // would read as "you are standing on it".
    snprintf(buf, bufLen, "-");
    return;
  }
  const uint32_t metres = PinGeo::distanceM(riderLatE7(), riderLonE7(), entry.latE7, entry.lonE7);
  PinGeo::formatDistance(metres, buf, bufLen);
}

void MapActivity::servicePendingPinPopup() {
  // The panel still holds the popup this one is replacing, and the new one draws
  // only its own rect. Put the map back into the buffer first, so a smaller box
  // lands on the map instead of inside the previous dialog's frame. Free when
  // the two rects match (the pixels are overdrawn immediately); the backdrop is
  // kept either way -- see paintMenuBackdrop().
  paintMenuBackdrop();
  const PinPopup which = pendingPinPopup_;
  const size_t arg = pendingPinArg_;
  pendingPinPopup_ = PinPopup::None;
  pendingPinArg_ = 0;
  // Exhaustive switch, no default, so a new value cannot land here silently
  // (control-flow-clarity).
  switch (which) {
    case PinPopup::None:
      return;
    case PinPopup::List:
      openPinsMenu();
      return;
    case PinPopup::AddList:
      openPinsAddList();
      return;
    case PinPopup::Offscreen:
      openPinsOffscreenList();
      return;
    case PinPopup::ConfirmSet:
      confirmPinReplaceSlot(arg);
      return;
    case PinPopup::ConfirmDelete:
      confirmPinDelete(arg);
      return;
    case PinPopup::Show:
      showPinOnMap(arg);
      return;
    case PinPopup::Save:
      if (arg < kPinSlotCount) savePin(kPinCatalog[arg].key, pinTypeLabel(arg));
      return;
  }
}

bool MapActivity::pinEdgeMarkerEnabled(const PinEntry& entry) const {
  // A key this build does not know has no bit of its own and follows the master --
  // wrong-but-visible beats a pin that silently has no marker (PinCatalog.h, the
  // unknown-key rule).
  if (entry.catalogIndex >= kPinSlotCount) return true;
  return (SETTINGS.mapPinsOffscreenMask & (1u << entry.catalogIndex)) != 0;
}

size_t MapActivity::pinEdgeMarkerCount() const {
  size_t on = 0;
  for (size_t slot = 0; slot < PinStore::kSlotCount; ++slot) {
    const PinEntry& entry = pins_.store().at(slot);
    if (entry.present && pinEdgeMarkerEnabled(entry)) ++on;
  }
  return on;
}

void MapActivity::openPinsOffscreenList() {
  // One row per saved pin plus `All` for the master switch. Only saved pins: a bit
  // for a slot with nothing in it is a setting for a pin that does not exist.
  std::vector<std::string> options;
  std::vector<std::string> values;
  const size_t count = pins_.pinCount();
  options.reserve(count + 1);
  values.reserve(count + 1);

  const bool master = SETTINGS.mapPinsOffscreen != 0;
  options.push_back(tr(STR_PIN_OFFSCREEN_ALL));
  values.emplace_back(I18N.get(master ? StrId::STR_STATE_ON : StrId::STR_STATE_OFF));

  for (size_t row = 0; row < count; ++row) {
    const PinEntry& entry = pins_.store().at(pinSlotForRow(row));
    options.emplace_back(pinEntryLabel(entry));
    if (!master) {
      // Not "Off": the bit is whatever it is, the master is simply overriding it.
      // A dash says that without needing a greyed-out row, which this popup cannot
      // draw.
      values.emplace_back("-");
    } else {
      values.emplace_back(I18N.get(pinEdgeMarkerEnabled(entry) ? StrId::STR_STATE_ON : StrId::STR_STATE_OFF));
    }
  }

  optionPopup_.showWithValues(StrId::STR_PIN_OFFSCREEN, options, values, pinsOffscreenRow_, [this](int idx) {
    if (idx == 0) {
      SETTINGS.mapPinsOffscreen = SETTINGS.mapPinsOffscreen ? 0 : 1;
    } else {
      const size_t slot = pinSlotForRow(static_cast<size_t>(idx - 1));
      const PinEntry& entry = pins_.store().at(slot);
      if (entry.catalogIndex < kPinSlotCount) {
        SETTINGS.mapPinsOffscreenMask ^= static_cast<uint16_t>(1u << entry.catalogIndex);
      }
    }
    SETTINGS.saveToFile();
    // The map underneath is now wrong -- a marker appeared or went away -- so the
    // backdrop is worth nothing and the close has to render a real frame. Dropping
    // it is how that happens: every dismiss path falls back to renderCurrent() when
    // there is nothing saved.
    dropMenuBackdrop();
    // Reopened rather than left closed, so a rider can flip several in one visit.
    // Through the pending mechanism, never a show() from inside this callback
    // (PinPopup).
    pinsOffscreenRow_ = static_cast<uint8_t>(idx);
    pendingPinPopup_ = PinPopup::Offscreen;
  });
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

// ## Nearby: the POI browser over the point layer -----------------------------
//
// ../../docs/nearby-menu.md has the three screens and the decisions behind
// them; ../../../docs/safety-concept.md, "Nearby", is the design this
// implements.

void MapActivity::servicePendingNearbyPopup() {
  // Same reason as servicePendingPinPopup(): the previous popup's pixels are on
  // the panel and the next one may be smaller.
  paintMenuBackdrop();
  const NearbyPopup which = pendingNearbyPopup_;
  const uint8_t arg = pendingNearbyArg_;
  pendingNearbyPopup_ = NearbyPopup::None;
  pendingNearbyArg_ = 0;
  // Exhaustive switch, no default, so a new value cannot land here silently.
  switch (which) {
    case NearbyPopup::None:
      return;
    case NearbyPopup::Menu:
      openNearbyMenu();
      return;
    case NearbyPopup::Category:
      openNearbyCategoryList(arg);
      return;
    case NearbyPopup::Detail:
      openNearbyPointDetail(arg);
      return;
  }
}

StrId MapActivity::nearbyCategoryLabel(uint8_t category) {
  // Indexed by MapSafetyCategory, which is also the menu's fixed row order --
  // that is why point_spec.py orders the enum for this screen and not for the
  // classifier (../../../docs/point-file-spec.md).
  switch (static_cast<MapSafetyCategory>(category)) {
    case MapSafetyCategory::Water:
      return StrId::STR_NEARBY_WATER;
    case MapSafetyCategory::Shelter:
      return StrId::STR_NEARBY_SHELTER;
    case MapSafetyCategory::Hut:
      return StrId::STR_NEARBY_HUT;
    case MapSafetyCategory::Lodging:
      return StrId::STR_NEARBY_LODGING;
    case MapSafetyCategory::Fuel:
      return StrId::STR_NEARBY_FUEL;
    case MapSafetyCategory::Hospital:
      return StrId::STR_NEARBY_HOSPITAL;
    case MapSafetyCategory::Pharmacy:
      return StrId::STR_NEARBY_PHARMACY;
    case MapSafetyCategory::Rescue:
      return StrId::STR_NEARBY_RESCUE;
    case MapSafetyCategory::EmergencyPhone:
      return StrId::STR_NEARBY_EMERGENCY_PHONE;
    case MapSafetyCategory::Transport:
      return StrId::STR_NEARBY_TRANSPORT;
    case MapSafetyCategory::Unknown:
      break;
  }
  return StrId::STR_MAP_PLACES;
}

StrId MapActivity::nearbyConditionLabel(uint8_t category, uint8_t flags) {
  // Water says what the condition means for water. A rider reads "Not verified"
  // under a spring and has to work out what was not verified; the whole point of
  // the flag is that nobody checked whether it is drinkable
  // (../../../docs/safety-concept.md, "Honesty rules").
  if (category == static_cast<uint8_t>(MapSafetyCategory::Water) && (flags & kPointUnverified) != 0) {
    return StrId::STR_NEARBY_WATER_UNVERIFIED;
  }
  // One line, not four. Order is worst-first: a restriction stops the rider
  // getting in at all, a season stops them getting in today, a fee is an
  // inconvenience, and "nobody checked" is the weakest claim of the four.
  if ((flags & kPointRestricted) != 0) return StrId::STR_NEARBY_COND_RESTRICTED;
  if ((flags & kPointSeasonal) != 0) return StrId::STR_NEARBY_COND_SEASONAL;
  if ((flags & kPointFee) != 0) return StrId::STR_NEARBY_COND_FEE;
  if ((flags & kPointUnverified) != 0) return StrId::STR_NEARBY_COND_UNVERIFIED;
  if ((flags & kPointUnstaffed) != 0) return StrId::STR_NEARBY_COND_UNSTAFFED;
  if ((flags & kPointOpenSided) != 0) return StrId::STR_NEARBY_COND_OPEN_SIDED;
  return StrId::STR_NEARBY_UNNAMED;  // caller checks flags first; never printed
}

void MapActivity::nearbyRowValue(const MapPointQuery::Hit& hit, char* buf, size_t bufLen) const {
  char distance[16];
  PinGeo::formatDistance(hit.metres, distance, sizeof(distance));
  // The flag column, the list's half of the map's corner triangle: one mark for
  // "there is a condition attached" and nothing finer, because at this size
  // nothing finer is readable and the exact condition is on the detail screen.
  const bool flagged = (hit.flags & kPointFlaggedOnMapMask) != 0;
  snprintf(buf, bufLen, "%s%s %s", flagged ? "? " : "", distance, MapPointQuery::sectorName(hit.sector));
}

bool MapActivity::runNearbyQuery() {
  // The query runs from the fix, never from the viewport: a hospital 14 km away
  // must be listed while the map shows 3x5 km. With no fix there is nothing to
  // search from, and a list measured from 0,0 would be worse than no list.
  if (!hasReceivedAny_) return false;

  if (!nearbyFile_) {
    nearbyFile_ = makeUniqueNoThrow<HalFileSource>();
    if (!nearbyFile_) {
      LOG_ERR(kLogTag, "OOM: HalFileSource for the Nearby query");
      return false;
    }
  }
  if (!nearbyQuery_) {
    nearbyQuery_ = makeUniqueNoThrow<MapPointQuery>(*nearbyFile_);
    if (!nearbyQuery_) {
      LOG_ERR(kLogTag, "OOM: MapPointQuery (%u bytes)", static_cast<unsigned>(sizeof(MapPointQuery)));
      return false;
    }
  }

  MapPointQuery::Config config;
  config.rootDir = kTileRoot;
  config.fixLatE7 = riderLatE7();
  config.fixLonE7 = riderLonE7();
  nearbyQuery_->begin(config);

  const bool ok = nearbyQuery_->nearestPerCategory(nearbyDistances_, kSafetyCategoryCount);
  LOG_INF(kLogTag, "nearby: %lu shard(s) read, %lu missing, %lu corrupt, %lu bytes",
          static_cast<unsigned long>(nearbyQuery_->shardsOpened()),
          static_cast<unsigned long>(nearbyQuery_->shardsMissing()),
          static_cast<unsigned long>(nearbyQuery_->shardsCorrupt()),
          static_cast<unsigned long>(nearbyQuery_->bytesRead()));
  return ok;
}

bool MapActivity::loadNearbyCategory(uint8_t category) {
  nearbyHitCount_ = 0;
  nearbyCategory_ = category;
  if (!nearbyQuery_) return false;
  nearbyHitCount_ = static_cast<uint8_t>(nearbyQuery_->listCategory(category, nearbyHits_, MapPointQuery::kMaxHits));
  return true;
}

void MapActivity::openNearbyMenu() {
  // Unreachable through the menu when the layer is off -- that row is dimmed
  // and unselectable. Guarded anyway: a screen that searched with the layer off
  // would allocate the query and read nine shards for a list nobody asked for.
  if (!pointsEnabled()) return;
  if (!runNearbyQuery()) {
    // A notice, not ten rows of "None": with no fix the distances are not
    // unknown, they are unanswerable. The map has to come back first, because
    // the menu's pixels are still on the panel (savePin's order).
    dropMenuBackdrop();
    redrawDueMs_ = 0;
    showBusy();
    renderCurrent();
    showPinNotice(tr(STR_NEARBY_NO_FIX));
    return;
  }

  std::vector<std::string> options;
  std::vector<std::string> values;
  std::vector<const freeink::Icon*> icons;
  options.reserve(kSafetyCategoryCount);
  values.reserve(kSafetyCategoryCount);
  icons.reserve(kSafetyCategoryCount);

  char value[24];
  char none[24];
  snprintf(none, sizeof(none), tr(STR_NEARBY_NONE_IN_RANGE), static_cast<int>(MapPointShards::kSearchRadiusM / 1000.0));

  // Every category, in the enum's order, always. A category never disappears:
  // an absent row reads as zero distance or as a bug, and both are worse than
  // the truth (../../../docs/safety-concept.md, "Nearby").
  for (uint8_t category = 1; category < kSafetyCategoryCount; ++category) {
    options.emplace_back(I18N.get(nearbyCategoryLabel(category)));
    // The same mark the map itself draws for this category (MapPointMarks.cpp,
    // kPoiIconByCategory) -- so picking a category and finding it on the map
    // are the same glyph, not two different ideas of "water".
    icons.push_back(category < sizeof(kPoiIconByCategory) / sizeof(kPoiIconByCategory[0]) ? kPoiIconByCategory[category]
                                                                                          : nullptr);
    if (nearbyDistances_[category] == MapPointQuery::kNoDistance) {
      values.emplace_back(none);
    } else {
      char distance[16];
      PinGeo::formatDistance(nearbyDistances_[category], distance, sizeof(distance));
      // A checkmark while that category's marks are on the map, the same shape
      // the off-screen pin list uses for a bit that is set.
      const bool shown = (nearbyCategoryMask_ & (1u << category)) != 0;
      snprintf(value, sizeof(value), "%s%s", shown ? "* " : "", distance);
      values.emplace_back(value);
    }
  }

  const int hideAllIdx = nearbyCategoryMask_ != 0 ? static_cast<int>(options.size()) : -1;
  if (hideAllIdx >= 0) {
    // One row that clears every layer, so a rider who turned three on does not
    // have to walk three rows to turn them off. No layer manager beyond this.
    options.push_back(tr(STR_NEARBY_HIDE_ALL));
    values.emplace_back();
  }

  // `Places`, not the menu row's own `Useful places`: a popup title is centred
  // in a dialog narrower than the row it was opened from, and the rider just
  // pressed the row, so the long form has nothing left to disambiguate.
  optionPopup_.showWithValues(StrId::STR_MAP_PLACES, options, values, 0, [this, hideAllIdx](int idx) {
    if (idx == hideAllIdx) {
      nearbyCategoryMask_ = 0;
      // The map underneath lost its marks, so the backdrop is worthless and the
      // close has to draw a real frame.
      dropMenuBackdrop();
      redrawDueMs_ = 0;
      showBusy();
      renderCurrent();
      return;
    }
    // Rows run 1..kSafetyCategoryCount-1, so the row index is the category id
    // minus one -- there is no `unknown` row.
    pendingNearbyArg_ = static_cast<uint8_t>(idx + 1);
    nearbyRow_ = 0;
    pendingNearbyPopup_ = NearbyPopup::Category;
  });
  optionPopup_.setIcons(std::move(icons));
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::openNearbyCategoryList(uint8_t category) {
  if (!loadNearbyCategory(category)) return;

  std::vector<std::string> options;
  std::vector<std::string> values;
  options.reserve(nearbyHitCount_ + 1u);
  values.reserve(nearbyHitCount_ + 1u);

  // `Show on map` first: it is what this screen is for when the rider is
  // deciding rather than picking.
  const bool shown = (nearbyCategoryMask_ & (1u << category)) != 0;
  options.push_back(tr(STR_NEARBY_SHOW_ON_MAP));
  values.emplace_back(I18N.get(shown ? StrId::STR_STATE_ON : StrId::STR_STATE_OFF));

  char value[24];
  for (uint8_t i = 0; i < nearbyHitCount_; ++i) {
    const MapPointQuery::Hit& hit = nearbyHits_[i];
    options.emplace_back(hit.name[0] != '\0' ? hit.name : tr(STR_NEARBY_UNNAMED));
    nearbyRowValue(hit, value, sizeof(value));
    values.emplace_back(value);
  }

  optionPopup_.showWithValues(I18N.get(nearbyCategoryLabel(category)), options, values, nearbyRow_,
                              [this, category](int idx) {
                                if (idx == 0) {
                                  toggleNearbyCategoryOnMap(category);
                                  return;
                                }
                                nearbyRow_ = static_cast<uint8_t>(idx);
                                pendingNearbyArg_ = static_cast<uint8_t>(idx - 1);
                                pendingNearbyPopup_ = NearbyPopup::Detail;
                              });
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::openNearbyPointDetail(uint8_t hitIndex) {
  if (hitIndex >= nearbyHitCount_) return;
  const MapPointQuery::Hit& hit = nearbyHits_[hitIndex];

  // Two rows, and both do something. The first cut of this screen carried the
  // distance and the condition as rows of their own, which put a menu cursor on
  // text that could not be pressed -- "it reads as a sloppy hack" (maintainer,
  // on hardware 2026-08-21). So the distance rides in the value column of the
  // row it belongs to (the one that takes you there) and the condition is a
  // note under the title (OptionPopup::setNote).
  std::vector<std::string> options;
  std::vector<std::string> values;
  char distance[24];
  nearbyRowValue(hit, distance, sizeof(distance));

  const int viewIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_NEARBY_VIEW_ON_MAP));
  values.emplace_back(distance);
  const int destIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_NEARBY_SET_DESTINATION));
  values.emplace_back();

  optionPopup_.showWithValues(hit.name[0] != '\0' ? hit.name : tr(STR_NEARBY_UNNAMED), options, values, viewIdx,
                              [this, hitIndex, viewIdx, destIdx](int idx) {
                                if (idx == viewIdx) {
                                  viewNearbyPointOnMap(hitIndex);
                                  return;
                                }
                                if (idx == destIdx) setNearbyDestination(hitIndex);
                              });
  // Only when the point actually carries one. A note that says nothing would
  // make every POI look conditional.
  const bool hasCondition = (hit.flags & (kPointFlaggedOnMapMask | kPointUnstaffed | kPointOpenSided)) != 0;
  if (hasCondition) optionPopup_.setNote(I18N.get(nearbyConditionLabel(hit.category, hit.flags)));
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::viewNearbyPointOnMap(uint8_t hitIndex) {
  if (hitIndex >= nearbyHitCount_) return;
  const MapPointQuery::Hit& hit = nearbyHits_[hitIndex];

  dropMenuBackdrop();

  // **Turn the category's layer on.** Without this the rider is taken to a
  // place with nothing on it: the marks are drawn only for categories the mask
  // carries, and `View on map` used to move the frame without setting the bit --
  // "kde je ten zdroj vody? ani prd" (maintainer, on hardware 2026-08-21).
  if (hit.category < 16) nearbyCategoryMask_ |= static_cast<uint16_t>(1u << hit.category);

  // And remember which one was asked for, so it can be told apart from its
  // neighbours: in a village a category is a field of squares, and the frame
  // being centred on one of them is not enough to say which.
  nearbyViewedLatE7_ = hit.latE7;
  nearbyViewedLonE7_ = hit.lonE7;
  nearbyViewedCategory_ = hit.category;
  nearbyViewedFlags_ = hit.flags;
  nearbyViewedValid_ = true;

  endPlaceView();
  // Observation mode wholesale, exactly as a pin's `Show` does: it already
  // stops the next fix yanking the frame back, and the menu's `Follow mode` row
  // already knows how to return to the rider.
  if (screenMode_ == MapScreenMode::Follow) {
    screenMode_ = MapScreenMode::Observe;
    // The return anchor is the rider, captured before the frame moves --
    // lastLatE7_ is about to be repointed at the POI.
    observeReturnLatE7_ = lastLatE7_;
    observeReturnLonE7_ = lastLonE7_;
    observeReturnHeading_ = lastHeading_;
    observeReturnSeq_ = lastDrawnSeq_;
  }
  redrawDueMs_ = 0;
  showBusy();
  // anchorHeading_, the heading the frame on the panel was drawn with: looking
  // at a POI must not also rotate the map.
  renderViewport(hit.latE7, hit.lonE7, anchorHeading_, lastDrawnSeq_);
}

void MapActivity::openPlaceSearch() {
  pendingPlaceSearch_ = false;
  // The press that picked the row is still down; its release belongs to the
  // search screen now. Left set, this would swallow the first CONFIRM after it.
  suppressConfirmRelease_ = false;
  // The panel is about to hold another screen, so nothing here may patch the old
  // frame any more -- onExit()'s sleep marker included, which runs on this
  // activity if the device goes to sleep from the search.
  markerPatchValid_ = false;
  viewportDrawn_ = false;
  headerRowDrawn_ = false;
  // The dense frame leaves a ghost under a fast refresh: the same hand-over
  // onExit() does for every other screen the map opens.
  renderer.requestCleanNextFrame();

  PlaceSearchActivity::Origin origin;
  origin.valid = hasReceivedAny_;
  origin.latE7 = riderLatE7();
  origin.lonE7 = riderLonE7();
  startActivityForResult(
      std::make_unique<PlaceSearchActivity>(renderer, mappedInput, kTileRoot, origin, pointsEnabled()),
      [this](const ActivityResult& result) {
        // The keyboard cancels on Back's press and this screen leaves the map on
        // its release, so the release still to come is spent here.
        suppressBackRelease_ = mappedInput.isPressed(MappedInputManager::Button::Back);
        pendingEntryCleanRefresh_ = true;
        redrawDueMs_ = 0;
        // Every branch below draws a whole frame, arrived tiles included.
        arrivalRedrawDueMs_ = 0;
        if (result.isCancelled) {
          // Back to exactly what was up, the whole-trip frame included.
          if (overviewShown_) {
            renderRouteOverview();
          } else {
            renderCurrent();
          }
          return;
        }
        showFoundPlace(std::get<PlaceResult>(result.data));
      });
}

void MapActivity::showFoundPlace(const PlaceResult& place) {
  // A useful place's mark is drawn only while its category is on, the same reason
  // viewNearbyPointOnMap() sets the bit.
  if (place.usefulCategory != 0 && place.usefulCategory < 16) {
    nearbyCategoryMask_ |= static_cast<uint16_t>(1u << place.usefulCategory);
  }
  nearbyViewedLatE7_ = place.latE7;
  nearbyViewedLonE7_ = place.lonE7;
  nearbyViewedValid_ = true;

  // Observation mode, exactly as `View on map` and a pin's `Show`: the next fix
  // must not pull the frame back.
  if (screenMode_ == MapScreenMode::Follow) {
    screenMode_ = MapScreenMode::Observe;
    observeReturnLatE7_ = lastLatE7_;
    observeReturnLonE7_ = lastLonE7_;
    observeReturnHeading_ = lastHeading_;
    observeReturnSeq_ = lastDrawnSeq_;
  }

  endPlaceView();
  placeView_ = true;
  placeLatE7_ = place.latE7;
  placeLonE7_ = place.lonE7;
  const uint8_t step = stepForPlace(place.latE7, place.lonE7);
  {
    // Not under a frame still being composed: it reads the rung all the way through.
    RenderLock lock;
    // Set even when it is the rider's own rung: with none set, a zoom at the place
    // moves and saves theirs, and `Follow mode` comes back at the place's rung.
    placeZoomStep_ = step;
    publishLadders();
  }

  if (placeMayFetch()) {
    double mercX = 0.0;
    double mercY = 0.0;
    MapProjection::lonLatToMerc(place.latE7 / 1e7, place.lonE7 / 1e7, mercX, mercY);
    placeShards_ = MapPointShards::rangeForRadius(mercX, mercY, MapPointShards::kSearchRadiusM);
    // Before the first frame, which is what says whether anything is missing: the
    // radio goes down in this very tick otherwise.
    beginPlaceFetch();
    // An ask still open is for the screen the rider left, and it would hold this one
    // back until it settles or goes 45 s unanswered. The phone takes a second ask as
    // a fresh start (TileFetcher.kt, startListing()).
    dropTileAsk();
  }
  renderViewport(place.latE7, place.lonE7, anchorHeading_, lastDrawnSeq_);
}

void MapActivity::toggleNearbyCategoryOnMap(uint8_t category) {
  nearbyCategoryMask_ ^= static_cast<uint16_t>(1u << category);
  LOG_INF(kLogTag, "nearby layer mask 0x%04x", static_cast<unsigned>(nearbyCategoryMask_));
  // The map underneath changed, so the saved pixels are wrong: drop the backdrop
  // and draw a real frame, exactly as the off-screen pin list does when it flips
  // a marker on.
  dropMenuBackdrop();
  redrawDueMs_ = 0;
  showBusy();
  renderCurrent();
}

void MapActivity::setNearbyDestination(uint8_t hitIndex) {
  if (hitIndex >= nearbyHitCount_) return;
  const MapPointQuery::Hit& hit = nearbyHits_[hitIndex];

  // Whether this replaces a destination or creates one, read before the write --
  // afterwards there is always one there.
  const bool replaced = hasDestination();

  // An ordinary v1 pin record under the `dest` key. No new catalogue row, no
  // provenance field: a pin record has nowhere to put "this was a spring", and
  // adding one means a v2 line that an older build skips whole, losing the pin
  // (../../../docs/safety-concept.md, "Set destination").
  // drawPins() reads the pin set on the render task, so a frame already being
  // composed has to finish before the set changes under it. One of the few
  // places that waits rather than skipping: a pin the rider asked for cannot be
  // dropped, and the wait is paid once per press.
  bool wrote;
  {
    RenderLock lock;
    wrote = pins_.pinSet("dest", hit.latE7, hit.lonE7, MapPins::utcNowOrZero());
  }

  // The header row now means something different, which is one of the two
  // exceptions to the 30 s repaint floor: setting and clearing a destination
  // change what the row *says* rather than its value.
  if (wrote) {
    nextDestRepaintMs_ = 0;
    drawnDestPresent_ = false;
  }

  // The frame first, the notice on top of it -- the popup's pixels are still on
  // the panel, so a notice drawn before the map would sit on the popup. Same
  // order savePin() uses. The frame is not optional either: the square becomes
  // the destination pin's balloon, which is the mark vocabulary saying what
  // happened without a word (../../../docs/map-render-spec.md).
  dropMenuBackdrop();
  redrawDueMs_ = 0;
  showBusy();
  renderCurrent();
  // tr() is a macro that pastes its argument after `StrId::`, so the choice has
  // to be made on the id and not inside the macro.
  const StrId notice =
      !wrote ? StrId::STR_PIN_WRITE_FAILED : (replaced ? StrId::STR_NEARBY_DEST_REPLACED : StrId::STR_NEARBY_DEST_SET);
  showPinNotice(I18N.get(notice));
}

// --- the destination readout in the header ----------------------------------

bool MapActivity::hasDestination() const {
  const PinEntry* entry = pins_.store().find("dest");
  return entry != nullptr && entry->present;
}

uint8_t MapActivity::destSector() const {
  const PinEntry* entry = pins_.store().find("dest");
  if (entry == nullptr || !entry->present) return 0;
  return MapPointQuery::sector8(riderLatE7(), riderLonE7(), entry->latE7, entry->lonE7);
}

uint32_t MapActivity::destQuantisedDistance() const {
  const PinEntry* entry = pins_.store().find("dest");
  if (entry == nullptr || !entry->present) return 0;
  const uint32_t metres = PinGeo::distanceM(riderLatE7(), riderLonE7(), entry->latE7, entry->lonE7);
  // The table from ../../docs/nearby-menu.md: 100 m steps under 1 km, 0.1 km to
  // 10 km, 1 km above. Returned in the printed unit's own steps, so a value that
  // has not changed cannot cause a repaint -- which is the whole reason this is
  // quantised harder than the Pins list's 10 m.
  if (metres < 10000) return metres / 100;  // 100 m steps, printed as m then as 0.1 km
  // Rounded, not truncated, and it has to match destHeaderText() exactly: a
  // quantised value that moves differently from the printed one either repaints
  // for nothing or holds a row that already reads wrong.
  return (metres + 500) / 1000;
}

bool MapActivity::destHeaderText(char* buf, size_t bufLen) const {
  if (buf == nullptr || bufLen == 0) return false;
  buf[0] = '\0';
  if (!hasDestination() || !hasReceivedAny_) return false;

  const PinEntry* entry = pins_.store().find("dest");
  const uint32_t metres = PinGeo::distanceM(riderLatE7(), riderLonE7(), entry->latE7, entry->lonE7);
  const char* sector = MapPointQuery::sectorName(destSector());

  // Never degrees, and never a metre. The device says the target is roughly
  // that way, roughly that far: a number that ticks every second on e-ink is
  // both a lie about the precision and a waveform pass per tick.
  if (metres < 1000) {
    snprintf(buf, bufLen, "%s %lu00 m", sector, static_cast<unsigned long>(metres / 100));
  } else if (metres < 10000) {
    snprintf(buf, bufLen, "%s %lu.%lu km", sector, static_cast<unsigned long>(metres / 1000),
             static_cast<unsigned long>((metres % 1000) / 100));
  } else {
    snprintf(buf, bufLen, "%s %lu km", sector, static_cast<unsigned long>((metres + 500) / 1000));
  }
  return true;
}

void MapActivity::openPinsMenu() {
  std::vector<std::string> options;
  std::vector<std::string> values;
  const size_t count = pins_.pinCount();
  options.reserve(count + 1);
  values.reserve(count + 1);

  // Add / Replace first, and it is the only row when nothing is saved yet: an
  // empty slot is not listed here (it lives in that list), so a rider with no
  // pins sees the one row that does something rather than ten that say "empty".
  options.push_back(tr(STR_PIN_ADD));
  values.emplace_back();

  // How many pins would put a marker on the edge, out of how many are saved. The
  // row is here rather than in the map menu because it belongs to the pins, and the
  // map menu is already up to fourteen rows long (docs/map-menu.md).
  const int offscreenIdx = static_cast<int>(options.size());
  options.push_back(tr(STR_PIN_OFFSCREEN));
  {
    char ratio[16];
    snprintf(ratio, sizeof(ratio), "%u/%u", static_cast<unsigned>(SETTINGS.mapPinsOffscreen ? pinEdgeMarkerCount() : 0),
             static_cast<unsigned>(count));
    values.emplace_back(ratio);
  }

  char distance[16];
  for (size_t row = 0; row < count; ++row) {
    const PinEntry& entry = pins_.store().at(pinSlotForRow(row));
    options.emplace_back(pinEntryLabel(entry));
    pinDistanceText(entry, distance, sizeof(distance));
    values.emplace_back(distance);
  }

  optionPopup_.showWithValues(StrId::STR_MAP_PINS, options, values, 0, [this, offscreenIdx](int idx) {
    if (idx == 0) {
      pendingPinPopup_ = PinPopup::AddList;
      return;
    }
    if (idx == offscreenIdx) {
      pinsOffscreenRow_ = 0;
      pendingPinPopup_ = PinPopup::Offscreen;
      return;
    }
    // Show is not a popup, but it renders a frame -- and rendering from inside
    // handleInput() would draw under the popup that is still on the panel. Same
    // deferral, same reason.
    pendingPinArg_ = static_cast<uint8_t>(pinSlotForRow(pinRowToListIndex(idx)));
    pendingPinPopup_ = PinPopup::Show;
  });
  // Row actions, so Delete and Replace are one press each instead of a submenu
  // per pin. This takes the front pair away from scrolling, which is why the side
  // hints go up with it (OptionPopup::setRowActions).
  OptionPopup::RowActions actions;
  actions.leftLabel = tr(STR_DELETE);
  actions.rightLabel = tr(STR_REPLACE);
  actions.confirmLabel = tr(STR_SHOW);
  actions.onLeft = [this](int idx) {
    // The rows above the pins (Add / Replace, Off-screen markers) have no pin under
    // them to delete, and a press that silently does nothing is better than one that
    // deletes the first pin.
    if (idx < kPinListFirstPinRow) return;
    pendingPinArg_ = static_cast<uint8_t>(pinSlotForRow(pinRowToListIndex(idx)));
    pendingPinPopup_ = PinPopup::ConfirmDelete;
  };
  actions.onRight = [this](int idx) {
    if (idx < kPinListFirstPinRow) return;
    pendingPinArg_ = static_cast<uint8_t>(pinSlotForRow(pinRowToListIndex(idx)));
    pendingPinPopup_ = PinPopup::ConfirmSet;
  };
  optionPopup_.setRowActions(std::move(actions));
  // Rotated by the theme: a right-pointing glyph lands pointing up, a left one
  // lands pointing down -- the same rotation drawPanSideHints() had to account
  // for, verified there on hardware.
  optionPopup_.setSideHints("→", "←", UI_10_FONT_ID);
  popupDrewSideHints_ = true;
  // Same size as the menu it came out of: a differently sized box in the middle
  // of the previous one reads as a different kind of dialog rather than the next
  // step of the same one, and matching it keeps the menu backdrop valid.
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::openPinsAddList() {
  // Every catalogue slot, so an empty one can be filled and an occupied one
  // replaced from the same place. Eleven rows scroll inside the popup's
  // six-row window, which costs one refresh per selection step and no RAM
  // (BaseTheme::optionPopupGeometry()).
  std::vector<std::string> options;
  std::vector<std::string> values;
  std::vector<const freeink::Icon*> icons;
  options.reserve(kPinSlotCount);
  values.reserve(kPinSlotCount);
  icons.reserve(kPinSlotCount);

  char distance[16];
  for (size_t i = 0; i < kPinSlotCount; ++i) {
    options.emplace_back(pinTypeLabel(i));
    icons.push_back(pinGlyphIcon(i));
    const PinEntry& entry = pins_.store().at(i);
    if (entry.present) {
      pinDistanceText(entry, distance, sizeof(distance));
      values.emplace_back(distance);
    } else {
      values.emplace_back();
    }
  }

  optionPopup_.showWithValues(StrId::STR_PIN_ADD, options, values, 0, [this](int idx) {
    const size_t catalogIndex = static_cast<size_t>(idx);
    if (catalogIndex >= kPinSlotCount) return;
    char age[48];
    const bool occupied = pins_.store().at(catalogIndex).present;
    // An empty slot saves straight away -- there is nothing to lose, so a
    // confirmation would only be in the way. Unless the fix is old: then the
    // save is about to record where the rider *was*, and that is worth a
    // question even on an empty slot.
    if (!occupied && !pinFixAgeWarning(age, sizeof(age))) {
      pendingPinArg_ = static_cast<uint8_t>(catalogIndex);
      pendingPinPopup_ = PinPopup::Save;
      return;
    }
    pendingPinArg_ = static_cast<uint8_t>(catalogIndex);
    pendingPinPopup_ = PinPopup::ConfirmSet;
  });
  optionPopup_.setIcons(std::move(icons));
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::confirmPinReplaceSlot(size_t slot) {
  if (slot >= PinStore::kSlotCount) return;
  const PinEntry& entry = pins_.store().at(slot);
  // A foreign key has no catalogue row, so the label is the raw key and the key
  // itself has to come off the entry -- which is also what keeps a pin written by
  // a later firmware replaceable rather than only deletable.
  //
  // Whether a slot is foreign is a property of `slot` itself (PinStore reserves
  // slots kPinSlotCount.. for foreign keys and never puts one in a catalogue
  // slot), not of `entry.catalogIndex` -- an empty catalogue slot defaults
  // `catalogIndex` to `kPinIndexUnknown` (PinStore.h), which equals
  // kPinSlotCount, so checking the entry made every never-saved catalogue slot
  // look foreign and read `entry.key` (never written, empty) instead of
  // `kPinCatalog[slot].key`. Reported 2026-08-24: saving to an empty slot
  // ("Base") failed with "no slot for ''" -- PinStore::makeSetRecord() refusing
  // the empty key that reached it this way.
  const bool foreign = slot >= kPinSlotCount;
  const char* key = foreign ? entry.key : kPinCatalog[slot].key;
  const char* label = foreign ? entry.key : pinTypeLabel(slot);

  char title[96];
  snprintf(title, sizeof(title), tr(STR_PIN_REPLACE_CONFIRM), label);

  // Cancel first, so the destructive option is never the one already under the
  // cursor. Same two-option shape as the reader's bookmark delete
  // (EpubReaderBookmarksActivity.cpp).
  const char* options[] = {tr(STR_CANCEL), tr(STR_REPLACE)};
  char keyCopy[kPinKeyBytes];
  snprintf(keyCopy, sizeof(keyCopy), "%s", key);
  std::string labelCopy(label);
  optionPopup_.show(title, options, 2, 0, [this, keyCopy, labelCopy](int idx) {
    if (idx != 1) {
      // Nothing changed, so the frame under the popup is still right.
      if (!restoreMenuBackdrop()) {
        redrawDueMs_ = 0;
        showBusy();
        renderCurrent();
      }
      return;
    }
    savePin(keyCopy, labelCopy.c_str());
  });
  // Same size as the list this confirmation replaces -- after show(), which
  // resets it to 0 (OptionPopup::resetRowChrome()). Missing here (every other
  // popup opener sets it) is why the confirm box used to compute its own
  // narrower size from just "Cancel"/"Replace" instead of matching the
  // Add/Replace or Pins list behind it. Reported on the S8 2026-08-24.
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Confirm);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::confirmPinDelete(size_t slot) {
  if (slot >= PinStore::kSlotCount) return;
  const PinEntry& entry = pins_.store().at(slot);
  if (!entry.present) return;

  char title[96];
  snprintf(title, sizeof(title), tr(STR_PIN_DELETE_CONFIRM), pinEntryLabel(entry));
  const char* options[] = {tr(STR_CANCEL), tr(STR_DELETE)};
  const int slotCopy = static_cast<int>(slot);
  optionPopup_.show(title, options, 2, 0, [this, slotCopy](int idx) {
    if (idx != 1) {
      if (!restoreMenuBackdrop()) {
        redrawDueMs_ = 0;
        showBusy();
        renderCurrent();
      }
      return;
    }
    deletePin(static_cast<size_t>(slotCopy));
  });
  // Same missing size hint as confirmPinReplaceSlot() above, after show() for
  // the same reason -- same fix.
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Confirm);
  dropBackdropIfPopupOutgrew();
  paintPopup();
}

void MapActivity::savePin(const char* key, const char* label) {
  dropMenuBackdrop();
  const char* refusal = pinSaveRefusal();
  if (refusal != nullptr) {
    // The popup's pixels are still on the panel, so the map has to come back
    // before the notice lands on top of it.
    redrawDueMs_ = 0;
    showBusy();
    renderCurrent();
    showPinNotice(refusal);
    return;
  }

  char notice[64];
  // drawPins() reads the pin set on the render task, so a frame already being
  // composed has to finish before the set changes under it. One of the few
  // places that waits rather than skipping: a pin the rider asked for cannot be
  // dropped, and the wait is paid once per press.
  bool wrote;
  {
    RenderLock lock;
    wrote = pins_.pinSet(key, riderLatE7(), riderLonE7(), MapPins::utcNowOrZero());
  }
  if (!wrote) {
    snprintf(notice, sizeof(notice), "%s", tr(STR_PIN_WRITE_FAILED));
  } else {
    snprintf(notice, sizeof(notice), tr(STR_PIN_SAVED), label);
  }
  // A full frame, not a backdrop restore: the pin belongs in the picture, and
  // from phase 4 on it is drawn in the same pass as the marker.
  redrawDueMs_ = 0;
  showBusy();
  renderCurrent();
  showPinNotice(notice);
}

void MapActivity::deletePin(size_t slot) {
  dropMenuBackdrop();
  if (slot >= PinStore::kSlotCount) return;
  // The label is read before the delete: afterwards the slot is empty and a
  // foreign key's label lives in the entry that just went away.
  char label[kPinKeyBytes + 16];
  snprintf(label, sizeof(label), "%s", pinEntryLabel(pins_.store().at(slot)));
  // drawPins() reads the pin set on the render task, so a frame already being
  // composed has to finish before the set changes under it. One of the few
  // places that waits rather than skipping: a pin the rider asked for cannot be
  // dropped, and the wait is paid once per press.
  bool ok;
  {
    RenderLock lock;
    ok = pins_.pinDelete(pins_.store().at(slot).key);
  }

  char notice[64];
  snprintf(notice, sizeof(notice), ok ? tr(STR_PIN_DELETED) : tr(STR_PIN_WRITE_FAILED), label);
  redrawDueMs_ = 0;
  showBusy();
  renderCurrent();
  showPinNotice(notice);
}

namespace {

// Liang-Barsky, cut down to what an edge marker needs: where the segment from
// `ox,oy` to `px,py` leaves the rectangle. False when the segment never enters it
// at all, which happens with the rider off screen (Observe mode panned away) and
// the pin on the far side.
bool clipExitPoint(double ox, double oy, double px, double py, double left, double top, double right, double bottom,
                   double& outX, double& outY) {
  double t0 = 0.0;
  double t1 = 1.0;
  const double dx = px - ox;
  const double dy = py - oy;
  const double p[4] = {-dx, dx, -dy, dy};
  const double q[4] = {ox - left, right - ox, oy - top, bottom - oy};
  for (int i = 0; i < 4; ++i) {
    if (p[i] == 0.0) {
      if (q[i] < 0.0) return false;  // parallel and outside this edge
      continue;
    }
    const double t = q[i] / p[i];
    if (p[i] < 0.0) {
      if (t > t1) return false;
      if (t > t0) t0 = t;
    } else {
      if (t < t0) return false;
      if (t < t1) t1 = t;
    }
  }
  outX = ox + dx * t1;
  outY = oy + dy * t1;
  return true;
}

}  // namespace

void MapActivity::sideHintEdgeInsets(int& left, int& right) const {
  left = 0;
  right = 0;
  Rect rects[2];
  const int screenW = renderer.getScreenWidth();
  const int n = GUI.sideButtonHintsFootprints(renderer, rects);
  for (int i = 0; i < n; ++i) {
    if (rects[i].x + rects[i].width / 2 >= screenW / 2) {
      right = std::max(right, screenW - rects[i].x);
    } else {
      left = std::max(left, rects[i].x + rects[i].width);
    }
  }
}

Rect MapActivity::pinEdgeArea() const {
  // Where an edge marker may land. Everything this screen draws over the map has a
  // fixed place, and a marker that lands under one of them is invisible -- measured
  // on the panel 2026-08-17, where one came out beneath the zoom hints with only
  // its "11" readable and another sat behind the button bar.
  //
  // The geometry comes from whoever owns each piece: the theme for both hint bands
  // (BaseTheme::buttonHintsRect(), sideButtonHintsRect()), this file's own compass
  // constants for the compass. Copying their numbers here is what drift is made of.
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  int top = kPinEdgeMargin;
  int bottom = screenH - kPinEdgeMargin;
  int right = screenW - kPinEdgeMargin;
  int left = kPinEdgeMargin;

  const Rect bottomHints = GUI.buttonHintsRect(renderer);
  if (bottomHints.height > 0) bottom = bottomHints.y - kPinEdgeMargin / 2;

  // Only while the boxes are drawn (sideButtonHintsRect() is empty otherwise),
  // and per edge: the X4 stacks both on the right, the X3 and the X4 Pro put one
  // on each side. Narrowing by the whole band's rect, as before, could not
  // express "one per side" and clamped neither edge there.
  if (GUI.sideButtonHintsRect(renderer).width > 0) {
    int insetLeft = 0, insetRight = 0;
    sideHintEdgeInsets(insetLeft, insetRight);
    if (insetRight > 0) right = std::min(right, screenW - insetRight - kPinEdgeMargin / 2);
    if (insetLeft > 0) left = std::max(left, insetLeft + kPinEdgeMargin / 2);
  }

  // The compass sits top-right and the header row above it; clear both by taking
  // the compass box's own bottom edge (compassRect(), which is where the glyph
  // and its halo are actually drawn).
  const Rect compass = compassRect();
  const int compassBottom = compass.y + compass.height;
  if (compassBottom + kPinEdgeMargin > top) top = compassBottom + kPinEdgeMargin / 2;

  if (right <= left || bottom <= top) return Rect{left, top, 0, 0};
  return Rect{left, top, right - left, bottom - top};
}

bool MapActivity::windowRefreshAffordable(int w, int h) const {
  if (w <= 0 || h <= 0) return false;
#if FREEINK_DRIVER_LGFX_EPD
  // The raw-parallel driver allocates nothing per window: it expands the band
  // into a canvas allocated once at boot (LgfxEpdDriver::displayWindow). The
  // heap test below guards Ssd1677Driver's per-window buffer, and on the T5 S3
  // Pro it would refuse a real window for a reason this board does not have
  // (t5s3-partial-refresh.md, section 6).
  return true;
#endif
  // The driver's own arithmetic: one bit per pixel, rows padded to whole bytes
  // (Ssd1677Driver::displayWindow). Rounded up rather than down -- the point is
  // to refuse early, not to be exact.
  const size_t bytes = (static_cast<size_t>(w) / 8 + 1) * static_cast<size_t>(h);
  const size_t largest = ESP.getMaxAllocHeap();
  const bool ok = bytes + kWindowHeapMargin <= largest;
  if (!ok) {
    LOG_DBG(kLogTag, "window %dx%d wants %u bytes, largest block %u -- full refresh instead", w, h,
            static_cast<unsigned>(bytes), static_cast<unsigned>(largest));
  }
  return ok;
}

void MapActivity::drawViewedNearbyPoint() {
  // A line per refusal, deliberately. This ring did not appear on hardware
  // 2026-08-22, three readings of this function could not say which guard took
  // it, and the laptop preview cannot show it at all -- the preview runs
  // MapRenderer through IMapCanvas and this draws straight onto GfxRenderer. So
  // the device has to say it.
  if (!nearbyViewedValid_) {
    LOG_DBG(kLogTag, "ring skipped: no viewed point set");
    return;
  }
  // Only while looking around. Back in Follow the rider is following themselves
  // again and a ring around something they looked at once is stale decoration.
  if (screenMode_ != MapScreenMode::Observe) {
    LOG_DBG(kLogTag, "ring skipped: not in observe mode");
    return;
  }

  double mercX = 0.0;
  double mercY = 0.0;
  MapProjection::lonLatToMerc(static_cast<double>(nearbyViewedLatE7_) / 1e7,
                              static_cast<double>(nearbyViewedLonE7_) / 1e7, mercX, mercY);
  int32_t sx = 0;
  int32_t sy = 0;
  proj_.projectMercWide(mercX, mercY, sx, sy);

  // A circle, not a bigger square, and with real white between it and the mark.
  //
  // The first cut was a rounded rect 3 px outside a 15 px square: on the panel
  // that reads as a square with a fatter border, not as a highlight. Measured
  // the hard way 2026-08-22 -- the log said `ring drawn at 230,600` while both
  // the maintainer and this session looked at the panel and saw no ring. A
  // different *shape* is what carries at this size, so the highlight is a circle
  // around the square with a 5 px gap, and the gap is knocked out in white so
  // the map underneath cannot fill it in.
  //
  // A rung whose style draws no squares still gets the ring: it may be around a
  // town the name search found, and then it is the only answer on the panel.
  const int squarePx = mapStyleFor(mode_, zoomStep()).pointSquarePx;
  const int side = squarePx > 0 ? squarePx : kViewedMarkPx;
  const int gap = 5;                  // white between the square and the circle
  const int radius = side / 2 + gap;  // circle radius around the mark's centre
  const int box = radius * 2;
  if (sx - radius - 2 < 0 || sy - radius - 2 < mapContentTop() || sx + radius + 2 >= renderer.getScreenWidth() ||
      sy + radius + 2 >= renderer.getScreenHeight()) {
    LOG_DBG(kLogTag, "ring skipped: point at %d,%d off the panel (%dx%d, content top %d)", (int)sx, (int)sy,
            renderer.getScreenWidth(), renderer.getScreenHeight(), mapContentTop());
    return;
  }

  const int x = static_cast<int>(sx) - radius;
  const int y = static_cast<int>(sy) - radius;
  // White ring outside the black one, the same halo trick the marker and the
  // compass use: this lands on live map lines, and a bare black circle over a
  // road casing is not a circle. Radius = half the box, which is what makes
  // drawRoundedRect draw a circle (MapRenderer does the same for a place dot).
  renderer.drawRoundedRect(x - 2, y - 2, box + 4, box + 4, 2, (box + 4) / 2, false);
  renderer.drawRoundedRect(x, y, box, box, 2, box / 2, true);
  LOG_DBG(kLogTag, "ring drawn at %d,%d, box %d", (int)sx, (int)sy, box);
}

void MapActivity::drawPins() {
  if (pins_.pinCount() == 0) return;

  // Straight onto GfxRenderer, not through IMapCanvas: a pin is not map data, it
  // is the rider's own mark, and MapRenderer knows nothing about it. That is also
  // why the webapp's firmware preview panel cannot show pins (parent
  // docs/device-preview.md) -- say so there rather than let someone chase it.
  //
  // Above the route rather than under it, which the plan had the other way round:
  // the route is drawn inside MapRenderer::render() as a second source, and pins
  // deliberately are not in that renderer at all. The glyph is small and its halo
  // is tight, so what it covers of a line is a few pixels at the pin's own place.
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  int drawn = 0;

  // Off-screen markers, when the rider turned them on. Collected first and drawn
  // after the loop, so overlapping ones can merge into a single glyph with a
  // count instead of stacking into an unreadable pile.
  const bool wantEdges = SETTINGS.mapPinsOffscreen != 0 && hasReceivedAny_;
  PinEdgeMark edges[kPinEdgeMax];
  size_t edgeCount = 0;
  size_t edgesDropped = 0;
  // Where the bearing is measured from: the rider, projected through the frame on
  // screen. Not the screen centre -- the marker sits low on the panel by design
  // (the marker ladder), so a centre-based ray points at the wrong edge.
  double riderX = 0.0;
  double riderY = 0.0;
  if (wantEdges) {
    double mercX = 0.0;
    double mercY = 0.0;
    MapProjection::lonLatToMerc(static_cast<double>(riderLatE7()) / 1e7, static_cast<double>(riderLonE7()) / 1e7, mercX,
                                mercY);
    int32_t rx = 0;
    int32_t ry = 0;
    proj_.projectMercWide(mercX, mercY, rx, ry);
    riderX = static_cast<double>(rx);
    riderY = static_cast<double>(ry);
    // Direction is measured from the rider only while the rider is on this frame.
    // Panned away in Observe mode they are not, and a ray between two points that
    // are both off the panel frequently crosses none of it -- so every distant pin
    // silently lost its marker (panel, 2026-08-17). Fall back to the middle of what
    // is on screen: "that way" from what the rider is looking at is the only
    // question a marker can answer then. The distance stays rider-to-pin, which is
    // the number they actually want.
    const Rect area = pinEdgeArea();
    const bool riderOnFrame =
        riderX >= area.x && riderX <= area.x + area.width && riderY >= area.y && riderY <= area.y + area.height;
    if (!riderOnFrame) {
      riderX = area.x + area.width / 2.0;
      riderY = area.y + area.height / 2.0;
      LOG_DBG(kLogTag, "pin markers: rider off frame, bearings from the screen centre");
    }
  }

  for (size_t slot = 0; slot < PinStore::kSlotCount; ++slot) {
    const PinEntry& entry = pins_.store().at(slot);
    if (!entry.present) continue;

    double mercX = 0.0;
    double mercY = 0.0;
    MapProjection::lonLatToMerc(static_cast<double>(entry.latE7) / 1e7, static_cast<double>(entry.lonE7) / 1e7, mercX,
                                mercY);
    // Wide projection: a pin can be a hundred kilometres away, which overflows the
    // int16_t path and would draw a glyph in the middle of the map
    // (MapProjection::projectMercWide).
    int32_t sx = 0;
    int32_t sy = 0;
    proj_.projectMercWide(mercX, mercY, sx, sy);

    // The balloon hangs *above* its tip, so the on-screen test is asymmetric: a
    // tip a little below the panel still has a readable body on it.
    const PinShapeFrame& upright = kPinShapeFrames[0];
    const bool offPanel = sx < -upright.w || sy < -upright.h || sx > screenW + upright.w || sy > screenH + upright.h;

    // A pin under the screen's own furniture is a pin the rider never sees, so
    // it is handled as one that is off the panel: it gets an edge marker if
    // markers are on, and it is counted either way (MapChrome.h).
    //
    // The balloon is *not* moved to a clear spot and *not* flipped to hang the
    // other way. Both would lie: the tip is the coordinate, and the shape's
    // orientation already means something -- drawPinBalloon()'s `step` turns it
    // so the point aims at an off-panel pin, so a flipped body would read as a
    // direction that was never given. Maintainer's call, 2026-09-15.
    //
    // Step 0 (point-down) is what every pin inside the viewport is drawn with,
    // so its frame is the box to test.
    const bool underChrome = !offPanel && chrome_.hits(static_cast<int>(sx) - upright.tipX,
                                                       static_cast<int>(sy) - upright.tipY, upright.w, upright.h);
    if (underChrome) ++pinsHiddenByChrome_;

    if (offPanel || underChrome) {
      if (!wantEdges) continue;
      if (!pinEdgeMarkerEnabled(entry)) continue;
      double ex = 0.0;
      double ey = 0.0;
      // Clipped to the area nothing else on this screen owns (pinEdgeArea()), not
      // to the panel: a marker under the hint bar or the compass is a marker the
      // rider never sees.
      const Rect area = pinEdgeArea();
      if (area.width <= 0 || area.height <= 0) continue;
      if (!clipExitPoint(riderX, riderY, static_cast<double>(sx), static_cast<double>(sy), area.x, area.y,
                         area.x + area.width, area.y + area.height, ex, ey)) {
        continue;
      }
      if (edgeCount >= kPinEdgeMax) {
        ++edgesDropped;
        continue;
      }
      PinEdgeMark& mark = edges[edgeCount++];
      mark.x = static_cast<int16_t>(ex);
      mark.y = static_cast<int16_t>(ey);
      // Unit direction times 64, not the raw difference: a pin 100 km away is
      // millions of pixels off and would overflow the int16 the mark keeps.
      const double vx = static_cast<double>(sx) - riderX;
      const double vy = static_cast<double>(sy) - riderY;
      const double len = sqrt(vx * vx + vy * vy);
      mark.dirX = len > 0.0 ? static_cast<int16_t>(lround(vx / len * 64.0)) : 0;
      mark.dirY = len > 0.0 ? static_cast<int16_t>(lround(vy / len * 64.0)) : 0;
      mark.metres = PinGeo::distanceM(riderLatE7(), riderLonE7(), entry.latE7, entry.lonE7);
      mark.catalogIndex = static_cast<uint8_t>(entry.catalogIndex);
      mark.count = 1;
      continue;
    }

    drawPinBalloon(static_cast<int>(sx), static_cast<int>(sy), entry.catalogIndex);
    ++drawn;
  }

  // Crowding: two pins in nearly the same direction leave the screen at nearly
  // the same point, and two arrows on top of each other read as one broken one.
  // Merge them into the nearest one's arrow with a count.
  for (size_t i = 0; i < edgeCount; ++i) {
    if (edges[i].count == 0) continue;
    for (size_t j = i + 1; j < edgeCount; ++j) {
      if (edges[j].count == 0) continue;
      const int dx = edges[i].x - edges[j].x;
      const int dy = edges[i].y - edges[j].y;
      if (dx * dx + dy * dy > kPinEdgeMergePx * kPinEdgeMergePx) continue;
      // The nearer pin's distance survives: "the closest of these is 2.4 km" is
      // the useful half of a merged marker.
      if (edges[j].metres < edges[i].metres) {
        edges[i].metres = edges[j].metres;
        edges[i].dirX = edges[j].dirX;
        edges[i].dirY = edges[j].dirY;
        // The nearest pin's identity travels with its distance: a merged marker
        // says "the closest of these is the parking, 2.4 km that way".
        edges[i].catalogIndex = edges[j].catalogIndex;
      }
      edges[i].count = static_cast<uint8_t>(edges[i].count + edges[j].count);
      edges[j].count = 0;
    }
  }

  size_t edgesUnplaceable = 0;
  for (size_t i = 0; i < edgeCount; ++i) {
    if (edges[i].count == 0) continue;
    if (drawPinEdgeMark(edges[i])) {
      ++drawn;
    } else {
      ++edgesUnplaceable;
    }
  }
  // Never a silent cap: a marker that was not drawn is a pin the rider cannot
  // see, which is exactly the failure the feature is about.
  if (edgesDropped > 0)
    LOG_ERR(kLogTag, "%u off-screen pin marker(s) dropped: more than %d", static_cast<unsigned>(edgesDropped),
            kPinEdgeMax);
  if (edgesUnplaceable > 0)
    LOG_ERR(kLogTag, "%u off-screen pin marker(s) had nowhere clear of the screen's furniture",
            static_cast<unsigned>(edgesUnplaceable));
  if (drawn > 0) LOG_DBG(kLogTag, "%d pin mark(s) drawn", drawn);
  // Said out loud even when off-screen markers are on and every one of these
  // got a marker: "three pins are behind the furniture" is the sentence that
  // explains a panel the rider is confused by, and with markers off it is the
  // only trace the pin left at all.
  if (pinsHiddenByChrome_ > 0) {
    LOG_DBG(kLogTag, "%u pin(s) hidden by screen furniture%s", static_cast<unsigned>(pinsHiddenByChrome_),
            wantEdges ? ", shown as edge markers" : "");
  }
}

void MapActivity::drawPinBalloon(int tipX, int tipY, size_t catalogIndex, uint8_t step) {
  // A map pin, not a bare glyph: the shape is a baked asset
  // (src/components/icons/pin-shape.svg through scripts/gen_pin_icons.py) and the
  // tail's point is *at* the coordinate. Both things a 16 px glyph could not do --
  // it is findable on a panel full of building outlines, and it says which pixel it
  // means instead of hovering over it (asked for on hardware 2026-08-17, where bare
  // glyphs were unfindable and vanished under the position marker).
  //
  // `step` turns the shape so its point aims somewhere other than straight down;
  // the glyph is drawn upright regardless, because a numeral that rotates with the
  // pin stops being readable. Step 0 is point-down, which is every pin inside the
  // viewport.
  //
  // Three passes, and the first is not optional: the ink array is an outline, so
  // without the silhouette painted white underneath, road lines show through the
  // head. Same reasoning as the marker's halo, just shaped like the pin.
  const PinShapeFrame& frame = kPinShapeFrames[step % kPinShapeSteps];
  const int x = tipX - frame.tipX;
  const int y = tipY - frame.tipY;
  renderer.drawMono1bpp(frame.mask, x, y, frame.w, frame.h, false);
  renderer.drawMono1bpp(frame.ink, x, y, frame.w, frame.h, true);
  renderer.drawMono1bpp(pinGlyphBits(catalogIndex), x + frame.headX - kPinGlyphPx / 2,
                        y + frame.headY - kPinGlyphPx / 2, kPinGlyphPx, kPinGlyphPx, true);
}

// Which baked rotation points closest to `dx,dy` (screen space, y down).
//
// Step k is the shape turned k * 360/kPinShapeSteps degrees clockwise from
// point-down, so its point aims at (-sin, cos) of that angle -- which inverts to
// atan2(-dx, dy).
uint8_t MapActivity::pinShapeStepFor(double dx, double dy) {
  if (dx == 0.0 && dy == 0.0) return 0;
  const double stepAngle = 2.0 * M_PI / kPinShapeSteps;
  double turns = atan2(-dx, dy) / stepAngle;
  int step = static_cast<int>(lround(turns)) % kPinShapeSteps;
  if (step < 0) step += kPinShapeSteps;
  return static_cast<uint8_t>(step);
}

bool MapActivity::slideEdgeMarkClear(const PinShapeFrame& frame, const Rect& area, int& headX, int& headY) const {
  const auto clear = [&](const int hx, const int hy) {
    const int boxX = hx - frame.headX;
    const int boxY = hy - frame.headY;
    if (boxX < area.x || boxY < area.y) return false;
    if (boxX + frame.w > area.x + area.width || boxY + frame.h > area.y + area.height) return false;
    return !chrome_.hits(boxX, boxY, frame.w, frame.h);
  };
  if (clear(headX, headY)) return true;

  // Outward in both axes at once, nearest first, so the mark moves as little as
  // it can. Sliding is allowed here and not for a pin's own balloon: this
  // position is already synthetic -- the clamps in drawPinEdgeMark() move it to
  // the boundary of the area -- and the bearing is carried by the shape's
  // rotation (pinShapeStepFor()), not by where the shape sits. A balloon at the
  // pin's real coordinate has no such freedom, because there the position *is*
  // the statement.
  for (int distance = kPinEdgeSlideStepPx; distance <= kPinEdgeSlideMaxPx; distance += kPinEdgeSlideStepPx) {
    const int offsetX[4] = {distance, -distance, 0, 0};
    const int offsetY[4] = {0, 0, distance, -distance};
    for (int i = 0; i < 4; ++i) {
      if (!clear(headX + offsetX[i], headY + offsetY[i])) continue;
      headX += offsetX[i];
      headY += offsetY[i];
      return true;
    }
  }
  return false;
}

bool MapActivity::drawPinEdgeMark(const PinEdgeMark& mark) {
  // The pin itself, turned so its point aims at where the pin actually is. An arrow
  // plus a distance said "11 km that way" and nothing about *what* was that way,
  // and a separate arrow next to an upright pin said it twice (both judged on the
  // panel 2026-08-17). One object now: the pin is the arrow.
  const double dx = static_cast<double>(mark.dirX) / 64.0;
  const double dy = static_cast<double>(mark.dirY) / 64.0;
  const uint8_t step = pinShapeStepFor(dx, dy);
  const PinShapeFrame& frame = kPinShapeFrames[step % kPinShapeSteps];
  const Rect area = pinEdgeArea();
  const int leftLimit = area.x;
  const int rightLimit = area.x + area.width;
  const int topLimit = area.y;
  const int bottomLimit = area.y + area.height;

  // Anchor on the head, not the point: the head is the shape's visual weight (it
  // carries the glyph), and drawPinBalloon() rotates the body around the tip, not
  // the head -- so a tip-anchored draw makes the head swing to a different screen
  // position every frame, which reads as the glyph "jumping" as the marker turns
  // (reported 2026-08-23). Anchoring the head instead keeps the glyph pinned to one
  // screen spot for all 16 rotations; the point is what swings, landing wherever
  // the turned body puts it. That does give up the point sitting exactly on the
  // boundary -- it now pokes past it by a frame-dependent amount -- which is an
  // accepted trade for the glyph no longer moving.
  int headX = mark.x;
  int headY = mark.y;
  if (headX - frame.headX < leftLimit) headX = leftLimit + frame.headX;
  if (headX - frame.headX + frame.w > rightLimit) headX = rightLimit - frame.w + frame.headX;
  if (headY - frame.headY < topLimit) headY = topLimit + frame.headY;
  if (headY - frame.headY + frame.h > bottomLimit) headY = bottomLimit - frame.h + frame.headY;

  // And off the screen's own furniture, which the area above cannot express:
  // measured on an X4 Pro panel 2026-09-15, a marker for a pin below the panel
  // landed squarely on the scale bar's "5 km" (MapChrome.h).
  if (!slideEdgeMarkClear(frame, area, headX, headY)) {
    LOG_DBG(kLogTag, "pin edge marker dropped: no clear spot within %d px of %d,%d", kPinEdgeSlideMaxPx, headX, headY);
    return false;
  }

  // drawPinBalloon() still takes a tip target -- back-solve it from the head
  // target and this frame's own tip-to-head offset.
  const int tipX = headX + frame.tipX - frame.headX;
  const int tipY = headY + frame.tipY - frame.headY;
  drawPinBalloon(tipX, tipY, mark.catalogIndex, step);

  char distance[16];
  PinGeo::formatDistance(mark.metres, distance, sizeof(distance));
  char text[24];
  if (mark.count > 1) {
    // How many pins are behind this one, and how far the nearest is. Plain
    // literals, no tr(): a multiplication sign is not language dependent, same
    // call as the map's "+"/"--" side hints.
    snprintf(text, sizeof(text), "%s x%u", distance, static_cast<unsigned>(mark.count));
  } else {
    snprintf(text, sizeof(text), "%s", distance);
  }

  // SMALL_FONT_ID (8pt), not UI_10: a distance readout is detail-view chrome, not
  // a primary label, and the same weight as scale-bar/header text overstated it
  // (reported 2026-08-23 alongside the pivot -- too big, too bold for what it is).
  const int textWidth = renderer.getTextWidth(SMALL_FONT_ID, text);
  const int textHeight = renderer.getLineHeight(SMALL_FONT_ID);
  // Under the head, not under the point: the point is against the edge of the area
  // and aiming outward, so there is no room that side.
  int textX = headX - textWidth / 2;
  int textY = headY - frame.headY + frame.h + 2;
  if (textY + textHeight > bottomLimit) textY = headY - frame.headY - textHeight - 2;
  // And not under the rider's own marker, which is drawn after this and would eat
  // it: a pin near the bottom edge puts its label exactly where the marker sits
  // (panel, 2026-08-17 -- measured, the label was at 149,685 90x24 against a marker
  // at 198,658 64x64).
  //
  // Sideways, not above or below: near the bottom edge there is no room either way,
  // and there is always most of a screen to one side. Vertical is the last resort.
  {
    int mx = 0, my = 0, mw = 0, mh = 0;
    // Where the marker is *about to* land, not where the last frame left it:
    // drawPins() only ever runs inside a full render, and a full render puts the
    // marker on the ladder anchor (renderViewport()). markerDrawnX_ still describes
    // the previous frame at this point.
    markerRect(MapViewport::anchorScreenX(renderer.getScreenWidth()), MapViewport::markerYForStep(markerStep()), mx, my,
               mw, mh);
    // The rider's marker, or the screen's furniture -- the escape routes below
    // serve both, so one condition drives them (MapChrome.h).
    const bool overlaps = (textX < mx + mw && textX + textWidth > mx && textY < my + mh && textY + textHeight > my) ||
                          chrome_.hits(textX, textY, textWidth, textHeight);
    if (overlaps) {
      if (mx - leftLimit >= textWidth + 4) {
        textX = mx - textWidth - 4;
      } else if (rightLimit - (mx + mw) >= textWidth + 4) {
        textX = mx + mw + 4;
      } else if (my - textHeight - 4 >= topLimit) {
        textY = my - textHeight - 4;
      } else {
        textY = my + mh + 4;
      }
    }
  }

  // White halo, not an opaque box: same technique place labels use
  // (MapLabels.cpp:315-325, kHaloRing) -- the map keeps showing between the
  // letters instead of disappearing under a filled rectangle, matching how a
  // place name reads at a detailed zoom (reported 2026-08-23).
  static constexpr int kHaloOffsets[8][2] = {{-1, 0}, {1, 0}, {0, -1}, {0, 1}, {-1, -1}, {1, -1}, {-1, 1}, {1, 1}};
  for (int radius = 1; radius <= 2; ++radius) {
    for (const auto& offset : kHaloOffsets) {
      renderer.drawText(SMALL_FONT_ID, textX + offset[0] * radius, textY + offset[1] * radius, text, false);
    }
  }
  renderer.drawText(SMALL_FONT_ID, textX, textY, text, true);
  return true;
}

void MapActivity::showPinOnMap(size_t slot) {
  dropMenuBackdrop();
  if (slot >= PinStore::kSlotCount) return;
  const PinEntry entry = pins_.store().at(slot);
  if (!entry.present) return;

  endPlaceView();
  // Observation mode wholesale (docs/map-observation-mode.md), rather than a
  // fourth kind of frame: it already stops the next fix yanking the viewport
  // back, and the menu's "Follow mode" row already knows how to return to the
  // rider. GPS keeps being recorded, the route is untouched.
  if (screenMode_ == MapScreenMode::Follow) {
    screenMode_ = MapScreenMode::Observe;
    // The return anchor is the rider, captured before the frame moves -- the same
    // capture toggleObserveMode() does, and for the same reason: lastLatE7_ is
    // about to be repointed at the pin.
    observeReturnLatE7_ = lastLatE7_;
    observeReturnLonE7_ = lastLonE7_;
    observeReturnHeading_ = lastHeading_;
    observeReturnSeq_ = lastDrawnSeq_;
  }
  // Already in Observe: the anchor is whatever fix was in effect when the rider
  // started looking around, which is still the right place to go back to.

  LOG_INF(kLogTag, "show pin %s at %ld,%ld", entry.key, static_cast<long>(entry.latE7), static_cast<long>(entry.lonE7));
  redrawDueMs_ = 0;
  showBusy();
  // anchorHeading_, the heading the frame on the panel was drawn with -- the same
  // choice panBy() makes, so looking at a pin does not also rotate the map.
  renderViewport(entry.latE7, entry.lonE7, anchorHeading_, lastDrawnSeq_);
}

void MapActivity::pinNoticeRect(int& x, int& y, int& w, int& h) const {
  const int pad = 6;
  h = renderer.getLineHeight(UI_12_FONT_ID) + pad * 2;
  w = renderer.getScreenWidth() - kTextX * 2;
  x = kTextX;
  // Above the busy badge's clearance line, which is itself above
  // GUI.drawButtonHints' band -- so the notice never lands on a hint box.
  y = renderer.getScreenHeight() - kBusyMarginBottom - h - pad;
}

void MapActivity::showPinNotice(const char* text) {
  if (text == nullptr || text[0] == '\0') return;
  // Five call sites read `renderCurrent(); showPinNotice(...)`, an ordering that
  // only worked while the render was synchronous: painted now, the notice would
  // sit under the frame that is about to be composed. Stash it instead and let
  // servicePendingPaints() draw it once the frame has landed.
  if (frameInFlight()) {
    taskENTER_CRITICAL(&mapFrameRequestSpinlock);
    strncpy(pendingNotice_, text, sizeof(pendingNotice_) - 1);
    pendingNotice_[sizeof(pendingNotice_) - 1] = '\0';
    taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
    return;
  }
  drawPinNotice(text);
}

void MapActivity::drawPinNotice(const char* text) {
  clearPinNotice();

  int x = 0, y = 0, w = 0, h = 0;
  pinNoticeRect(x, y, w, h);

  // Save what it covers, so the notice can go away again without re-reading a
  // tile. Small (a few KB at 480 px wide), and freed as soon as it is put back.
  const size_t size = renderer.getRegionByteSize(x, y, w, h);
  if (size > 0) {
    auto buffer = makeUniqueNoThrow<uint8_t[]>(size);
    if (buffer && renderer.copyRegionToBuffer(x, y, w, h, buffer.get(), size)) {
      pinNoticePatch_ = std::move(buffer);
      pinNoticePatchSize_ = size;
      pinNoticePatchRect_ = Rect{x, y, w, h};
    } else if (!buffer) {
      LOG_ERR(kLogTag, "pin notice patch unavailable: %u bytes", static_cast<unsigned>(size));
    }
  }

  // Opaque, like the compass halo and the busy badge: this lands on live map
  // lines, not on margin.
  renderer.fillRect(x, y, w, h, false);
  renderer.drawRect(x, y, w, h, kBusyBorder, true);
  const int textWidth = renderer.getTextWidth(UI_12_FONT_ID, text);
  const int textX = x + (w - textWidth) / 2;
  const int textY = y + (h - renderer.getLineHeight(UI_12_FONT_ID)) / 2;
  renderer.drawText(UI_12_FONT_ID, textX > x ? textX : x + 4, textY, text, true);

  if (!queueWindow(x, y, w, h, PowerTelemetry::WindowSite::Chrome)) {
    LOG_ERR(kLogTag, "pin notice window rejected: %d,%d %dx%d", x, y, w, h);
  }
  pinNoticeUntilMs_ = millis() + kPinNoticeMs;
}

void MapActivity::clearPinNotice() {
  pinNoticeUntilMs_ = 0;
  if (!pinNoticePatch_) return;
  if (frameInFlight()) {
    // A frame is on its way and it paints over the notice anyway. Putting the
    // patch back now would either race the compose or be erased by it a moment
    // later, so drop the patch and let the frame be the erase.
    pinNoticePatch_.reset();
    pinNoticePatchSize_ = 0;
    return;
  }
  const Rect rect = pinNoticePatchRect_;
  const bool written =
      renderer.copyBufferToRegion(rect.x, rect.y, rect.width, rect.height, pinNoticePatch_.get(), pinNoticePatchSize_);
  pinNoticePatch_.reset();
  pinNoticePatchSize_ = 0;
  if (!written) {
    LOG_ERR(kLogTag, "pin notice restore rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
    return;
  }
  if (!queueWindow(rect.x, rect.y, rect.width, rect.height, PowerTelemetry::WindowSite::Chrome)) {
    LOG_ERR(kLogTag, "pin notice clear window rejected: %d,%d %dx%d", rect.x, rect.y, rect.width, rect.height);
  }
}

void MapActivity::dropBackdropIfPopupOutgrew() {
  if (!menuBackdrop_) return;
  const Rect popup = optionPopup_.frameRect(renderer);
  const Rect saved = menuBackdropRect_;
  const bool covered = popup.x >= saved.x && popup.y >= saved.y && popup.x + popup.width <= saved.x + saved.width &&
                       popup.y + popup.height <= saved.y + saved.height;
  if (covered) return;
  // Restoring a rect smaller than what is on the panel would leave the previous
  // popup's frame around the new one, so the backdrop is worth nothing now. The
  // close then costs a full redraw, which is the behaviour before backdrops
  // existed.
  LOG_DBG(kLogTag, "menu backdrop dropped: popup %dx%d outgrew the saved %dx%d", popup.width, popup.height, saved.width,
          saved.height);
  dropMenuBackdrop();
}

void MapActivity::toggleObserveMode() {
  if (screenMode_ == MapScreenMode::Follow) {
    // Nothing on screen to look around in yet -- same "cost nothing" rule as
    // switchMode() picking the mode already on screen.
    if (!hasReceivedAny_) return;
    screenMode_ = MapScreenMode::Observe;
    // The fix in effect right now, so "Follow mode" later renders around the
    // rider's actual position and not wherever panning left off. Not
    // lastLatE7_/lastLonE7_ themselves -- panBy() repoints those at the pan
    // target on every step.
    observeReturnLatE7_ = lastLatE7_;
    observeReturnLonE7_ = lastLonE7_;
    observeReturnHeading_ = lastHeading_;
    observeReturnSeq_ = lastDrawnSeq_;
    LOG_DBG(kLogTag, "observation mode on, return point %d,%d", static_cast<int>(observeReturnLatE7_),
            static_cast<int>(observeReturnLonE7_));
    redrawDueMs_ = 0;
    showBusy();
    // Redraws the same frame that is already up -- the point is the button
    // hints switching to the pan labels, not a new picture.
    renderCurrent();
    return;
  }

  screenMode_ = MapScreenMode::Follow;
  endPlaceView();
  // Back to following the rider: the ring around whatever POI they went to look
  // at is stale decoration now (drawViewedNearbyPoint()).
  nearbyViewedValid_ = false;
  LOG_DBG(kLogTag, "observation mode off, returning to %d,%d", static_cast<int>(observeReturnLatE7_),
          static_cast<int>(observeReturnLonE7_));
  redrawDueMs_ = 0;
  showBusy();
  if (!hasReceivedAny_) {
    // There is no rider to go back to yet, only the waiting screen.
    renderWaiting();
    return;
  }
  renderViewport(observeReturnLatE7_, observeReturnLonE7_, observeReturnHeading_, observeReturnSeq_);
}

void MapActivity::panBy(PanDirection direction) {
  if (frameInFlight()) {
    // proj_ is rebuilt by the compose, and this function's whole job is to read
    // it. A press landing mid-frame would project through half a reset. Queued in
    // order, one frame each, because a pan step means "one step from where I am
    // looking now" and that place is whatever the previous step drew.
    if (pendingPanCount_ < sizeof(pendingPan_)) {
      pendingPan_[pendingPanCount_++] = static_cast<uint8_t>(direction);
    } else {
      LOG_INF(kLogTag, "pan queue full, press dropped");
    }
    return;
  }
  // Guards renderViewport()'s own OOM fallback (renderWaiting() when
  // source_ is null) rather than viewportDrawn_: that flag is about whether
  // an *incoming fix* may move the marker incrementally, not about whether a
  // frame is on screen -- the persisted-fix banner frame draws real tiles
  // with viewportDrawn_ left false, and panning is just as valid there.
  if (!source_) return;

  const int16_t markerY = MapViewport::markerYForStep(markerStep());
  // 30 % of the screen per press, not half of it: at half a screen the frame jumps
  // far enough that the rider has to re-find where they were looking, and every
  // press costs a full tile read and a refresh either way (asked for on hardware
  // 2026-08-17). Enough overlap to follow a road across two presses.
  const int16_t stepX = static_cast<int16_t>(renderer.getScreenWidth() * MapViewport::kPanStepPercent / 100);
  const int16_t stepY = static_cast<int16_t>(renderer.getScreenHeight() * MapViewport::kPanStepPercent / 100);
  int16_t targetX = MapViewport::anchorScreenX(renderer.getScreenWidth());
  int16_t targetY = markerY;
  switch (direction) {
    case PanDirection::Left:
      targetX -= stepX;
      break;
    case PanDirection::Right:
      targetX += stepX;
      break;
    case PanDirection::Up:
      targetY -= stepY;
      break;
    case PanDirection::Down:
      targetY += stepY;
      break;
  }

  // Inverse-project through proj_ -- the frame actually on screen, whether it
  // was drawn by the last real fix or the previous pan step -- so each press
  // moves one step from wherever the rider last panned to.
  double mercX = 0.0, mercY = 0.0;
  proj_.screenToMerc(targetX, targetY, mercX, mercY);
  double lat = 0.0, lon = 0.0;
  MapProjection::mercToLonLat(mercX, mercY, lat, lon);

  LOG_DBG(kLogTag, "pan: %d%% step, new anchor %.5f,%.5f", MapViewport::kPanStepPercent, lat, lon);
  showBusy();
  // Not coalesced on the settle timer stepZoom/stepMarker use: a pan step's
  // target is computed from the frame the *previous* step drew (proj_), which
  // does not exist until that render actually runs, so batching bursts would
  // collapse them onto the same target. Until T-2024 the render was synchronous
  // and loop() could not even see a second press before it returned; now it can,
  // and the queue at the top of this function is where those presses wait.
  renderViewport(static_cast<int32_t>(lat * 1e7), static_cast<int32_t>(lon * 1e7), anchorHeading_, lastDrawnSeq_);
}

void MapActivity::switchMode(MapRideMode newMode) {
  if (newMode == mode_) return;
  mode_ = newMode;
  LOG_DBG(kLogTag, "menu: mode -> %s", mapRideModeName(mode_));
  publishLadders();
  armSave();
  // No redraw here: the one caller is openMapMenu()'s Mode row, which keeps
  // the menu open across a cycle (setKeepOpenRows()) and owes the map a
  // redraw only once the rider actually leaves that row -- loop() does it
  // when the menu closes, off mapMenuModeChanged_.
}

void MapActivity::stepZoom(int delta) {
  if (frameInFlight()) {
    // The rung is read all through a compose (the projection, the tile range, the
    // marker's size), so moving it now would draw one frame out of two rungs.
    // Held instead, and applied whole by serviceDeferredInput().
    pendingZoomDelta_ = static_cast<int8_t>(pendingZoomDelta_ + delta);
    return;
  }
  const int next = static_cast<int>(zoomStep()) + delta;
  // Ends of the ladder are hard stops, not wraps. A press that changes
  // nothing must also cost nothing: no redraw, no SD write.
  if (next < 0 || next >= MapViewport::kZoomStepCount) return;
  const bool placeStep = placeZoomStep_ != kNoPlaceStep;
  if (placeStep) {
    placeZoomStep_ = static_cast<uint8_t>(next);
  } else {
    zoomStep_[static_cast<uint8_t>(mode_)] = static_cast<uint8_t>(next);
  }
  LOG_DBG(kLogTag, "zoom step %u (%.1f m/px, LOD z%u)", static_cast<unsigned>(zoomStep()),
          MapViewport::kZoomLadder[zoomStep()].mpp, static_cast<unsigned>(MapViewport::kZoomLadder[zoomStep()].z));
  publishLadders();
  armRedraw();
  if (!placeStep) armSave();
}

void MapActivity::stepMarker(int delta) {
  if (frameInFlight()) {
    // Same reason as stepZoom(): the rung decides the marker's screen row and the
    // space reserved above it, both read during the compose.
    pendingMarkerDelta_ = static_cast<int8_t>(pendingMarkerDelta_ + delta);
    return;
  }
  const int next = static_cast<int>(markerStep()) + delta;
  if (next < 0 || next >= MapViewport::kMarkerStepCount) return;
  // A rest position inside the keep-in margin can never settle: decide()
  // (MapFollow.cpp:31) checks the new fix's absolute screen position, and
  // after a ReAnchor the fix sits exactly at markerYForStep(next) -- so a
  // step that already violates the margin forces ReAnchor on every following
  // fix, moving or standing still. That is the "map keeps refreshing" bug
  // reported 2026-08-15: kMarkerLadder's last rung (760, MapViewport.h:181)
  // sits past the margin at every zoom rung (720-741 px, MapMarkerMetrics.h's
  // per-rung ring + MapFollow::kKeepInSlackPx). Checked against the full-size
  // marker's margin -- the largest one, rungs 0-4 -- so the step is refused
  // regardless of which rung is on screen now or chosen later.
  const int16_t worstCaseMarginPx = static_cast<int16_t>(kMarkerMetricsFull.ring + MapFollow::kKeepInSlackPx);
  if (MapViewport::markerYForStep(next) >= renderer.getScreenHeight() - worstCaseMarginPx) return;
  markerStep_[static_cast<uint8_t>(mode_)] = static_cast<uint8_t>(next);
  LOG_DBG(kLogTag, "marker step %u (y=%d)", static_cast<unsigned>(markerStep()),
          static_cast<int>(MapViewport::markerYForStep(markerStep())));
  publishLadders();
  armRedraw();
  armSave();
}

void MapActivity::servicePendingPaints() {
  // Both of these belong on top of the frame that was being composed when they
  // were asked for, and both are main-task objects: OptionPopup rebuilds a layout
  // cache and owns vectors handleInput() can replace, and the notice's patch is a
  // unique_ptr this task also resets (render()'s comment has the reason).
  if (frameInFlight()) return;
  if (pendingBackdropRestore_) {
    pendingBackdropRestore_ = false;
    // A menu opened again in the meantime owns the panel, and its own close
    // will put the map back. Painting the old backdrop now would land under
    // it, or over it.
    if (!optionPopup_.isActive()) {
      if (!restoreMenuBackdrop()) {
        redrawDueMs_ = 0;
        showBusy();
        renderCurrent();
      }
      // One paint per tick: the restore queued a push, and the next paint
      // waits for it.
      return;
    }
  }
  char notice[sizeof(pendingNotice_)];
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  memcpy(notice, pendingNotice_, sizeof(notice));
  pendingNotice_[0] = '\0';
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  if (notice[0] != '\0') {
    drawPinNotice(notice);
    // One paint per tick, as for the restore above: the notice queued a push,
    // and a popup painted after it in this same tick could be half drawn when
    // that push starts -- on an X4 Pro the push then records the half popup as
    // already on the glass (displayFinish() re-syncs the OLD plane from the
    // whole framebuffer). The popup repaint waits for the next idle tick.
    return;
  }

  if (popupRepaintDueMs_ == 0) return;
  // Only if it is still open: a row callback may have closed it, and painting a
  // dead menu back would strand it on the panel.
  if (!optionPopup_.isActive()) {
    popupRepaintDueMs_ = 0;
    return;
  }
  if (static_cast<int32_t>(millis() - popupRepaintDueMs_) < 0) return;
  popupRepaintDueMs_ = 0;
  // Drawn here, pushed by the render task: the whole-panel refresh is a
  // 0.62 s wait on an X4 Pro (2026-12-14) that the main task used to sit out.
  if (optionPopup_.processRender(renderer, mappedInput, false)) queueFullRefresh();
}

void MapActivity::serviceDeferredInput() {
  // Everything here was held because a frame owned the panel. One action per
  // tick, each one getting its own frame: the next tick sees that frame in
  // flight and comes back later.
  if (frameInFlight()) return;

  if (pendingLadderSync_) {
    pendingLadderSync_ = false;
    syncLaddersFromConsole();
  }

  // A fix beats a ladder press: it is the answer to "where am I", and it is the
  // one thing here that goes stale on its own.
  if (hasPendingFix_ && !fixTurnYielded_) {
    hasPendingFix_ = false;
    applyFix(pendingFixLatE7_, pendingFixLonE7_, pendingFixHeading_, pendingFixSeq_);
    return;
  }

  // An overview is a picture the rider explicitly asked for and it holds the
  // frame until a button asks for the map back (overviewShown_). A ladder press
  // held from before it opened is not that button, and applying it would replace
  // the overview a second after it appeared.
  if (overviewShown_) {
    if (pendingZoomDelta_ != 0 || pendingMarkerDelta_ != 0 || pendingPanCount_ > 0) {
      LOG_INF(kLogTag, "held presses dropped: the route overview owns the frame");
    }
    pendingZoomDelta_ = 0;
    pendingMarkerDelta_ = 0;
    pendingPanCount_ = 0;
    return;
  }

  if (pendingZoomDelta_ != 0) {
    // One rung at a time, not the sum: both ladders refuse an out-of-range
    // result outright rather than clamping it, so feeding back an accumulated
    // -3 from rung 2 would move nothing at all and swallow three presses. The
    // settle timer in armRedraw() still coalesces them into one redraw.
    const int step = pendingZoomDelta_ < 0 ? -1 : 1;
    pendingZoomDelta_ = static_cast<int8_t>(pendingZoomDelta_ - step);
    stepZoom(step);
    return;
  }
  if (pendingMarkerDelta_ != 0) {
    const int step = pendingMarkerDelta_ < 0 ? -1 : 1;
    pendingMarkerDelta_ = static_cast<int8_t>(pendingMarkerDelta_ - step);
    stepMarker(step);
    return;
  }
  if (pendingPanCount_ > 0) {
    // Only in the mode that pans. A queued step applied after the rider went
    // back to Follow would anchor the frame 30 % off the rider and leave a
    // marker claiming to be where they are not -- and a parked phone sends no
    // new seq to correct it (loop()'s BLE branch).
    if (screenMode_ != MapScreenMode::Observe) {
      LOG_INF(kLogTag, "held pans dropped: no longer in observation mode");
      pendingPanCount_ = 0;
      return;
    }
    const PanDirection dir = static_cast<PanDirection>(pendingPan_[0]);
    for (uint8_t i = 1; i < pendingPanCount_; ++i) pendingPan_[i - 1] = pendingPan_[i];
    --pendingPanCount_;
    panBy(dir);
    return;
  }
}

void MapActivity::armRedraw() {
  redrawDueMs_ = millis() + kButtonSettleMs;
  // Before the settle, not after: the whole point is that the press is
  // acknowledged now rather than when the map is ready.
  showBusy();
}

void MapActivity::armSave() { saveDueMs_ = millis() + kSaveSettleMs; }

void MapActivity::publishLadders() { consoleState_.setLadders(zoomStep(), markerStep(), mode_); }

void MapActivity::syncLaddersFromConsole() {
  const MapRideMode requestedMode = consoleState_.mode();
  if (requestedMode != mode_) {
    // Switching mode brings that mode's own steps back -- they were never
    // lost, they were sitting in their own slot while another mode was
    // current. Nothing is read back off the card here (see MapActivity.h).
    mode_ = requestedMode;
    LOG_DBG(kLogTag, "mode %s: zoom step %u, marker step %u, class mask 0x%08lx", mapRideModeName(mode_),
            static_cast<unsigned>(zoomStep()), static_cast<unsigned>(markerStep()),
            static_cast<unsigned long>(modeMasks_.forMode(mode_, zoomStep())));
  } else {
    const uint8_t index = static_cast<uint8_t>(mode_);
    if (consoleState_.zoomStep() < MapViewport::kZoomStepCount) {
      (placeZoomStep_ != kNoPlaceStep ? placeZoomStep_ : zoomStep_[index]) = consoleState_.zoomStep();
    }
    if (consoleState_.markerStep() < MapViewport::kMarkerStepCount) markerStep_[index] = consoleState_.markerStep();
  }
  // Push the resolved values back: after a mode switch the console's own
  // copy is a step behind, and `info` must report what is on screen.
  publishLadders();
  armSave();
}

void MapActivity::saveLaddersIfChanged() {
  // Every mode's slot is written, not just the current one: a rider who set
  // hike's steps and then switched to ride must not lose hike's on the next
  // save.
  bool changed = SETTINGS.mapMode != static_cast<uint8_t>(mode_);
  for (uint8_t mode = 0; mode < kMapRideModeCount && !changed; ++mode) {
    changed = SETTINGS.mapZoomStep[mode] != zoomStep_[mode] || SETTINGS.mapMarkerStep[mode] != markerStep_[mode];
  }
  // **The rider's position, not the frame's anchor.** riderLatE7() and not
  // lastLatE7_, and the difference is a real bug this replaced (found on
  // hardware 2026-08-21, docs/map-observation-mode.md, "The pan target is not
  // the rider"): renderViewport() repoints lastLatE7_ at whatever it draws, so
  // after a pan, a pin's `Show` or Nearby's `View on map` that variable is the
  // place the rider was *looking at*. Persisting it wrote the pan target as the
  // last known fix, and the next entry into the map drew the Follow marker --
  // ring plus heading arrow -- on it, claiming the rider was standing there.
  const int32_t fixLatE7 = riderLatE7();
  const int32_t fixLonE7 = riderLonE7();
  const uint8_t fixHeading = riderHeading();
  // Only a fix this *session* actually produced, never the one onEnter()
  // just bootstrapped off the card -- otherwise every re-entry would write
  // the same fix straight back at itself. showingPersistedFix_ is exactly
  // that distinction (cleared the moment a real fix lands, see loop()).
  const bool fixChanged = hasReceivedAny_ && !showingPersistedFix_ &&
                          (!SETTINGS.mapHasLastFix || SETTINGS.mapLastLatE7 != fixLatE7 ||
                           SETTINGS.mapLastLonE7 != fixLonE7 || SETTINGS.mapLastHeading != fixHeading);
  // CLAUDE.md rule 8: never write the settings file on every interaction.
  // The presses (and now fixes) already coalesced into one deadline; this is
  // the second guard, and the one that makes leaving and re-entering the map
  // free when nothing actually moved.
  if (!changed && !fixChanged) return;

  SETTINGS.mapMode = static_cast<uint8_t>(mode_);
  for (uint8_t mode = 0; mode < kMapRideModeCount; ++mode) {
    SETTINGS.mapZoomStep[mode] = zoomStep_[mode];
    SETTINGS.mapMarkerStep[mode] = markerStep_[mode];
  }
  if (fixChanged) {
    SETTINGS.mapHasLastFix = true;
    SETTINGS.mapLastLatE7 = fixLatE7;
    SETTINGS.mapLastLonE7 = fixLonE7;
    SETTINGS.mapLastHeading = fixHeading;
  }
  if (!SETTINGS.saveToFile()) {
    LOG_ERR(kLogTag, "failed to persist map ladder state");
    return;
  }
  // What was written, which at a found place is not what is on the panel.
  LOG_DBG(kLogTag, "saved ladder state: mode %s, zoom %u, marker %u", mapRideModeName(mode_),
          static_cast<unsigned>(zoomStep_[static_cast<uint8_t>(mode_)]), static_cast<unsigned>(markerStep()));
}

bool MapActivity::preventAutoSleep() {
  // Whichever radio this session actually runs, not BLE specifically.
  //
  // **This was `return ble.isRunning()` and that became a bug on 2026-09-04.**
  // It was correct while the map always started BLE: the server was up, so the
  // screen always inhibited sleep. Then onEnter() stopped starting BLE on a GNSS
  // session (bleInUse_, MapActivity.h) and this line kept asking about BLE --
  // so a rider walking with the receiver got a map screen that let the device
  // deep-sleep out from under them. Deep sleep is a full chip reset, so every
  // wake cold-started the receiver, and a cold start that never finishes is a
  // receiver that never fixes. Reported after a 15-minute walk with no position.
  //
  // The lesson is not about this line. Skipping `begin()` silently changed every
  // caller that used `isRunning()` as a stand-in for "the map is live", and this
  // was one. Anything else keyed on the BLE server as a proxy for the screen
  // being in use needs the same read.
#ifdef FREEINK_CAP_GNSS
  if (!bleInUse_) return gnss.running();
#endif
  return freeink::BlePositionServer::getInstance().isRunning();
}

void MapActivity::kickFullClock() { powerManager.setPowerSaving(false); }

bool MapActivity::preventThrottle() {
  // Queued work the rider is waiting on, or bytes moving. Everything else on
  // this screen is a handful of integer compares per tick and runs fine at the
  // BLE-safe clock.
  return redrawDueMs_ != 0 || arrivalRedrawDueMs_ != 0 || transfer_.status().active;
}

#if defined(ENABLE_GROUP_CMD) && ENABLE_GROUP_CMD

IMapGroupSource::Ingest MapActivity::LockedGroup::groupPosition(std::string_view idOrAcr, const GroupFix& fix) {
  // drawGroup() walks the roster and the store on the render task. A position
  // arriving over a radio or a cable rewrites both, and unlike a button press it
  // cannot be deferred -- the sender is owed an answer and the card write has to
  // happen now. So it waits out the frame, exactly as a console `pin set` does.
  RenderLock lock;
  return group_.groupPosition(idOrAcr, fix);
}

IMapGroupSource::Edit MapActivity::LockedGroup::groupAdd(std::string_view acr, std::string_view id,
                                                         std::string_view name) {
  RenderLock lock;
  return group_.groupAdd(acr, id, name);
}

IMapGroupSource::Edit MapActivity::LockedGroup::groupRemove(std::string_view idOrAcr) {
  RenderLock lock;
  return group_.groupRemove(idOrAcr);
}

bool MapActivity::LockedGroup::groupReload(size_t& skipped) {
  // The heaviest of the four: it rereads the roster file and replays the black
  // box, so it holds the lock across card I/O. That is the trade the alternative
  // cannot make -- a reload that renumbers slots while the compose walks them
  // draws one member's marker under another's letters.
  RenderLock lock;
  return group_.groupReload(skipped);
}

#endif  // ENABLE_GROUP_CMD

bool MapActivity::LockedPins::pinSet(std::string_view key, int32_t latE7, int32_t lonE7, uint32_t utc) {
  // drawPins() walks this store on the render task. A console `pin set` is the
  // one console command that rewrites it, and unlike a button press it cannot be
  // deferred -- its reply is owed. So it waits out the frame, exactly as the
  // menu's own pin paths do.
  RenderLock lock;
  return pins_.pinSet(key, latE7, lonE7, utc);
}

bool MapActivity::LockedPins::pinDelete(std::string_view key) {
  RenderLock lock;
  return pins_.pinDelete(key);
}

void MapActivity::checkOnLoopTask(const char* what) const {
  // The invariant, made observable. Every frameInFlight() gate on this screen is
  // a check-then-paint, and it is race-free only because a compose or a panel
  // push cannot start between the check and the paint -- which holds only while
  // every request comes from the task that runs loop(). LOG_ERR rather than
  // assert() alone: a release build compiles the assert out, and a rule whose
  // violation is invisible is a wish (CLAUDE.md, "Code comments answer WHY").
  if (loopTaskHandle_ != nullptr && xTaskGetCurrentTaskHandle() != loopTaskHandle_) {
    LOG_ERR(kLogTag, "%s requested off the loop task -- every frameInFlight() gate is now a race", what);
    assert(false && "MapActivity panel work requested off the main task");
  }
}

void MapActivity::requestFrame(FrameRequest kind, int32_t latE7, int32_t lonE7, uint8_t headingStep, uint8_t seq) {
  checkOnLoopTask("frame");
  // A menu close still waiting to put its backdrop back (restoreMenuBackdrop())
  // is answered by this frame: it repaints the whole panel, popup pixels
  // included. Restoring afterwards would paste the old picture into the new
  // one, which is exactly the stale rectangle the backdrop rules exist to
  // prevent (T-266 step 2 review). Main task only, like the backdrop itself.
  //
  // Unconditionally, not only when a restore is pending: a backdrop still held
  // by an open menu describes the frame this request is about to replace, and
  // a later close would paste it over the new one. No path is known to request
  // a frame under an open menu (loop() returns early while the popup is
  // active); this keeps it so if one appears (branch review, 2026-12-14).
  pendingBackdropRestore_ = false;
  dropMenuBackdrop();
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  // Last request wins. Three quick zoom presses used to paint three frames back
  // to back because each call site drew its own; they now coalesce into the one
  // frame the rider is waiting for.
  pendingFrame_ = kind;
  pendingFrameLatE7_ = latE7;
  pendingFrameLonE7_ = lonE7;
  pendingFrameHeading_ = headingStep;
  pendingFrameSeq_ = seq;
  // Which kind of picture the panel is about to hold, decided here rather than
  // when the compose gets round to it. overviewShown_ is what makes a fix hold
  // instead of redrawing (applyFix()), and set at compose time it left a window
  // between the request and the first pixel where an arriving fix requested an
  // ordinary viewport -- last request wins, so the overview the rider picked was
  // simply never drawn. Same failure the anchor had, same fix.
  if (kind == FrameRequest::RouteOverview) {
    overviewShown_ = true;
  } else if (kind == FrameRequest::Viewport || kind == FrameRequest::Current) {
    overviewShown_ = false;
  }
  if (kind == FrameRequest::Viewport) {
    // The anchor a ladder step re-renders around. A zoom step is this same call
    // with a different mpp, so it has to know what the frame was built around --
    // otherwise zooming out shows more of wherever the marker has drifted to
    // instead of more of the road ahead (docs/map-data-spec.md).
    //
    // Set here rather than in composeViewport() so the newest request wins: a
    // compose that started before the latest fix must not put its own older
    // coordinates back when it finishes.
    lastLatE7_ = latE7;
    lastLonE7_ = lonE7;
    lastHeading_ = headingStep;
  }
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  // Deferred rather than immediate: ActivityManager sends one notification at the
  // end of the loop iteration, so a row callback that asks twice pays once.
  requestUpdate();
}

void MapActivity::renderCurrent() { requestFrame(FrameRequest::Current); }

void MapActivity::renderWaiting() { requestFrame(FrameRequest::Waiting); }

void MapActivity::renderLoadingTiles() { requestFrame(FrameRequest::LoadingTiles); }

void MapActivity::renderRouteOverview() { requestFrame(FrameRequest::RouteOverview); }

void MapActivity::repaintAfterOverlay() {
  // The screen that is up, not renderCurrent() alone. The ordinary render only
  // repaints what changed, so it left the low-voltage popup on the map
  // (t5s3pro-b, 2026-12-08); renderCurrent() cleared it but also clears
  // overviewShown_ (requestFrame()), which swapped a route overview for the
  // street map -- the trap the lock-toggle path above already paid for.
  if (overviewShown_) {
    renderRouteOverview();
  } else {
    renderCurrent();
  }
  // A menu open over the map owns the panel. The frame just requested paints
  // over it, so it is painted back once that frame lands (paintPopup() waits
  // out the compose); otherwise it would stay live and invisible. Review
  // 2026-12-08.
  if (optionPopup_.isActive()) paintPopup();
}

void MapActivity::onLowVoltageReleased() {
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  // Same call as onEnter(): it checks the rider's own radio switch itself.
  loraPresenceHoldRadio(true);
#endif
}

void MapActivity::renderViewport(int32_t latE7, int32_t lonE7, uint8_t headingStep, uint8_t seq) {
  requestFrame(FrameRequest::Viewport, latE7, lonE7, headingStep, seq);
}

void MapActivity::paintPopup() {
  // Never immediately. Each paint costs a whole-panel refresh, and a burst of
  // presses should cost one -- see the comment on popupRepaintDueMs_. servicePendingPaints() draws the settled result,
  // and it also waits out a compose: the popup draws over the map, so a frame in flight would paint straight over it.
  popupRepaintDueMs_ = millis() + kPopupRepaintSettleMs;
}

bool MapActivity::frameInFlight() const {
  // Two different states, and a partial paint from the main task has to stand
  // aside for both: work requested and not yet started -- a frame, or a panel
  // push from queueWindow() -- and work the render task is doing right now.
  // The queues are emptied at the top of render(), so they cannot answer the
  // second one -- RenderLock::peek() does, the same non-blocking test
  // EpubReaderActivity uses to decide whether its background build may touch
  // the panel this tick (EpubReaderActivity.cpp:334).
  bool pending;
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  pending = pendingFrame_ != FrameRequest::None || panelWindowCount_ != 0 || panelFullPending_;
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  return pending || RenderLock::peek();
}

bool MapActivity::composeInFlight() const {
  bool pending;
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  pending = pendingFrame_ != FrameRequest::None;
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  return pending || composing_.load();
}

bool MapActivity::queueWindow(int x, int y, int w, int h, PowerTelemetry::WindowSite site) {
  if (!renderer.canDisplayWindow(x, y, w, h)) return false;
  checkOnLoopTask("panel window");
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  if (!panelFullPending_) {
    if (panelWindowCount_ < kMaxPanelWindows) {
      panelWindows_[panelWindowCount_++] = PanelWindow{static_cast<int16_t>(x), static_cast<int16_t>(y),
                                                       static_cast<int16_t>(w), static_cast<int16_t>(h), site};
    } else {
      // The framebuffer is right everywhere, so one whole-panel refresh shows
      // all of it. Losing a window instead would leave part of a paint off the
      // glass until the next full frame.
      panelFullPending_ = true;
      panelWindowCount_ = 0;
    }
  }
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  // Deferred, like requestFrame(): delivered at the tail of this loop
  // iteration, which is what keeps every frameInFlight() gate race-free.
  requestUpdate();
  return true;
}

void MapActivity::queueFullRefresh() {
  checkOnLoopTask("full refresh");
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  panelFullPending_ = true;
  panelWindowCount_ = 0;
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  requestUpdate();
}

void MapActivity::pushQueuedPanel() {
  PanelWindow windows[kMaxPanelWindows];
  uint8_t count;
  bool full;
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  count = panelWindowCount_;
  full = panelFullPending_;
  for (uint8_t i = 0; i < count; ++i) windows[i] = panelWindows_[i];
  panelWindowCount_ = 0;
  panelFullPending_ = false;
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);

  // More than one window from one paint goes out as one full refresh. On an
  // X4 Pro the first window's displayFinish() re-syncs the controller's OLD
  // plane from the WHOLE framebuffer, so every later window in the batch diffs
  // the new picture against itself and drives nothing. Seen on glass
  // 2026-12-14: closing the map menu queued the dialog and the hint band, the
  // framebuffer held the map's hints and the panel kept the menu's
  // (docs/activity-manager.md, "One painter, one push"). A painter stands aside
  // while anything is queued, so a batch is always one paint, and one FAST
  // refresh (489 ms there) is cheaper than the two windows (457 + 445 ms).
  if (full || count > 1) {
    renderer.displayBuffer(HalDisplay::FAST_REFRESH);
    return;
  }
  for (uint8_t i = 0; i < count; ++i) {
    const PanelWindow& win = windows[i];
    // The heap again, here and now. Ssd1677Driver allocates the window's buffer
    // inside displayBufferWindow(), and a refused allocation there aborts the
    // device (2026-08-17, bad_alloc -> terminate). The caller checked
    // windowRefreshAffordable() on the main task, but the push runs later, on
    // this task, and a BLE map transfer can take the margin in between. A full
    // refresh allocates nothing per window.
    if (!windowRefreshAffordable(win.w, win.h)) {
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      return;
    }
    // canDisplayWindow() said yes on the main task and the geometry has not
    // changed since, so a refusal here is a bug, not a state.
    if (!renderer.displayBufferWindow(win.x, win.y, win.w, win.h, win.site)) {
      LOG_ERR(kLogTag, "queued window refused: %d,%d %dx%d -- full refresh", win.x, win.y, win.w, win.h);
      renderer.displayBuffer(HalDisplay::FAST_REFRESH);
      return;
    }
  }
}

void MapActivity::render(RenderLock&&) {
  FrameRequest kind;
  int32_t latE7;
  int32_t lonE7;
  uint8_t headingStep;
  uint8_t seq;
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  kind = pendingFrame_;
  latE7 = pendingFrameLatE7_;
  lonE7 = pendingFrameLonE7_;
  headingStep = pendingFrameHeading_;
  seq = pendingFrameSeq_;
  pendingFrame_ = FrameRequest::None;
  if (kind != FrameRequest::None) composing_.store(true);
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);

  // Pushes before the compose, never after it. Everything queued was painted
  // before any frame was asked for (a gated painter stands aside once one is),
  // and the busy badge in particular is the rider's sign that the frame now
  // being composed has started -- pushed after, it would arrive with the frame.
  pushQueuedPanel();

  switch (kind) {
    case FrameRequest::Current:
      composeCurrent();
      break;
    case FrameRequest::Viewport:
      composeViewport(latE7, lonE7, headingStep, seq);
      break;
    case FrameRequest::Waiting:
      composeWaiting();
      break;
    case FrameRequest::LoadingTiles:
      composeLoadingTiles();
      break;
    case FrameRequest::RouteOverview:
      composeRouteOverview();
      break;
    case FrameRequest::None:
      // Somebody else asked every screen to repaint -- main.cpp's touch-lock
      // toggle does exactly that. The map answers that one from loop() by
      // comparing drawnTouchMode_, so there is no frame to paint here.
      break;
  }

  // The notice and the popup are deliberately NOT drawn here. Both are main-task
  // objects: OptionPopup rebuilds its layout cache and owns vectors that
  // handleInput() can replace on the main task mid-draw, and pinNoticePatch_ is a
  // unique_ptr the main task's own clearPinNotice() resets. Drawing either from
  // this task is a cross-task write to a container, which is a heap bug rather
  // than a torn pixel. servicePendingPaints() paints them on the next main-task
  // tick instead, which is still after this frame and still on top of it.
  composing_.store(false);
  if (kind != FrameRequest::None) {
    // The map moved onto this task with the stack that task already had (8,192
    // bytes, ActivityManager::begin()). The label pass's ~3.8 KB working set is
    // NOT on it -- MapLabelScratch is heap-allocated in onEnter() precisely so it
    // is not a local (MapLabels.h) -- but the compose chain is deep and that
    // budget is the one thing this change could break silently, so every frame
    // says how close it came. ESP-IDF's high-water mark is in bytes, not words.
    // An overflow here is a panic, not a glitch.
    LOG_DBG(kLogTag, "frame composed on the render task, stack free %u bytes",
            static_cast<unsigned>(uxTaskGetStackHighWaterMark(nullptr)));
  }
}

void MapActivity::composeWaiting() {
  kickFullClock();
  dropChromeSnapshots();
  // Same reason as renderViewport(): whatever asked for this frame asked for the
  // ordinary map, not the overview.
  overviewShown_ = false;
  // No position, so no nearest town. Set by the last map frame, and a map frame
  // can come before the first fix since the name search (showFoundPlace()).
  nearestPlaces_ = {};
  renderer.clearScreen();
  // Drawn even here: this screen is exactly where a rider most wants to know
  // whether the phone is even connected, and before this the BLE bars did not
  // exist until the first fix landed -- so a phone that never paired and one
  // that paired fine looked identical. Same reasoning as renderViewport()'s
  // unconditional call (docs/map-header-status.md).
  drawHeaderStatus();
  // Names the source that is actually being waited on. Before 2026-09-03 this
  // always said "Waiting for BLE position" -- including on a ride where the fix
  // was coming from the receiver and no phone was involved, which is wrong text
  // rather than a wrong dot. Named T-589 by the ride's own write-up
  // (../../../docs/gnss.md, "What a hardware pass has to check"); that id is not
  // in the parent repo's TODO.md, so the doc is the citation, not a task file.
  const char* waitingText = tr(STR_MAP_WAITING_BLE);
#ifdef FREEINK_CAP_GNSS
  if (!bleInUse_) waitingText = tr(STR_MAP_WAITING_GNSS);
#endif
  renderer.drawText(UI_10_FONT_ID, 8, mapContentTop() + 8, bleStartFailed_ ? tr(STR_MAP_BLE_START_FAILED) : waitingText,
                    true);
  const auto labels = mappedInput.mapLabels(tr(STR_EXIT), tr(STR_MAP_OPTIONS), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  drawZoomSideHints();
  renderer.displayBuffer(pendingEntryCleanRefresh_ ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  pendingEntryCleanRefresh_ = false;
  busyShown_ = false;  // this frame painted over the badge
  // No map and no marker on this frame: there is nothing for a fix to move
  // inside, so the next one draws a real viewport (applyFix()).
  viewportDrawn_ = false;
  // The header row is on the panel now, so updateHeaderStatus()'s windowed
  // repaint should keep it live while the rider waits -- same as
  // renderViewport()'s unconditional drawHeaderStatus() does.
  headerRowDrawn_ = true;
  markerPatchValid_ = false;
}

void MapActivity::composeLoadingTiles() {
  kickFullClock();
  dropChromeSnapshots();
  // Same centred logo layout as BootActivity/SleepActivity, not a top-left
  // status line: this is the same kind of "device is busy, wait" screen they
  // are, and should look like one rather than like debug text.
  const auto pageWidth = renderer.getScreenWidth();
  const auto pageHeight = renderer.getScreenHeight();

  renderer.clearScreen();
  // "Safe explorink" -- a pun on the brand name, so it stays untranslated on
  // purpose (like the coordinates on the location sleep screen): the joke
  // only lands in English, and a fallback in the other 30 languages would
  // just be this same string anyway.
  constexpr int kLogoTop = -60;         // logo is 120px, centred on pageHeight / 2
  constexpr int kPunToLogoMargin = 20;  // minimum requested gap between the two
  const int punLineHeight = renderer.getLineHeight(UI_12_FONT_ID);
  renderer.drawCenteredText(UI_12_FONT_ID, pageHeight / 2 + kLogoTop - kPunToLogoMargin - punLineHeight,
                            "Safe explorink", true, EpdFontFamily::BOLD);
  renderer.drawImage(Logo120, (pageWidth - 120) / 2, (pageHeight - 120) / 2, 120, 120);
  renderer.drawCenteredText(UI_10_FONT_ID, pageHeight / 2 + 70, tr(STR_MAP_LOADING_TILES), true, EpdFontFamily::BOLD);
  // The rung, because "reading tiles" alone does not say how long this will
  // take and the rung is what decides it (docs/optimization/01-render-pipeline.md
  // has the per-rung times).
  char line[48];
  snprintf(line, sizeof(line), "z%u  %.0f m/px", MapViewport::kZoomLadder[zoomStep()].z,
           MapViewport::kZoomLadder[zoomStep()].mpp);
  renderer.drawCenteredText(SMALL_FONT_ID, pageHeight / 2 + 95, line);
  const auto labels = mappedInput.mapLabels(tr(STR_EXIT), tr(STR_MAP_OPTIONS), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  drawZoomSideHints();
  renderer.displayBuffer(HalDisplay::FAST_REFRESH);
  // Deliberately does not touch viewportDrawn_ or markerPatchValid_: the
  // viewport reset that follows sets both from its own frame, and claiming a
  // marker patch for this text screen would let a fix restore it over the map.
  busyShown_ = false;  // this frame painted over the badge
}

void MapActivity::composeCurrent() {
  kickFullClock();
  // Observe has a frame to draw even with no fix: the place the name search went
  // to is in the same triple below.
  if (!hasReceivedAny_ && screenMode_ != MapScreenMode::Observe) {
    composeWaiting();
    return;
  }
  // Read as one, because requestFrame() writes the triple as one under this
  // spinlock: a preemption between two bare loads here would compose around a
  // latitude from one fix and a longitude from the next, a place that never
  // existed.
  //
  // The spinlock covers that writer, not every writer. applyFix()'s hold
  // branches and seedFromPersistedFix() set the same fields bare -- safe only
  // because they run on the main task with no frame in flight, which is the same
  // invariant requestFrame() checks rather than a second guarantee.
  int32_t latE7;
  int32_t lonE7;
  uint8_t heading;
  uint8_t seq;
  taskENTER_CRITICAL(&mapFrameRequestSpinlock);
  latE7 = lastLatE7_;
  lonE7 = lastLonE7_;
  heading = lastHeading_;
  seq = lastDrawnSeq_;
  taskEXIT_CRITICAL(&mapFrameRequestSpinlock);
  composeViewport(latE7, lonE7, heading, seq);
}

MarkerMetrics MapActivity::markerMetrics() const {
  // The rung's own scale, then the style's percentage on top: the rung says
  // how much room the marker may take at this zoom, the style says how much
  // this MODE wants it to take at all (MapStyle::markerScalePct).
  return markerMetricsFor(MapViewport::zoomStepAt(zoomStep()).markerScale8,
                          mapStyleFor(mode_, zoomStep()).markerScalePct);
}

void MapActivity::markerRect(int cx, int cy, int& x, int& y, int& w, int& h) const {
  // The box the marker on the panel was drawn with, not the box the current
  // rung would draw: a rung change re-anchors (stepZoom -> renderCurrent), but
  // reading the live rung here would size an erase against a marker painted at
  // another scale if that order ever changed, and the failure would be a
  // smeared ring nobody could trace back.
  const int box = markerBoxDrawn_ > 0 ? markerBoxDrawn_ : markerMetrics().box;
  w = box;
  h = box;
  x = cx - box / 2;
  y = cy - box / 2;
}

bool MapActivity::saveMarkerPatch(int cx, int cy) {
  if (!markerPatch_) return false;
  int x, y, w, h;
  markerRect(cx, cy, x, y, w, h);
  return renderer.readFramebufferRegion(x, y, w, h, markerPatch_.get(), markerPatchCapacity_) != 0;
}

void MapActivity::drawSleepMarker() {
  // Three conditions, and NOT viewportDrawn_ -- which is the wrong flag and cost
  // a hardware pass to learn (2026-08-19, "sleep marker skipped (viewport=0
  // patch=1)" with a perfectly good map and marker on the glass). It means "a
  // live viewport a fix can move a marker inside": renderViewport() sets it to
  // `!showingPersistedFix_`, so a frame drawn from the persisted fix -- what every
  // map session shows with no phone connected -- leaves it false.
  //
  // markerPatchValid_ is the flag that answers the real question. It is set right
  // after markerDrawnX_/Y_ are recorded and the marker is painted
  // (renderViewport(), moveMarker()), so it means exactly "a marker is on the
  // panel at markerDrawnX_/Y_ and this patch erases it". renderWaiting() and
  // renderLoadingTiles(), the two marker-less frames, clear it.
  //
  // Observe is its own case: renderViewport() sets the patch but deliberately
  // draws NO marker there, because the anchor is a pan target the rider chose and
  // a marker glyph on it would claim to be a fix. Drawing a sleep marker on it
  // would make exactly that claim.
  if (!markerPatchValid_ || !markerPatch_ || markerBoxDrawn_ <= 0 || screenMode_ == MapScreenMode::Observe) {
    LOG_DBG(kLogTag, "sleep marker skipped (patch=%d box=%d observe=%d)", (int)markerPatchValid_, (int)markerBoxDrawn_,
            (int)(screenMode_ == MapScreenMode::Observe));
    return;
  }

  int x, y, w, h;
  markerRect(markerDrawnX_, markerDrawnY_, x, y, w, h);
  // Same erase moveMarker() does, and for the same reason.
  renderer.writeFramebufferRegion(x, y, w, h, markerPatch_.get());

  const int cx = markerDrawnX_;
  const int cy = markerDrawnY_;
  const int haloRadius = kSleepMarkerRing / 2 + kSleepMarkerHalo;
  renderer.fillRoundedRect(cx - haloRadius, cy - haloRadius, haloRadius * 2, haloRadius * 2, haloRadius, Color::White);
  const int radius = kSleepMarkerRing / 2;
  renderer.drawRoundedRect(cx - radius, cy - radius, kSleepMarkerRing, kSleepMarkerRing, kSleepMarkerRingWidth, radius,
                           true);
  renderer.fillRoundedRect(cx - kSleepMarkerDot / 2, cy - kSleepMarkerDot / 2, kSleepMarkerDot, kSleepMarkerDot,
                           kSleepMarkerDot / 2, Color::Black);

  // The box refreshed is the *live* marker's, which is larger than the sleep one
  // and concentric with it, so one window covers both the erase and the new
  // shape. Costs 500 ms, the same as any windowed refresh whatever its area
  // (MapMarkerMetrics.h) -- and the sleep screen's moon is a second one, so the
  // way into sleep is two windowed refreshes rather than the whole-panel HALF it
  // used to be.
  if (!renderer.displayBufferWindow(x, y, w, h, PowerTelemetry::WindowSite::Marker)) {
    LOG_ERR(kLogTag, "sleep marker window refused at %d,%d %dx%d", x, y, w, h);
  }
  // The patch describes the background under a marker that is no longer there.
  // Nothing in this activity runs again, but a stale-valid patch is not a thing
  // to leave set.
  markerPatchValid_ = false;
}

void MapActivity::drawObserveFixMarker() {
  // Observe without a fix: the return anchor is still 0,0 and marks nobody.
  if (!hasReceivedAny_) return;
  // observeReturnLatE7_/Lon_ is "where the rider actually is" while Observe
  // is active (see the field comment, MapActivity.h) -- lastLatE7_/Lon_ is
  // the pan target here, which is what renderViewport()'s Observe guard on
  // drawPositionMarker() is protecting against being mistaken for a fix.
  // Projecting the real fix separately and drawing the sleep glyph on it
  // makes no such claim: it says "this is where you were", same as the
  // sleep screen.
  double mercX, mercY;
  MapProjection::lonLatToMerc(static_cast<double>(observeReturnLatE7_) / 1e7,
                              static_cast<double>(observeReturnLonE7_) / 1e7, mercX, mercY);
  int32_t sx, sy;
  proj_.projectMercWide(mercX, mercY, sx, sy);

  // No patch, no erase: unlike drawSleepMarker() this is not replacing a
  // marker already on the panel, it is the first and only thing drawn at
  // this pixel this frame, and the marker goes on last (see the comment
  // above renderViewport()'s own drawPositionMarker() call) so there is
  // nothing under it yet to save.
  const int haloRadius = kSleepMarkerRing / 2 + kSleepMarkerHalo;
  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  if (sx < -haloRadius || sy < -haloRadius || sx > screenW + haloRadius || sy > screenH + haloRadius) {
    // Panned far enough that the real fix is off this frame. Same as today:
    // no glyph, no off-screen arrow -- that is a separate feature.
    return;
  }

  const int cx = static_cast<int>(sx);
  const int cy = static_cast<int>(sy);
  renderer.fillRoundedRect(cx - haloRadius, cy - haloRadius, haloRadius * 2, haloRadius * 2, haloRadius, Color::White);
  const int radius = kSleepMarkerRing / 2;
  renderer.drawRoundedRect(cx - radius, cy - radius, kSleepMarkerRing, kSleepMarkerRing, kSleepMarkerRingWidth, radius,
                           true);
  renderer.fillRoundedRect(cx - kSleepMarkerDot / 2, cy - kSleepMarkerDot / 2, kSleepMarkerDot, kSleepMarkerDot,
                           kSleepMarkerDot / 2, Color::Black);
}

void MapActivity::moveMarker(int16_t sx, int16_t sy, uint8_t headingStep) {
  // Backstop. applyFix() already holds a fix that arrives mid-frame and re-applies
  // it when the panel is idle, so this should not be reachable from there any
  // more -- but a future caller reaching moveMarker() during a compose would tear
  // the frame it is drawing, and a silent tear is worse than a skipped move.
  if (frameInFlight()) {
    LOG_DBG(kLogTag, "marker move skipped: a frame is being composed");
    return;
  }
  // A rung change re-anchors (stepZoom -> renderCurrent), so the marker on the
  // panel is always the current rung's size when a fix arrives here. If that
  // order ever changes, the erase below would restore a box of the wrong size
  // and leave a ring behind, so check rather than trust: a full redraw is the
  // correct answer and costs what a rung change costs anyway.
  if (markerBoxDrawn_ > 0 && markerBoxDrawn_ != static_cast<int16_t>(markerMetrics().box)) {
    LOG_DBG(kLogTag, "marker box %d -> %d without a re-anchor -- full redraw", (int)markerBoxDrawn_,
            (int)markerMetrics().box);
    renderCurrent();
    return;
  }
  int oldX, oldY, oldW, oldH;
  markerRect(markerDrawnX_, markerDrawnY_, oldX, oldY, oldW, oldH);
  // Erase: the map, compass, readout and hints under the marker exist nowhere
  // but this patch (single-buffer mode has no shadow copy of the frame), which
  // is why applyFix() re-anchors instead of coming here when it is not valid.
  renderer.writeFramebufferRegion(oldX, oldY, oldW, oldH, markerPatch_.get());

  // Save the new spot *after* the restore, so an overlapping move saves real
  // background rather than the marker it is about to erase.
  markerPatchValid_ = saveMarkerPatch(sx, sy);
  if (!markerPatchValid_) {
    // The frame now has no marker on it at all. Draw a full one rather than
    // refresh a marker-less picture.
    LOG_ERR(kLogTag, "marker patch save failed at %d,%d -- falling back to a full redraw", (int)sx, (int)sy);
    renderCurrent();
    return;
  }

  // Relative to the frame's heading, not the raw fix: the map is track-up, so
  // "up" on this frame means anchorHeading_ (MapActivity.h).
  drawPositionMarker(sx, sy, MapFollow::relativeHeadingStep(headingStep, anchorHeading_), mode_, markerStyle());

  int newX, newY, newW, newH;
  markerRect(sx, sy, newX, newY, newW, newH);

  // **One window over both boxes, always.** Measured on the X4 2026-08-05: a
  // windowed refresh takes the same 500 ms as a whole-panel one, whatever its
  // area -- the waveform is a fixed cost and the window only narrows what it
  // touches (62 moves over a replayed ride, every refresh 500 ms, identical to
  // the 26 full-frame refreshes in the same run; docs/map-follow.md). So the
  // thing to minimise is the *number* of refreshes, not their area: splitting a
  // far-apart pair into two windows would double both the latency and the panel
  // current for no gain.
  //
  // The union is taken over the two rectangles as they are, not over one box
  // size twice: the marker's box is per rung now (MarkerMetrics::box), and the
  // old and new boxes are the same size only because a rung change re-anchors
  // instead of coming through here.
  const int unionX = newX < oldX ? newX : oldX;
  const int unionY = newY < oldY ? newY : oldY;
  const int oldRight = oldX + oldW, newRight = newX + newW;
  const int oldBottom = oldY + oldH, newBottom = newY + newH;
  const int unionW = (newRight > oldRight ? newRight : oldRight) - unionX;
  const int unionH = (newBottom > oldBottom ? newBottom : oldBottom) - unionY;
  // The union of two far-apart boxes can be the whole panel -- the marker jumps
  // corner to corner after a re-anchor, which `Nearby -> View on map` does on
  // purpose. Unbounded, that is a 48,000-byte allocation inside the driver and
  // an abort() on this build (see windowRefreshAffordable()).
  const bool shown = windowRefreshAffordable(unionW, unionH) &&
                     queueWindow(unionX, unionY, unionW, unionH, PowerTelemetry::WindowSite::Marker);
  if (!shown) {
    // The framebuffer is already correct, so a full refresh shows the right
    // picture; only the cheap path was unavailable.
    LOG_ERR(kLogTag, "marker window rejected (%d,%d -> %d,%d) -- full refresh", (int)markerDrawnX_, (int)markerDrawnY_,
            (int)sx, (int)sy);
    queueFullRefresh();
    partialMoves_ = 0;
  } else {
    ++partialMoves_;
  }
  fixYieldPending_ = true;

  markerDrawnX_ = sx;
  markerDrawnY_ = sy;
  // busyShown_ is deliberately left alone. It latches "the badge is on the
  // panel", and it still is -- a marker move repaints nothing else. Clearing it
  // would only make the next press redraw and re-refresh a badge that is already
  // there. Whatever redraw the badge was announcing clears it (renderViewport()).
  LOG_DBG(kLogTag, "marker move to %d,%d (h%u rel %u), %u/%u before a clean frame", (int)sx, (int)sy,
          (unsigned)headingStep, (unsigned)MapFollow::relativeHeadingStep(headingStep, anchorHeading_),
          (unsigned)partialMoves_, (unsigned)partialMoveBudget());
}

#ifdef FREEINK_CAP_GNSS
// GNSS as a third applyFix() caller, and that is the whole integration. Position
// is already transport-agnostic from the moment it enters applyFix(): the follow
// decision, the persisted-fix banner, the marker move and the save are all on
// the far side of it, so a new source adds a reader and nothing else. No
// interface, no base class -- there is one function and now three callers of it.
//
// main.cpp's loop() is what drains the UART (gnss.poll(), every iteration). This
// only ever reads the parsed result, so it is cheap enough to call every loop
// and it cannot lose a sentence by being late.
// The map's side of the heading decision: hand the fix's speed and course to
// MapGnssHeading, which owns the arithmetic and the thresholds, and keep the
// state it carries between fixes. Split out for the same reason MapFollow is --
// it is testable on the host and a second client has to reproduce it.
uint8_t MapActivity::gnssHeadingStep(const GnssFix& fix) {
  return MapGnssHeading::stepFor(fix.speedKmh, fix.courseDegrees, gnssHeadingState_);
}

// What the header row says about the receiver, in three states the rider can
// tell apart at 14 px: not running, running with no solution, running with one.
//
// Deliberately NOT derived from whether a fix has ever been seen. GnssFix::valid
// latches true on the first solution and stays true (Gnss.h), so a receiver that
// has lost the sky would keep claiming a fix -- which is the one lie a "where am
// I" device must not tell. quality is what says the solution is current, and 6
// (dead reckoning, no satellites) is excluded here for the same reason
// pollGnssFix() refuses to draw a position from it.
MapActivity::GnssHeaderState MapActivity::gnssHeaderState() const {
  // bleInUse_ rather than the setting: a session the rider sent to the phone on
  // the acquisition screen must not draw a receiver glyph, even with the setting
  // on and a host-owned receiver running next to it.
  if (bleInUse_ || !gnss.running()) return GnssHeaderState::Off;
  const GnssFix& fix = gnss.fix();
  if (!fix.valid || fix.quality == 0 || fix.quality == 6) return GnssHeaderState::Seeking;
  return GnssHeaderState::Fixed;
}

void MapActivity::pollGnssFix() {
  // One position source per session (bleInUse_), so a BLE session ignores the
  // receiver even when something else has it running -- otherwise a rider who
  // chose the phone would get a dot from whichever source spoke last.
  if (bleInUse_) return;
  if (!gnss.running()) return;

  const GnssFix& fix = gnss.fix();
  // valid latches true on the first solution and stays true, so it says "has
  // ever had a fix" and not "has one now" (Gnss.h). quality is what says the
  // receiver still has satellites: 0 is no fix, and 6 is dead reckoning with
  // nothing behind it, which must not move a map that claims to show where the
  // rider is. Nothing has seen this receiver emit 6.
  if (!fix.valid) return;
  if (fix.quality == 0 || fix.quality == 6) return;

  // **The receiver's own confidence, into the marker.** MapFixTrust was built
  // as the seam both sources hang off, but only the metre-speaking ones were
  // wired to it -- the BLE packet and the console. A GNSS session left the ring
  // showing whatever a previous BLE session had latched, which is to say
  // nothing about the receiver. posTrustForHdop() is that missing half.
  trust_.pos = MapFixTrust::posTrustForHdop(fix.hdop, fix.satsUsed, trustState_);
  // `trust_.dir` goes back to Unstated rather than being computed. MapFixTrust
  // says outright that there is no degrees-to-state mapping and that a
  // receiver's course would have to come from whether it is moving, not from a
  // figure -- and nobody has written that mapping. Unstated draws the glyph this
  // screen has always drawn, which is honest; inventing a rule here would put a
  // second, unreviewed opinion next to the one that file exists to hold.
  //
  // **Assigned, not left alone.** It used to be left, which was correct while
  // nothing else ever wrote it. seedFromPersistedFix() now sets Unknown, so a
  // session that opened on the card's fix would otherwise never draw a heading
  // again once the receiver started working.
  trust_.dir = MapFixTrust::Dir::Unstated;

  // **One gate, and it only catches a fix that contradicts itself.**
  //
  // There were two. The other refused a fix whose HDOP was hopeless, and it is
  // gone on the maintainer's call, 2026-09-06: with the ring now able to say
  // "this position is loose", refusing the fix is the worse answer. A marker
  // that quietly stops moving cannot be told from a device standing still,
  // while a marker that moves with a broken ring says exactly what it knows.
  // **Informing beats withholding wherever the fix is merely imprecise.**
  //
  // What no ring can rescue is a fix that disagrees with itself. A fix carries
  // a position and, separately, a Doppler speed. Where the position jumped
  // implies a speed too, and on a sound fix the two roughly agree -- on a bus
  // as much as on foot, which is why they are compared to each other and never
  // to a ceiling. An earlier version did cap speed per ride mode and the
  // maintainer killed it on the spot: a hiker gets on a bus, and the walk this
  // came from had two metro rides in it.
  //
  // Multipath moves the position without moving the Doppler, so the two
  // diverge and say so. Measured against the three worst jumps of the walk of
  // 2026-09-05: 85 m in 1 s implies 306 km/h while the receiver reported 76.8,
  // a factor of four -- refused. 89 m in 5 s implies 64 against a reported 58,
  // and 79 m in 5 s implies 57 against 69; those agree with themselves, so they
  // stand, because the rider may genuinely have been on a bus and this code
  // cannot know they were not.
  {
    bool inconsistent = false;
    const uint32_t nowMs = millis();
    if (haveGnssAcceptedFix_) {
      const uint32_t dtMs = nowMs - lastAcceptedFixMs_;
      // Under a second there is no useful denominator, and over a minute the
      // rider may have been underground -- a metro ride is a gap, not a jump.
      if (dtMs >= 1000 && dtMs <= 60000) {
        const double dLat = (fix.latitude - lastAcceptedLat_) * 111320.0;
        const double dLon = (fix.longitude - lastAcceptedLon_) * 111320.0 * cos(fix.latitude * M_PI / 180.0);
        const double metres = sqrt(dLat * dLat + dLon * dLon);
        const double impliedKmh = metres / (dtMs / 1000.0) * 3.6;
        // Both conditions, not either: a slow rider whose Doppler reads zero
        // would otherwise trip this on every step. Only a large absolute jump
        // that also outruns the reported speed several times over is a glitch.
        inconsistent = impliedKmh > 40.0 && impliedKmh > fix.speedKmh * 3.0 + 20.0;
        if (inconsistent) {
          LOG_DBG(kLogTag, "gnss fix disagrees with itself: %.0f m in %lu ms implies %.0f km/h, receiver says %.1f",
                  metres, static_cast<unsigned long>(dtMs), impliedKmh, static_cast<double>(fix.speedKmh));
        }
      }
    }

    if (inconsistent) {
      // **Never refuse forever.** A receiver settling into a bad state would
      // otherwise freeze the marker, and after a short run the next fix is
      // taken whatever it says -- the ring will have already said it is loose.
      if (++gnssRejectedRun_ <= kGnssMaxRejectedRun) {
        LOG_DBG(kLogTag, "gnss fix refused: hdop %.1f, speed %.1f km/h, sats %u, run %u", static_cast<double>(fix.hdop),
                static_cast<double>(fix.speedKmh), static_cast<unsigned>(fix.satsUsed),
                static_cast<unsigned>(gnssRejectedRun_));
        return;
      }
      LOG_INF(kLogTag, "gnss: %u fixes refused in a row, taking this one anyway",
              static_cast<unsigned>(gnssRejectedRun_));
    }
    gnssRejectedRun_ = 0;
    lastAcceptedLat_ = fix.latitude;
    lastAcceptedLon_ = fix.longitude;
    lastAcceptedFixMs_ = nowMs;
    haveGnssAcceptedFix_ = true;
  }

  // Which sample this is. The driver's "something changed" answer is poll()'s
  // return value and main.cpp already consumed it, so the change instant stands
  // in for a sequence number: it is constant between changes and moves on every
  // one of them.
  const uint32_t changedMs = millis() - gnss.fixAgeMs();
  if (haveGnssFixMs_ && changedMs == lastGnssFixMs_) return;
  lastGnssFixMs_ = changedMs;
  haveGnssFixMs_ = true;

  // Decimal degrees as double into 1e-7 degrees as int32. The widest value this
  // has to carry is a longitude of 180, which is 1.8e9 and inside int32's
  // 2.147e9 -- so the cast cannot overflow for any position on Earth.
  const int32_t latE7 = static_cast<int32_t>(llround(fix.latitude * 1e7));
  const int32_t lonE7 = static_cast<int32_t>(llround(fix.longitude * 1e7));

  // Heading comes from the receiver's course through gnssHeadingStep(), which
  // holds the last one while the rider is too slow for a course to mean
  // anything. It was hardcoded to 0 until 2026-09-01, and the ride that found
  // that is worth keeping: the marker followed the rider correctly and its
  // arrow pointed north the whole way, because a wrong heading and a missing
  // one look identical on the panel.
  const uint8_t headingStep = gnssHeadingStep(fix);

  hasReceivedAny_ = true;
  showingPersistedFix_ = false;
  gnssSeq_++;
  // course and moving are logged next to the step they produced: a heading that
  // looks wrong on the panel is answered by this line and not by a rebuild.
  LOG_DBG(kLogTag,
          "gnss fix: seq %u, quality %u, sats %u, hdop %.1f, speed %.1f km/h, course %.1f, moving %d, heading %u, age "
          "%lu ms",
          static_cast<unsigned>(gnssSeq_), static_cast<unsigned>(fix.quality), static_cast<unsigned>(fix.satsUsed),
          static_cast<double>(fix.hdop), static_cast<double>(fix.speedKmh), static_cast<double>(fix.courseDegrees),
          gnssHeadingState_.moving ? 1 : 0, static_cast<unsigned>(headingStep),
          static_cast<unsigned long>(gnss.fixAgeMs()));
  // Before applyFix(), not after: applyFix() can spend seconds rendering, and a
  // row is worth having even if the frame that fix would have drawn never
  // finishes.
#ifdef FREEINK_CAP_GNSS
  GnssLog::record(fix, gnssHeadingState_.moving, headingStep);
#endif
  applyFix(latE7, lonE7, headingStep, gnssSeq_);
  // Same debounced save the BLE fix arms, for the same reason: the card must
  // not be written once per fix, and the map still has to have somewhere to
  // open next time.
  armSave();
}
#endif

void MapActivity::applyFix(int32_t latE7, int32_t lonE7, uint8_t headingStep, uint8_t seq) {
  if (frameInFlight()) {
    // The follow decision is taken against proj_, markerDrawnX_/Y_ and
    // anchorHeading_, every one of which the compose is rewriting right now, and
    // a decision taken against half a reset is a marker stamped somewhere the
    // rider is not. Hold the fix whole; serviceDeferredInput() re-applies it
    // once the panel is idle. Holding rather than dropping matters at the end of
    // a leg: a parked phone stops advancing `seq`, so a fix skipped here would
    // otherwise be the last word (loop()'s BLE branch).
    hasPendingFix_ = true;
    pendingFixLatE7_ = latE7;
    pendingFixLonE7_ = lonE7;
    pendingFixHeading_ = headingStep;
    pendingFixSeq_ = seq;
    return;
  }
  updateManualHeadingCapture(headingStep);
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  // The rider's own row in the black box, before every early return below: a fix
  // that Observe mode holds back from the frame is still where the rider was,
  // and that is the whole point of the file. Off by default and rate-limited
  // inside logSelf().
  //
  // No speed: this path carries a coordinate and a heading, and inventing a
  // number for the column would be worse than leaving it empty.
  group_.logSelf(latE7, lonE7, MapGroup::utcNowOrZero(), headingStep, true, 0, false, GroupFixSource::Ble, millis());
#endif
  // Before every early return below: a fix held back because Observe mode or the
  // route overview owns the frame is still a fresh fix, and a pin saved while one
  // of those is up is saved at it (riderLatE7()).
  lastFixMs_ = millis();
  if (screenMode_ == MapScreenMode::Observe) {
    // A rider looking around must not have the frame snatched away from under
    // them by the next fix -- same reasoning as overviewShown_ below, just
    // recorded into observeReturnLatE7_ etc. rather than lastLatE7_/
    // lastLonE7_: those are what panBy() is repointing at the pan target, and
    // clobbering them here would make "Follow mode" render around the wrong
    // spot at the end of a pan.
    observeReturnLatE7_ = latE7;
    observeReturnLonE7_ = lonE7;
    observeReturnHeading_ = headingStep;
    observeReturnSeq_ = seq;
    LOG_DBG(kLogTag, "fix held: observation mode is up");
    return;
  }

  if (overviewShown_) {
    // The rider asked for the whole route and is still looking at it. A fix
    // arrives every five seconds, so redrawing here would snatch the overview
    // away before it could be read -- and cost a full refresh to do it. Record
    // it; the button that leaves the overview renders around this.
    lastLatE7_ = latE7;
    lastLonE7_ = lonE7;
    lastHeading_ = headingStep;
    lastDrawnSeq_ = seq;
    LOG_DBG(kLogTag, "fix held: route overview is up");
    return;
  }

  // No followable frame: the waiting banner, the persisted-fix banner, or a
  // patch that never got saved. All three need the whole picture rebuilt.
  if (!viewportDrawn_ || !markerPatchValid_ || !source_) {
    renderViewport(latE7, lonE7, headingStep, seq);
    return;
  }

  double mercX = 0.0, mercY = 0.0;
  MapProjection::lonLatToMerc(static_cast<double>(latE7) / 1e7, static_cast<double>(lonE7) / 1e7, mercX, mercY);
  int16_t fixX = 0, fixY = 0;
  // Through the projection the frame on the panel was drawn with -- deliberately
  // not a fresh one. The question being asked is "where does this fix fall in
  // the picture already on screen".
  proj_.projectMerc(mercX, mercY, fixX, fixY);

  MapFollow::Request request;
  request.fixX = fixX;
  request.fixY = fixY;
  request.drawnX = markerDrawnX_;
  request.drawnY = markerDrawnY_;
  request.screenWidth = static_cast<int16_t>(renderer.getScreenWidth());
  request.screenHeight = static_cast<int16_t>(renderer.getScreenHeight());
  request.anchorHeadingStep = anchorHeading_;
  request.fixHeadingStep = headingStep;
  request.partialMoves = partialMoves_;
  // With a route loaded the frame is the route's and a heading change is not a
  // reason to redraw it, so the budget is the only thing left that can interrupt
  // a leg -- and it gets the bigger one (docs/route-navigation.md). North-up
  // rotation and a frozen Manual heading are the same situation: the frame's
  // "up" does not track the fix, so a heading drift is not a reason to
  // ReAnchor either (frameOrientationLocked()).
  request.routeHoldsFrame = frameOrientationLocked();
  request.partialMoveBudget = partialMoveBudget();
  // Both off the rung on the panel, not off MapFollow's fallback constants:
  // what a pixel is worth in ground metres, and how big the marker is, are the
  // two things that change down the ladder (MapViewport::ZoomStep::minMovePx,
  // MarkerMetrics::ring).
  // The marker on the panel against what this fix would draw. Compared here
  // rather than inside decide(), which is pure arithmetic and has no business
  // knowing what a MarkerStyle is.
  request.markerStyleChanged = markerStyle() != markerStyleDrawn_;
  request.minMovePx = static_cast<int16_t>(MapViewport::zoomStepAt(zoomStep()).minMovePx);
  request.keepInMarginPx = static_cast<int16_t>(markerMetrics().ring + MapFollow::kKeepInSlackPx);

  // The reason comes out of decide() rather than being worked out here: with two
  // checks able to fire on one fix, only the ladder itself knows which one did
  // (MapFollow::Reason). The line text is formatted there too, so this log and
  // the host console in test/map_window print the same bytes.
  MapFollow::Reason reason = MapFollow::Reason::None;
  const MapFollow::Action action = MapFollow::decide(request, reason);
  char decisionLog[160];
  MapFollow::formatDecisionLog(request, action, reason, seq, decisionLog, sizeof(decisionLog));

  switch (action) {
    case MapFollow::Action::Skip:
      // The panel is not touched. The fix is still the newest one, so a later
      // ladder step re-anchors around it and not around the stale one.
      lastLatE7_ = latE7;
      lastLonE7_ = lonE7;
      lastHeading_ = headingStep;
      LOG_DBG(kLogTag, "%s", decisionLog);
      return;
    case MapFollow::Action::MoveMarker:
      lastLatE7_ = latE7;
      lastLonE7_ = lonE7;
      lastHeading_ = headingStep;
      // moveMarker() logs the same line itself, from the state after the move.
      moveMarker(fixX, fixY, headingStep);
      return;
    case MapFollow::Action::ReAnchor:
      LOG_DBG(kLogTag, "%s", decisionLog);
      renderViewport(latE7, lonE7, headingStep, seq);
      return;
  }
}

void MapActivity::composeRouteOverview() {
  kickFullClock();
  dropChromeSnapshots();
  if (!source_ || !route_) {
    composeWaiting();
    return;
  }

  const uint32_t startMs = millis();
  const int screenWidth = renderer.getScreenWidth();
  const int screenHeight = renderer.getScreenHeight();

  MapRouteFit::Result fit;
  if (!route_->computeFit(screenWidth, screenHeight, fit)) {
    // The point array read short, so there is no honest frame to draw around a
    // fragment of a route. Fall back to the ordinary map rather than showing an
    // overview of half a route.
    LOG_ERR(kLogTag, "route fit failed, falling back to the follow map");
    overviewShown_ = false;
    if (hasReceivedAny_) {
      composeCurrent();
    } else {
      composeWaiting();
    }
    return;
  }

  // The fit's answer is the frame the rest of this route is ridden with, not
  // just the frame being drawn now -- docs/route-navigation.md, "The decision".
  // Both halves of it are kept:
  //
  // - **The heading**, so every later reset draws the route the same way up
  //   instead of re-orienting to the rider.
  // - **The rung**, because the fit picked the one this route fits on, and the
  //   first fix arriving used to throw that away and re-render at whatever was
  //   persisted from the last ride. Measured on the panel: an overview at 3 m/px
  //   became 1 m/px on the next fix, one bend of a pass on screen. The rider can
  //   still step the ladder afterwards; that is an instruction, this is a default.
  routeFrameHeading_ = fit.heading;
  routeFrameHeadingValid_ = true;
  if (fit.zoomStep < MapViewport::kZoomStepCount) {
    // The whole route is the picture now, a place's own rung has no say in it.
    placeZoomStep_ = kNoPlaceStep;
    zoomStep_[static_cast<uint8_t>(mode_)] = fit.zoomStep;
    publishLadders();
  }

  // The anchor is the screen centre, not the marker ladder's rung: an overview
  // has no rider position in it, so there is no look-ahead to reserve
  // (MapRouteFit.h).
  const int16_t anchorX = static_cast<int16_t>(screenWidth / 2);
  const int16_t anchorY = static_cast<int16_t>(screenHeight / 2);
  proj_.reset(fit.anchorLat, fit.anchorLon, anchorX, anchorY, fit.heading,
              MapViewport::mppMercFor(fit.zoomStep, fit.anchorLat));

  const uint8_t tileZ = MapViewport::kZoomLadder[fit.zoomStep].z;
  const MapViewport::TileRange range = MapViewport::tileRangeFor(proj_, tileZ, screenWidth, screenHeight);
  if (range.count() > MapViewport::kMaxTiles) {
    LOG_ERR(kLogTag, "overview tile range %u..%u x %u..%u = %u tiles, over the 3x3 worst case", range.col0, range.col1,
            range.row0, range.row1, range.count());
  }

  renderer.clearScreen();
  // The two reserved bands keep place labels clear of the button-hint row and
  // the side hints, both of which are drawn after the map and would cover a name
  // (GfxRendererCanvas). kScaleMarginBottom is the same clearance line the scale
  // bar and the busy badge already bottom out on.
  // Before any map data: the label placer and the POI marks ask the canvas what
  // this frame's furniture owns, and the canvas reads this register
  // (MapChrome.h).
  buildChromeRegister();
  GfxRendererCanvas canvas(renderer, mapContentTop(), kScaleMarginBottom, kSideHintReservedPx, &chrome_);

  MapViewState view;
  view.markerX = anchorX;
  view.markerY = anchorY;
  view.heading = static_cast<MapHeading>(fit.heading & 0x0F);
  // Same rule as the follow frame, from the rung the fit chose.
  view.zoomStep = static_cast<uint8_t>(fit.zoomStep);

  const uint32_t missing = drawMapLayers(range, canvas, view, nullptr, {}, &nearestPlaces_);
  // Pins on the overview too: "where is the car relative to this whole route" is
  // exactly the question the overview is for.
  drawPins();
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  drawGroup();
#endif
  // North still rotates with the frame -- the overview is drawn at the fit's
  // heading, not north-up, so the compass is the only thing that says which way
  // the picture is turned.
  drawCompass(fit.heading);
  drawHeaderStatus();
  drawHikeElevationLine();  // no-op outside Hike mode
  drawMapScale();

  if (SETTINGS.mapDebugInfo) {
    // This frame owns two of the window's rows and none of the follow
    // frame's, so it clears those rather than leaving the last fix's numbers
    // standing under a picture that has no marker in it at all.
    debug_.clear(debugFixSlot_);
    debug_.clear(debugRenderSlot_);
    debug_.clear(debugRouteRefusedSlot_);
    debug_.set(debugRouteNameSlot_, "%s", route_->name());
    // Says out loud when the ladder could not hold the whole route, because a
    // frame showing the middle of a route looks exactly like one showing all
    // of a shorter route.
    if (fit.fits) {
      debug_.set(debugRouteFitSlot_, "%lu pts  z%u %.0fm/px  h%u", static_cast<unsigned long>(route_->pointCount()),
                 static_cast<unsigned>(fit.zoomStep), MapViewport::kZoomLadder[fit.zoomStep].mpp,
                 static_cast<unsigned>(fit.heading));
    } else {
      debug_.set(debugRouteFitSlot_, "%lu pts  z%u  %s", static_cast<unsigned long>(route_->pointCount()),
                 static_cast<unsigned>(fit.zoomStep), tr(STR_MAP_ROUTE_PARTIAL));
    }
    layoutDebugOverlay();
    debug_.draw(renderer);
  }

  const auto labels = mappedInput.mapLabels(tr(STR_EXIT), tr(STR_MAP_OPTIONS), tr(STR_DIR_UP), tr(STR_DIR_DOWN));
  GUI.drawButtonHints(renderer, labels.btn1, labels.btn2, labels.btn3, labels.btn4);
  drawZoomSideHints();

  // No marker and no follow state. There is no fix in this frame, and a marker
  // at the screen centre would claim the rider is standing in the middle of
  // their own route. viewportDrawn_ stays false, so the next fix that arrives
  // after the rider leaves the overview does a full reset rather than trying to
  // move a marker that was never drawn.
  viewportDrawn_ = false;
  // drawHeaderStatus() above did draw a header row onto this frame, though --
  // the overview has the same link-status question as the follow map, and
  // gating on viewportDrawn_ here would freeze it for as long as the overview
  // is up, the same bug this flag exists to avoid elsewhere.
  headerRowDrawn_ = true;
  markerPatchValid_ = false;
  overviewShown_ = true;

  LOG_INF(kLogTag, "route overview: heading %u, zoom step %u, %lu tiles, %lu missing, %lu ms, %s",
          static_cast<unsigned>(fit.heading), static_cast<unsigned>(fit.zoomStep),
          static_cast<unsigned long>(source_->tilesOpened()), static_cast<unsigned long>(source_->tilesUnavailable()),
          static_cast<unsigned long>(millis() - startMs), fit.fits ? "whole route" : "too long for the ladder");
  (void)missing;

  renderer.displayBuffer(pendingEntryCleanRefresh_ ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  pendingEntryCleanRefresh_ = false;
  busyShown_ = false;
}

uint32_t MapActivity::drawMapLayers(const MapViewport::TileRange& range, IMapCanvas& canvas, const MapViewState& view,
                                    MapRenderTiming* timing, MapLayerBits knownBadLayers,
                                    MapNearestPlaces* nearestOut) {
  // The style for this frame's travel mode and zoom rung. Every rule in
  // data/mapstyle.json was already resolved at build time, so this is one array
  // lookup (MapStyleTable.h). It has to come before the tile config: the reject
  // margin and the class filter are both read off it.
  const MapStyle& style = mapStyleFor(mode_, view.zoomStep);

  MapTileSource::Config config;
  config.rootDir = kTileRoot;
  config.z = range.z;
  config.col0 = range.col0;
  config.row0 = range.row0;
  config.col1 = range.col1;
  config.row1 = range.row1;
  // The mode filter. Same tiles, same bytes off the card, different classes
  // drawn -- never a different tile set (docs/map-data-spec.md, "Mode is a
  // render-time filter").
  // The rung is in the filter too since 2026-08-25: a class the style hides at
  // this rung is not read past its header, instead of being read, projected and
  // then drawn at width 0.
  config.classMask = modeMasks_.forMode(mode_, view.zoomStep);
  // The screen test: geometry whose bbox cannot reach the panel is dropped in
  // the source, before its points are projected (MapTileSource::Config). The
  // margin comes off the compiled style, so a wider road in mapstyle.json
  // widens it with no code change.
  config.screenWidth = static_cast<int16_t>(renderer.getScreenWidth());
  config.screenHeight = static_cast<int16_t>(renderer.getScreenHeight());
  config.rejectMarginPx = mapStyleMaxStrokePx(style);
  // Card time, so a slow frame can be split into "the card was slow" and "the
  // arithmetic was slow" -- the two have entirely different fixes.
  config.nowUs = &cardClockUs;
  // Layers a previous attempt at this same frame found corrupt. Empty on the
  // first attempt (MapTileSource::Config::knownBadLayers).
  config.knownBadLayers = knownBadLayers;
  source_->begin(config);

  // `style` is the compiled data/mapstyle.json resolved for this mode and rung
  // (MapStyleDefaults.h, generated by scripts/gen_mapstyle.py). Nothing
  // overrides it at runtime; the device reads no style file off the card.
  //
  // The route rides along as a second source, re-read from the card on every
  // reset and never held in RAM (IMapRouteSource.h). nullptr when the rider
  // skipped the picker, and then the route pass costs nothing at all.
  //
  // Place names ride along on the same walk. `labels_` is allocated once, in
  // onEnter(), and is null when the style draws no labels -- in which case
  // MapRenderer skips the whole pass rather than allocating anything here
  // (MapLabels.h).
  // The POI marks, and only the categories the rider turned on: `Nearby -> Show
  // on map` is a temporary view, so it filters this walk and never the style
  // (MapPointSource::Config::categoryMask). With no layer on, the source is not
  // even handed over and no shard is opened.
  //
  // The `Nearby` mask gates the SAFETY half only. A landmark is drawn because
  // the style for this mode draws landmarks -- tourist and hike do, ride does
  // not -- and never because the rider asked to see nearby points. The two
  // used to share one gate, so a rider with every Nearby row off got no
  // castles either (maintainer, 2026-10-27).
  IMapPointSource* pointSource = nullptr;
  const bool styleDrawsLandmarks = style.pointsLandmarkEnabled;
  if (points_ && pointsEnabled() && (nearbyCategoryMask_ != 0 || styleDrawsLandmarks)) {
    MapPointSource::Config pointConfig;
    pointConfig.rootDir = kTileRoot;
    // The point layer is its own grid, so it gets its own range off the same
    // projection -- z10 shards, not the base LOD's tiles.
    const MapViewport::TileRange shards =
        MapViewport::tileRangeFor(proj_, MapPointShards::kShardZoom, static_cast<int>(renderer.getScreenWidth()),
                                  static_cast<int>(renderer.getScreenHeight()));
    pointConfig.range.col0 = shards.col0;
    pointConfig.range.row0 = shards.row0;
    pointConfig.range.col1 = shards.col1;
    pointConfig.range.row1 = shards.row1;
    pointConfig.safetyCategoryMask = nearbyCategoryMask_;
    // Not a UI toggle: which landmarks draw is the style's rank cutoff
    // (pointLandmarkRankMax), applied at draw time.
    pointConfig.landmarkCategoryMask = 0xFFFFu;
    pointConfig.kindMask = MapPointMarks::kindMaskFor(style);
    // A name costs a seek and a read per point, so it is fetched only when
    // the style actually draws landmark names.
    pointConfig.wantNames = style.pointLabelPx > 0 && labels_ != nullptr;
    pointConfig.screenWidth = static_cast<int16_t>(renderer.getScreenWidth());
    pointConfig.screenHeight = static_cast<int16_t>(renderer.getScreenHeight());
    // A mark is drawn centred on its point, so the margin is the mark's own
    // reach and not the widest stroke in the style.
    pointConfig.rejectMarginPx = MapPointMarks::reachPx(style);
    points_->begin(pointConfig);
    pointSource = points_.get();
  }

  MapRenderer::render(canvas, *source_, view, style, route_.get(), timing, nearestOut, labels_.get(), pointSource);

  // Hatch after the geometry, because which tiles are missing is only known
  // once the source has tried to open them, and asking up front would cost a
  // third read of every tile in the range. A missing tile's own area carries
  // no geometry -- tiles do not overlap -- so the only thing hatch can cover
  // is the marker, which goes back on top afterwards.
  const uint32_t missing = source_->unavailableMask();
  if (missing != 0) {
    // Tiles worth asking a phone for: hatched here, and not already refused by
    // the supplier. Counted in the same pass that hatches them -- the loop
    // already has each tile's real (z, col, row) in hand, and a second walk to
    // work out the same thing would be a second walk for nothing.
    // Collected, not recorded: MISSING_TILES is a lock-free std::vector the main
    // task erases from and serialises on ordinary loop ticks, and those ticks now
    // run while this frame is being composed. recordHatchedTiles() does the
    // recording from loop(), once the panel is idle (MapActivity.h).
    hatchedThisFrameCount_ = 0;
    for (uint32_t index = 0; index < range.count() && index < 32; ++index) {
      if ((missing & (1u << index)) == 0) continue;
      const uint32_t col = range.colAt(index);
      const uint32_t row = range.rowAt(index);
      MapHatch::drawTile(canvas, proj_, range.z, col, row);
      if (hatchedThisFrameCount_ < MapViewport::kMaxTiles) {
        hatchedThisFrame_[hatchedThisFrameCount_++] = HatchedTile{range.z, col, row};
      }
    }
    // No marker restore here: the caller draws the marker after this returns, so
    // the hatch cannot bury it. Drawing the style's puck here as well would only
    // leave it peeking out from under a smaller mode marker.
  }
  return missing;
}

void MapActivity::recordHatchedTiles() {
  // The held tiles first: they are what the freshness round asks about, and
  // maybeCheckTileFreshness() reads that store two calls later in the same tick.
  for (uint8_t i = 0; i < heldThisFrameCount_; ++i) {
    const HeldTile& tile = heldThisFrame_[i];
    g_heldTiles.record(tile.z, tile.col, tile.row, tile.contentId);
  }
  heldThisFrameCount_ = 0;
  if (diagonalChanged_) {
    diagonalChanged_ = false;
    // Up to 3 s of blocking wait inside, which is exactly why it is here and not
    // in the frame that decided the rung had changed.
    sendViewportDiagonalIfChanged();
  }
  if (hatchedThisFrameCount_ == 0) return;
  uint32_t fetchable = 0;
  const uint32_t now = millis();
  for (uint8_t i = 0; i < hatchedThisFrameCount_; ++i) {
    const HatchedTile& tile = hatchedThisFrame_[i];
    // Before record(), never after: record() adds the tile at count 1 with
    // refused false, so asking afterwards would count a tile the supplier
    // refused ten minutes ago as fresh and beg for it again.
    // Refusals expire on a per-tile schedule, so this is a question about now,
    // not a permanent verdict: a tile the CDN has built since the phone said
    // `skip` counts as fetchable again (MissingTilesStore, `refusals`).
    if (!MISSING_TILES.isRefused(tile.z, tile.col, tile.row, now)) ++fetchable;
    MISSING_TILES.record(tile.z, tile.col, tile.row);
  }
  hatchedThisFrameCount_ = 0;
  // Published, not acted on here: the ask goes out from maybeAutoSyncTiles(),
  // which is where the rate cap and the link state live.
  autoSyncWantCount_ = fetchable;
  // Arm only once: a re-hatch of tiles already on the list leaves isDirty()
  // false (MissingTilesStore's own account of a count-only change), and
  // re-arming on every one of those would mean a coverage gap the rider
  // sits in for ten minutes never actually saves. The first genuinely new
  // tile starts the clock; it is not pushed out further after that.
  if (MISSING_TILES.isDirty() && missingTilesSaveDueMs_ == 0) {
    missingTilesSaveDueMs_ = millis() + kMissingTilesSaveIntervalMs;
  }
}

uint8_t MapActivity::frameHeadingFor(uint8_t fixHeadingStep) const {
  if (routeHoldsFrame()) return routeFrameHeading_;
  if (SETTINGS.mapRotationMode == CrossPointSettings::MAP_ROTATION_NORTH_UP) return 0;
  if (SETTINGS.mapHeadingMode == CrossPointSettings::MAP_HEADING_MANUAL) return frozenManualHeading_;
  return fixHeadingStep;
}

void MapActivity::updateManualHeadingCapture(uint8_t fixHeadingStep) {
  if (SETTINGS.mapHeadingMode != CrossPointSettings::MAP_HEADING_MANUAL) {
    manualHeadingCaptured_ = false;
    return;
  }
  if (manualHeadingCaptured_) return;
  frozenManualHeading_ = fixHeadingStep;
  manualHeadingCaptured_ = true;
}

void MapActivity::composeViewport(int32_t latE7, int32_t lonE7, uint8_t headingStep, uint8_t seq) {
  // The one seam every heavy frame goes through. renderCurrent() is not
  // enough: applyFix()'s follow decision, the observation-mode return and the
  // console's goto all call this directly, and the first bench run of the
  // 80 MHz floor caught a 10.6 s viewport reset that had bypassed the
  // wrappers' guard entirely.
  kickFullClock();
  LOG_DBG(kLogTag, "renderViewport start: lat=%d lon=%d heading=%u seq=%u", (int)latE7, (int)lonE7,
          (unsigned)headingStep, (unsigned)seq);
  // Whatever got here -- a button, a console command, the menu's Refresh -- asked
  // for the ordinary map, so the overview is over.
  overviewShown_ = false;
  if (!source_) {
    composeWaiting();
    return;
  }

  // The anchor is remembered where the frame is *asked for*, not here
  // (renderViewport()). Written here, an older frame finishing after a newer fix
  // landed would put its own coordinates back and the next ladder step would
  // re-render around a position the rider had already left.

  const uint32_t startMs = millis();
  const uint32_t heapBefore = ESP.getFreeHeap();

  const double lat = static_cast<double>(latE7) / 1e7;
  const double lon = static_cast<double>(lonE7) / 1e7;

  const uint8_t tileZ = MapViewport::kZoomLadder[zoomStep()].z;
  const int16_t markerY = MapViewport::markerYForStep(markerStep());
  // Track-up: the fix's heading is "up" on this frame. That is what makes the
  // marker ladder mean look-ahead at all -- with the map pinned north-up, the
  // road ahead only lands in the space above the marker when the rider happens
  // to be heading north. It is also what decides which way the map looks for
  // the whole life of this frame: nothing rotates it again until the next
  // viewport reset, and the marker's own arrow is drawn relative to it
  // (docs/map-follow.md, "The heading decides the frame, once").
  //
  // Assumed track-up throughout the design (docs/roadmap.md's "Map rotation
  // model", firmware-implementation-plan.md's follow-up list) and confirmed
  // with the user 2026-08-05.
  //
  // **Track-up means the route, not the rider, once a route is loaded**
  // (docs/route-navigation.md, "The decision"). The rider's heading still
  // reaches the marker's arrow through relativeHeadingStep() below; what it no
  // longer does is turn the map. Without this a keep-in reset would quietly
  // re-orient to whatever the rider was doing at that moment, which is the
  // rotating map the frozen frame exists to stop.
  const uint8_t frameHeading = frameHeadingFor(headingStep);
  const int16_t markerX = MapViewport::anchorScreenX(renderer.getScreenWidth());
  proj_.reset(lat, lon, markerX, markerY, frameHeading, MapViewport::mppMercFor(zoomStep(), lat));

  const MapViewport::TileRange range =
      MapViewport::tileRangeFor(proj_, tileZ, renderer.getScreenWidth(), renderer.getScreenHeight());
  if (range.count() > MapViewport::kMaxTiles) {
    // A count above 3x3 is a bug in the range arithmetic, not a state.
    LOG_ERR(kLogTag, "tile range %u..%u x %u..%u = %u tiles, over the 3x3 worst case", range.col0, range.col1,
            range.row0, range.row1, range.count());
  }

  renderer.clearScreen();
  // The two reserved bands keep place labels clear of the button-hint row and
  // the side hints, both of which are drawn after the map and would cover a name
  // (GfxRendererCanvas). kScaleMarginBottom is the same clearance line the scale
  // bar and the busy badge already bottom out on.
  // Before any map data: the label placer and the POI marks ask the canvas what
  // this frame's furniture owns, and the canvas reads this register
  // (MapChrome.h).
  buildChromeRegister();
  GfxRendererCanvas canvas(renderer, mapContentTop(), kScaleMarginBottom, kSideHintReservedPx, &chrome_);

  MapViewState view;
  view.markerX = markerX;
  view.markerY = markerY;
  // The same heading proj_ was rotated by. MapRenderer draws direction glyphs
  // in raw screen direction (MapRenderer.cpp's kHeadingDir, not
  // rotation-aware), so anything but agreement here has the two disagreeing
  // about which way is up.
  view.heading = static_cast<MapHeading>(frameHeading & 0x0F);
  // Buildings are a rung decision (MapViewport::ZoomStep::buildings): only the
  // closest rung draws them, and on every other rung the layer is never opened.
  view.zoomStep = static_cast<uint8_t>(zoomStep());

  // Per-layer timing, so a slow reset can be attributed to a layer rather than
  // to the frame (docs/optimization/01-render-pipeline.md, step 1). Costs one
  // millis() call per layer and changes no pixel.
  MapRenderTiming timing;
  timing.nowMs = &renderClockMs;
  uint32_t missing = drawMapLayers(range, canvas, view, &timing, {}, &nearestPlaces_);

  // A layer's checksum is now folded out of the record stream, so corruption is
  // found *after* its records have been drawn (MapTileReader::layerCheck). When
  // that happens the framebuffer holds geometry decoded from bad bytes, and the
  // only way to take it back off is to draw the frame again without that layer.
  //
  // One retry, not a loop: the second attempt hatches every pair the first one
  // failed, and a card corrupting a *different* layer on the very next read is
  // not worth a third pass. Expected never to fire -- corruption is rare, which
  // is the whole reason the read was halved
  // (docs/optimization/02-tile-io.md).
  if (source_->corruptLayers() > 0) {
    const MapLayerBits bad = source_->failedLayerMask();
    // Four words since the bit set widened to 256 bits for 15 layer slots
    // (MapLayerBits.h). Printed high word first, so the string reads as one
    // number.
    LOG_ERR(kLogTag, "%lu corrupt layer(s) drawn (mask 0x%016llx%016llx%016llx%016llx) -- redrawing without them",
            static_cast<unsigned long>(source_->corruptLayers()), static_cast<unsigned long long>(bad.w[3]),
            static_cast<unsigned long long>(bad.w[2]), static_cast<unsigned long long>(bad.w[1]),
            static_cast<unsigned long long>(bad.w[0]));
    renderer.clearScreen();
    // The counts describe the finished frame, so they start again; the times do
    // not, because they describe work spent and both passes really were spent.
    // Without this the log reported *more* contour lines with a layer refused than
    // without it -- the two passes summed -- which reads as garbage being drawn
    // when the opposite happened.
    timing.contourLines = 0;
    timing.contourLabels = 0;
    missing = drawMapLayers(range, canvas, view, &timing, bad, &nearestPlaces_);
  }

  // The rider's own marks, over the map and under everything below: the marker,
  // the compass, the readout and the hints all still land on top of them.
  drawPins();
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  drawGroup();
#endif
  // And the POI the rider asked to look at, if any -- over the marks the
  // renderer drew, because the whole point of it is to be findable among them.
  drawViewedNearbyPoint();

  // Outside IMapCanvas: screen furniture, not map data, so it lands on top
  // regardless of what the hatch above covered. Rotated to this frame's
  // heading, which is the only heading it is ever correct for.
  // The frame's heading, not the fix's: the compass says which way the picture
  // is turned, and with a route holding the frame that is the route's direction.
  drawCompass(frameHeading);
  drawHeaderStatus();
  drawHikeElevationLine();  // no-op outside Hike mode
  drawMapScale();
  drawNoDataNotice(missing, range);

  // Does not count the marker or its patch save, both of which happen after the
  // readout is composed -- this is the tile-and-geometry cost, which is the one
  // worth watching.
  const uint32_t elapsedMs = millis() - startMs;
  const uint32_t heapAfter = ESP.getFreeHeap();

  // Debug readout, kept from the BLE checkpoint: the raw values driving the
  // marker, plus what the viewport reset actually cost. Off by default
  // (SETTINGS.mapDebugInfo) -- diagnostic text, not something a rider needs.
  if (SETTINGS.mapDebugInfo) {
    // The overview frame's two rows are not ours -- clear them, same reason
    // it clears these.
    debug_.clear(debugRouteNameSlot_);
    debug_.clear(debugRouteFitSlot_);
    debug_.set(debugFixSlot_, "%.5f %.5f h%u #%u", lat, lon, headingStep, seq);
    debug_.set(debugRenderSlot_, "%s z%u m%u %lut %luw %lums", mapRideModeName(mode_), zoomStep(), markerStep(),
               static_cast<unsigned long>(source_->tilesOpened()), static_cast<unsigned long>(source_->waysEmitted()),
               static_cast<unsigned long>(elapsedMs));
    if (routePath_[0] != '\0' && !route_) {
      // The rider picked a route and there is none on screen. The picker only
      // checks each file's header, so a route whose point array fails its own
      // crc gets this far -- and an empty map with no explanation reads as a
      // bug in the route feature rather than as a broken file.
      debug_.set(debugRouteRefusedSlot_, "%s", tr(STR_MAP_ROUTE_REFUSED));
    } else {
      debug_.clear(debugRouteRefusedSlot_);
    }

    // Enough to see that a file push happened and whether it landed. No new
    // screen and no refresh of its own here: this rides the redraw the map was
    // going to do anyway, because an e-ink refresh costs the better part of
    // two seconds and a byte counter is not worth one. Between frames it is
    // updateDebugOverlay() that decides whether the counter earned a window.
    char line[MapDebugOverlay::kMaxTextLen];
    transfer_.formatStatus(line, sizeof(line));
    if (line[0] != '\0') {
      debug_.set(debugTransferSlot_, "%s", line);
    } else {
      debug_.clear(debugTransferSlot_);
    }

    layoutDebugOverlay();
    debug_.draw(renderer);
  }

  LOG_DBG(kLogTag,
          "reset z%u col %u..%u row %u..%u: %lu tiles ok, %lu missing (mask 0x%lx), %lu ways, %lu filtered, "
          "%lu places, %lu bytes",
          range.z, range.col0, range.col1, range.row0, range.row1, static_cast<unsigned long>(source_->tilesOpened()),
          static_cast<unsigned long>(source_->tilesUnavailable()), static_cast<unsigned long>(missing),
          static_cast<unsigned long>(source_->waysEmitted()), static_cast<unsigned long>(source_->waysFiltered()),
          static_cast<unsigned long>(source_->placesEmitted()), static_cast<unsigned long>(source_->bytesRead()));
  // Where the frame went. `points` is every point handed to the projection this
  // frame, which is the render path's own unit of work; the per-layer times say
  // which layer spent it.
  LOG_DBG(kLogTag,
          "render %lu ms: landuse %lu, relief %lu, buildings %lu, water %lu, roads %lu, route %lu, places %lu, "
          "labels %lu; %lu contour lines, %lu heights; "
          "%lu points projected, %lu ways off screen, %lu ms in the card, %lu crc32 skipped, "
          "%lu cells skipped (%lu KB)",
          static_cast<unsigned long>(timing.landuseMs + timing.contoursMs + timing.buildingsMs + timing.waterMs +
                                     timing.roadsMs + timing.routeMs + timing.placesMs + timing.labelsMs),
          static_cast<unsigned long>(timing.landuseMs), static_cast<unsigned long>(timing.contoursMs),
          static_cast<unsigned long>(timing.buildingsMs), static_cast<unsigned long>(timing.waterMs),
          static_cast<unsigned long>(timing.roadsMs), static_cast<unsigned long>(timing.routeMs),
          static_cast<unsigned long>(timing.placesMs), static_cast<unsigned long>(timing.labelsMs),
          static_cast<unsigned long>(timing.contourLines), static_cast<unsigned long>(timing.contourLabels),
          static_cast<unsigned long>(source_->pointsProjected()), static_cast<unsigned long>(source_->waysOffScreen()),
          static_cast<unsigned long>(source_->ioUs() / 1000u), static_cast<unsigned long>(source_->crc32Skipped()),
          static_cast<unsigned long>(source_->cellsSkipped()),
          static_cast<unsigned long>(source_->bytesSkippedByIndex() / 1024u));
  LOG_DBG(kLogTag, "heap: %lu before tile load, %lu after, delta %ld; framebuffer ready in %lu ms",
          static_cast<unsigned long>(heapBefore), static_cast<unsigned long>(heapAfter),
          static_cast<long>(heapBefore) - static_cast<long>(heapAfter), static_cast<unsigned long>(elapsedMs));

  // Pushed so the console's `info` and `tiles` commands report this reset's
  // real numbers. Nothing polls MapTileSource for this; it is only ever
  // pushed here, right after a reset, which is the only moment the numbers
  // are current.
  MapTileRangeSnapshot rangeSnapshot;
  rangeSnapshot.valid = true;
  rangeSnapshot.z = range.z;
  rangeSnapshot.col0 = range.col0;
  rangeSnapshot.row0 = range.row0;
  rangeSnapshot.col1 = range.col1;
  rangeSnapshot.row1 = range.row1;
  rangeSnapshot.unavailableMask = missing;
  consoleState_.setTileRange(rangeSnapshot);
  // Kept for recheckHatchedTiles() to re-scan against the clock between
  // resets -- see the field comment (MapActivity.h).
  lastTileRange_ = rangeSnapshot;

  // The same walk, one field further: each tile's content identity, which the
  // header parse already put in RAM. This is the only moment on the device where
  // it is free, so the freshness check reads it off the render rather than
  // opening every tile again (docs/tile-freshness.md).
  // Recorded, not replaced. The store accumulates across resets and drains as
  // the phone answers, so a rider who pans across a city can have all of it
  // checked rather than only the last screenful (HeldTilesStore).
  // Collected for the main task, like the hatched list above and for the same
  // reason: g_heldTiles is read on ordinary loop ticks and record() rewrites
  // entries in place. Reset here, so one frame's list is one frame's list.
  heldThisFrameCount_ = 0;
  for (uint32_t index = 0; index < range.count(); ++index) {
    // A tile that did not open has no content to compare, and saying it is
    // held at content 0 would have the phone report it stale forever. It is
    // already on the missing path, which is where it belongs.
    if ((missing & (1u << index)) != 0) continue;
    if (heldThisFrameCount_ < MapViewport::kMaxTiles) {
      heldThisFrame_[heldThisFrameCount_++] =
          HeldTile{range.z, range.colAt(index), range.rowAt(index), source_->contentIdAt(index)};
    }
  }
  consoleState_.setRenderStats(source_->tilesOpened(), source_->tilesUnavailable(), source_->waysEmitted(),
                               source_->bytesRead(), source_->waysFiltered());
  consoleState_.setZoomInfo(zoomStep(), range.z, MapViewport::kZoomLadder[zoomStep()].mpp);
  // Flagged, never sent from here: the send is a BLE indication that blocks up to
  // 3 s waiting for the phone's confirm, and this task holds the RenderLock.
  // loop() sends it on the next idle tick (servicePendingSends()).
  diagonalChanged_ = true;

  // Snapshot what the chrome is about to cover, before it covers it. That is
  // what lets a later lock/unlock swap the boxes for the padlock with two small
  // window refreshes instead of re-rendering the map -- tiles off the card and
  // a full-panel refresh for a change that touches two strips of chrome.
  //
  // The band is taken at chromeBandHeight(), the tallest chrome any mode draws,
  // NOT at the current mode's height: the boxes are taller than the padlock
  // strip, so a snapshot sized for the padlock would leave a sliver of stale box
  // pixels above it, and e-ink holds that indefinitely.
  //
  // **Only on a board with a digitizer.** The swap exists for one event: the
  // touch lock going on or off, which trades the hint boxes for the padlock.
  // Both halves of that need a panel -- TouchPolicy::locked() and
  // lockIndicator() are `panelPresent() && ...`, and hintsVisible() is
  // unconditionally true without one -- so on an X3 or an X4 the chrome the
  // snapshot protects cannot change, and swapChrome() would restore a picture
  // identical to what is already on the glass.
  //
  // It is not a free convenience there. Measured on an X3 (ESP32-C3) 2026-09-12:
  // these two buffers are 8,448 bytes, the front band 5 x 528 and the side band
  // 11 x 528 after the 90-degree rotation, and they are held for as long as the
  // map screen is up. With the two heap block headers that is the whole 8,456 B
  // of free heap the device-branch promotion cost that board (T-2002,
  // docs/map-memory.md). The C3 has no PSRAM and was down to a 12.9 kB boot
  // floor; the S3 boards, which do have PSRAM and also have the touch this
  // guards on, keep the optimisation.
  if (TouchPolicy::panelPresent()) {
    const int chromeBand = UITheme::getInstance().chromeBandHeight();
    captureRegion(chromeFront_,
                  Rect{0, renderer.getScreenHeight() - chromeBand, renderer.getScreenWidth(), chromeBand});
    // The footprints, not sideButtonHintsRect(): that one is empty while the
    // panel is locked, so a frame composed under the lock (a zoom, a menu close,
    // a new fix) stored no side snapshot. Unlocking then drew the boxes into the
    // framebuffer and refreshed only the front band -- the boxes were in
    // CMD:SCREENSHOT and missing on the glass. Reproduced in the simulator with
    // CROSSPOINT_SIM_PANEL_WINDOWS=1, 2026-12-05 (docs/touch-modes.md, "The side
    // snapshot is taken in every mode, locked or not").
    Rect sideRects[2];
    chromeSideCount_ = static_cast<uint8_t>(GUI.sideButtonHintsFootprints(renderer, sideRects));
    for (uint8_t i = 0; i < 2; ++i) {
      if (i < chromeSideCount_) {
        captureRegion(chromeSide_[i], sideRects[i]);
      } else {
        chromeSide_[i].bits.reset();
      }
    }
  }

  // Composited last, over the map's own bottom-edge pixels rather than into
  // reserved space -- same idea as the debug window at the top of the screen
  // (MapDebugOverlay): the map fills the whole viewport, there is no margin
  // set aside for chrome, so UI text overlays whatever tiles were there.
  drawMapButtonHints();

  // The marker goes on **last**, and its patch is taken immediately before it.
  // Everything the marker can sit over -- map, hatch, compass, readout, button
  // hints -- is already in the framebuffer, so the patch holds the real
  // background and restoring it later erases the marker with nothing left
  // behind. Draw it any earlier and a marker low on the screen would come back
  // with the hints painted through it.
  anchorHeading_ = frameHeading;
  markerDrawnX_ = view.markerX;
  markerDrawnY_ = markerY;
  partialMoves_ = 0;
  markerPatchValid_ = saveMarkerPatch(markerDrawnX_, markerDrawnY_);
  if (!markerPatchValid_) {
    // Follow is off until the next reset gets one; every fix redraws in full.
    // Correct picture, expensive picture.
    LOG_ERR(kLogTag, "marker patch unavailable -- fixes will redraw in full");
  }
  // Not in Observe: the anchor here is a pan target the rider chose to look
  // at, not a GPS fix, and a marker glyph on it would claim otherwise.
  // Relative heading 0: this frame is drawn track-up for this very fix, so the
  // arrow points straight up by construction.
  if (screenMode_ != MapScreenMode::Observe) {
    drawPositionMarker(markerDrawnX_, markerDrawnY_, 0, mode_, markerStyle());
  } else {
    // The anchor still gets no marker (see above), but the rider's real last
    // fix does, in the sleep style -- same shape, same "this is where you
    // were, not where you're looking" meaning. Was previously not drawn at
    // all here, which made Observe look like the fix had been lost.
    drawObserveFixMarker();
  }

  // The persisted-fix frame carries a banner only a full redraw can clear, so it
  // is deliberately not followable (applyFix()).
  viewportDrawn_ = !showingPersistedFix_;
  // drawHeaderStatus() above ran unconditionally, persisted fix or not -- the
  // header row is on the panel either way, so its own repaint gate does not
  // follow showingPersistedFix_ the way viewportDrawn_ does.
  headerRowDrawn_ = true;

  // Timed above, deliberately: the gate is how long the framebuffer takes to
  // be ready, not how long the panel takes to show it.
  renderer.displayBuffer(pendingEntryCleanRefresh_ ? HalDisplay::HALF_REFRESH : HalDisplay::FAST_REFRESH);
  pendingEntryCleanRefresh_ = false;
  busyShown_ = false;  // this frame painted over the badge
}

#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS

// --- group markers (../../../docs/group-markers.md) ----------------------------

namespace {

// Where a short ASCII string's **ink** starts and ends, relative to the pen
// position, in pixels.
//
// `getTextWidth()` is the advance width, which counts both side bearings. A mark
// centred on it is centred on the pen run and not on what the eye sees, and the
// two differ by whatever the first and last glyph's bearings differ by: `JKL`
// carries a wide trailing bearing on `L` and sat visibly left inside the pin
// head, while `RF` did not (reported on the panel 2026-09-16).
//
// False when the font or either end glyph is missing, in which case the caller
// falls back to the advance width.
bool groupAcrInkBounds(const GfxRenderer& renderer, int fontId, const char* acr, int advance, int& left, int& right) {
  if (acr == nullptr || acr[0] == '\0') return false;
  const auto& fonts = renderer.getFontMap();
  const auto it = fonts.find(fontId);
  if (it == fonts.end()) return false;

  const size_t len = strlen(acr);
  const EpdGlyph* first = it->second.getGlyph(static_cast<uint32_t>(acr[0]));
  const EpdGlyph* last = it->second.getGlyph(static_cast<uint32_t>(acr[len - 1]));
  if (first == nullptr || last == nullptr) return false;

  // advanceX is 12.4 fixed point (EpdFontData.h), so >> 4 is its whole pixels.
  const int lastAdvance = static_cast<int>(last->advanceX) >> 4;
  const int trailing = lastAdvance - (last->left + last->width);
  left = first->left;
  right = advance - trailing;
  return right > left;
}

}  // namespace

GroupVisibility MapActivity::groupSlotVisibility(size_t slot) const {
  const GroupFix& fix = group_.store().at(slot);
  const GroupFixAge age = groupFixAge(fix, MapGroup::utcNowOrZero(), millis());
  // Settings are in minutes, because that is the unit a rider thinks in; the
  // rules are in seconds, because that is what an age is measured in.
  return groupFixVisibility(age, static_cast<uint32_t>(SETTINGS.mapGroupStaleMin) * 60u,
                            static_cast<uint32_t>(SETTINGS.mapGroupHideMin) * 60u);
}

void MapActivity::fillGroupBodyDither(int x, int y) const {
  // The body bitmap is 1bpp MSB-first with bit 0 = ink (pins_shape.h), so each
  // row is a handful of runs. Filling those runs rather than the bounding box is
  // what keeps the grey inside the balloon.
  const PinShapeFrame& frame = kPinShapeFrames[0];
  const int stride = (frame.w + 7) / 8;
  for (int row = 0; row < frame.h; ++row) {
    const uint8_t* bits = kPinShapeBody0Bits + row * stride;
    int runStart = -1;
    for (int col = 0; col <= frame.w; ++col) {
      const bool ink = col < frame.w && ((bits[col >> 3] >> (7 - (col & 7))) & 1) == 0;
      if (ink && runStart < 0) {
        runStart = col;
      } else if (!ink && runStart >= 0) {
        renderer.fillRectDither(x + runStart, y + row, col - runStart, 1, Color::LightGray);
        runStart = -1;
      }
    }
  }
}

void MapActivity::drawGroupBalloon(int tipX, int tipY, const char* acr, bool stale) {
  // The same baked shape a pin uses, point-down only: a member's marker never
  // rotates, because rotation already means "the thing is off that way" for pins
  // and there are no off-screen group markers yet.
  const PinShapeFrame& frame = kPinShapeFrames[0];
  const int x = tipX - frame.tipX;
  const int y = tipY - frame.tipY;

  // White silhouette plus its halo first, so neither the map nor a road line
  // shows through -- the same first pass drawPinBalloon() makes.
  renderer.drawMono1bpp(frame.mask, x, y, frame.w, frame.h, false);

  // **A current member is a solid black balloon with white initials; a stale one
  // is the same balloon in grey with black ones.** Filling the whole body rather
  // than a disc inside the head was the maintainer's call, 2026-09-16: a black
  // circle in a white balloon reads as a pin with a dot in it, and the thing
  // that has to be obvious at a glance is person-versus-place.
  //
  // **Grey, not hollow**, is the second half of that call. A hollow marker is a
  // different *shape* of thing, and a rider reads that as a different kind of
  // mark rather than as the same person an hour older; fading is what everyone
  // already reads as "older". Grey on this panel is a dither
  // (docs/eink-grayscale.md), so it is painted row by row inside the silhouette
  // -- a rectangle of dither would spill past the shape.
  if (stale) {
    fillGroupBodyDither(x, y);
    renderer.drawMono1bpp(frame.ink, x, y, frame.w, frame.h, true);
  } else {
    renderer.drawMono1bpp(kPinShapeBody0Bits, x, y, frame.w, frame.h, true);
  }

  // The head circle's own centre, which is not `headX`/`headY`: those carry the
  // generator's --glyph-dy, the downward nudge that makes a baked Lucide glyph
  // read right inside the head. Letters have their own metrics and want the
  // circle itself -- drawn at headY they sat visibly low (simulator,
  // 2026-09-16). kPinShapeHead0* is that centre, measured by the generator off
  // the upright silhouette and emitted for exactly this.
  const int cx = x + kPinShapeHead0X;
  const int cy = y + kPinShapeHead0Y;

  // Letters in the head, as large as they fit. A **filled** balloon carries a
  // bigger face than a glyph-in-a-hollow-head could: white on solid black needs
  // no clearance from the outline, only room inside the head, so the ladder
  // starts at UI_12 and steps down only when the acronym would spill past the
  // head's own width (maintainer's call on the panel, 2026-09-16).
  //
  // How wide the letters may be: the head disc's chord at the height the
  // capitals actually occupy, not its diameter. A word is a band through the
  // middle of the circle and the circle is narrower there, which is why a
  // three-letter acronym sized against the diameter sat on the edge both sides
  // (simulator, 2026-09-16).
  //
  // Measured against the **outer** radius, not the clear one a baked glyph uses:
  // this marker is filled, so outline and fill are the same ink and a letter
  // only has to stay inside the silhouette.
  //
  // Cap height is not exposed by the renderer, so it is taken as the usual ~0.72
  // of the ascender. One pixel of margin either side keeps a wide letter off the
  // edge.
  const auto usableWidth = [this](int candidate) {
    const int cap = (renderer.getTextHeight(candidate) * 18) / 25;
    const int half = cap / 2;
    const int chordHalfSquared = kPinShapeHeadOuterRadius * kPinShapeHeadOuterRadius - half * half;
    if (chordHalfSquared <= 0) return 0;
    int chordHalf = 1;
    while ((chordHalf + 1) * (chordHalf + 1) <= chordHalfSquared) ++chordHalf;
    return chordHalf * 2 - 2;
  };

  static constexpr int kAcrFonts[] = {UI_12_FONT_ID, UI_10_FONT_ID, SMALL_FONT_ID, MAP_SMALL_FONT_ID};
  int fontId = kAcrFonts[sizeof(kAcrFonts) / sizeof(kAcrFonts[0]) - 1];
  // Measured on the ink, not on the advance: the fit question is whether the
  // letters touch the outline, and the advance counts side bearings that draw
  // nothing.
  int inkLeft = 0;
  int inkRight = renderer.getTextWidth(fontId, acr);
  for (const int candidate : kAcrFonts) {
    const int advance = renderer.getTextWidth(candidate, acr);
    int left = 0;
    int right = advance;
    if (!groupAcrInkBounds(renderer, candidate, acr, advance, left, right)) {
      left = 0;
      right = advance;
    }
    if (right - left <= usableWidth(candidate)) {
      fontId = candidate;
      inkLeft = left;
      inkRight = right;
      break;
    }
  }
  // Centred on the capitals, not on the line box. `drawText`'s y is the top of
  // the ascender box and the baseline is one ascender below it, so a line-box
  // centring hangs the letters low by the descender's half -- and an acronym is
  // uppercase and digits only, which never use the descender at all.
  //
  // Cap height is not exposed, so it is taken as the usual ~0.72 of the
  // ascender: ink centres at y + ascender - cap/2, and solving for ink at cy
  // gives y = cy - 0.64 * ascender.
  LOG_DBG(kLogTag, "acr '%s': font %d ink %d..%d (w %d, usable %d) at head %d,%d", acr, fontId, inkLeft, inkRight,
          inkRight - inkLeft, usableWidth(fontId), cx, cy);
  const int ascender = renderer.getTextHeight(fontId);
  // The pen goes where the *ink's* middle lands on the head's centre.
  renderer.drawText(fontId, cx - (inkLeft + inkRight) / 2, cy - (ascender * 16) / 25, acr, stale);
}

void MapActivity::serviceGroupAges(uint32_t now) {
  // The panel holds whatever was drawn last, so an age on it is only as fresh as
  // the last redraw -- and what makes the map redraw is a *fix*. A rider whose
  // phone has stopped talking, or whose group has gone quiet, would otherwise
  // read a frame saying everyone is current for as long as they look at it.
  //
  // So the ages are revisited on their own clock, at the step they are reported
  // in (kGroupAgeStepMinutes): a finer period would redraw for a number that has
  // not changed, and a coarser one would leave the panel lying for longer than
  // the number's own resolution.
  if (SETTINGS.mapGroupMarkers == 0) return;
  if (now - groupAgeCheckedMs_ < kGroupAgeRefreshMs) return;
  const uint32_t sinceLast = now - groupAgeCheckedMs_;
  groupAgeCheckedMs_ = now;

  // **Only redraw when what would be drawn has changed.** Every marker hidden,
  // or every age still inside the same five-minute step, means an identical
  // frame -- and a full refresh for an identical frame is a second of panel time
  // and a slice of the ghosting budget spent on nothing. A group that has gone
  // quiet costs one compare every five minutes and no refresh at all once the
  // last marker is past hiding.
  const uint32_t signature = groupAgeSignature();
  // Said out loud on every window, not only when it redraws: "nothing changed"
  // and "the check never ran" look identical on the panel, and telling them
  // apart took a device, a stopwatch and two wrong guesses (2026-09-16).
  LOG_DBG(kLogTag, "group: age check after %lu ms, signature %lu -> %lu", static_cast<unsigned long>(sinceLast),
          static_cast<unsigned long>(groupAgeSignature_), static_cast<unsigned long>(signature));
  if (signature == groupAgeSignature_) return;
  groupAgeSignature_ = signature;

  // Not armRedraw(): that one stamps the busy badge, which belongs to a press
  // the rider made. Nobody asked for this frame.
  redrawDueMs_ = now;
  LOG_DBG(kLogTag, "group: an age crossed a %u-minute step, redrawing", static_cast<unsigned>(kGroupAgeStepMinutes));
}

uint32_t MapActivity::groupAgeSignature() const {
  // What the next frame would say about every member, folded into one number:
  // the visibility and the reported age step, per slot. Cheap enough to run
  // every five minutes and exact enough that it changes if and only if some
  // marker would look different.
  const uint32_t nowUtc = MapGroup::utcNowOrZero();
  const uint32_t nowMs = millis();
  uint32_t signature = 2166136261u;
  for (size_t slot = 0; slot < GroupRoster::kSlotCount; ++slot) {
    const GroupMember& member = group_.roster().at(slot);
    const GroupFix& fix = group_.store().at(slot);
    if (!member.present || !member.enabled || !fix.present) continue;
    const GroupFixAge age = groupFixAge(fix, nowUtc, nowMs);
    const uint32_t step = age.known ? (age.seconds / 60) / kGroupAgeStepMinutes : 0;
    signature = (signature ^ static_cast<uint32_t>(slot)) * 16777619u;
    signature = (signature ^ static_cast<uint32_t>(groupSlotVisibility(slot))) * 16777619u;
    signature = (signature ^ step) * 16777619u;
  }
  return signature;
}

bool MapActivity::drawGroupLabel(int tipX, int tipY, const char* text, GroupLabelBoxes& taken) {
  // Under the point, centred on it. SMALL_FONT_ID for the same reason the pins'
  // edge markers use it: a distance readout is detail-view chrome, not a primary
  // label, and the heavier face overstated it on the panel.
  const int width = renderer.getTextWidth(SMALL_FONT_ID, text);
  const int height = renderer.getLineHeight(SMALL_FONT_ID);
  const PinShapeFrame& frame = kPinShapeFrames[0];

  // Four places to try, nearest first: under the point, above the head, then
  // either side of it. Two members a few hundred metres apart land their labels
  // on top of each other otherwise, and two numbers overprinted read as one
  // wrong number (the same failure the map's own place labels avoid,
  // MapLabels.h).
  const int headY = tipY - frame.tipY + kPinShapeHead0Y;
  const struct {
    int x;
    int y;
  } spots[] = {
      {tipX - width / 2, tipY + 2},
      {tipX - width / 2, tipY - frame.tipY - height - 2},
      {tipX + frame.w / 2 + 2, headY - height / 2},
      {tipX - frame.w / 2 - width - 2, headY - height / 2},
  };

  for (const auto& spot : spots) {
    if (spot.x < 0 || spot.y < 0) continue;
    if (spot.x + width > renderer.getScreenWidth() || spot.y + height > renderer.getScreenHeight()) continue;
    if (chrome_.hits(spot.x, spot.y, width, height)) continue;
    if (taken.hits(spot.x, spot.y, width, height)) continue;
    // White first, one pixel out in each direction, then the black text on top.
    // Without it the number lands straight on road lines and area dither and is
    // unreadable -- seen in the simulator, 2026-09-16. Four passes rather than
    // eight: the diagonals add ink and almost no legibility at this size, and
    // this runs inside a full render that is already a second long.
    renderer.drawText(SMALL_FONT_ID, spot.x - 1, spot.y, text, false);
    renderer.drawText(SMALL_FONT_ID, spot.x + 1, spot.y, text, false);
    renderer.drawText(SMALL_FONT_ID, spot.x, spot.y - 1, text, false);
    renderer.drawText(SMALL_FONT_ID, spot.x, spot.y + 1, text, false);
    renderer.drawText(SMALL_FONT_ID, spot.x, spot.y, text, true);
    taken.add(spot.x, spot.y, width, height);
    return true;
  }
  // Dropped rather than overprinted: the balloon already says who and where, and
  // the Group list has the number for whoever wants it.
  return false;
}

void MapActivity::drawGroup() {
  // One switch for the whole layer. Off means no marker and no reading of the
  // store -- a rider who does not ride in a group pays nothing for this.
  if (SETTINGS.mapGroupMarkers == 0) return;
  if (group_.groupCount() == 0) return;

  const int screenW = renderer.getScreenWidth();
  const int screenH = renderer.getScreenHeight();
  int drawn = 0;
  int tooOld = 0;
  int offPanel = 0;

  // From this rung out, a marker on the panel can still be kilometres away and
  // the distance stops being readable off the map itself: rung 2 is 6 m/px and
  // covers 2.9 x 4.8 km (docs/zoom-rungs.md). Closer in, the scale bar and the
  // map do the job and a number per member is clutter.
  static constexpr uint8_t kGroupDistanceFromRung = 2;
  const bool wantDistance = zoomStep() >= kGroupDistanceFromRung;

  // What a label may not cover: the balloons themselves, the labels already
  // placed, and the rider's own marker. ~200 bytes on this frame, which is
  // inside the Resource Protocol's cap and far cheaper than the label pass the
  // map's own names use (a 1,250-byte occupancy grid, MapLabels.h) -- twelve
  // members cannot fill one.
  GroupLabelBoxes taken;
  {
    int mx = 0, my = 0, mw = 0, mh = 0;
    markerRect(MapViewport::anchorScreenX(renderer.getScreenWidth()), MapViewport::markerYForStep(markerStep()), mx, my,
               mw, mh);
    taken.add(mx, my, mw, mh);
  }
  int labelsDropped = 0;

  for (size_t slot = 0; slot < GroupRoster::kSlotCount; ++slot) {
    const GroupMember& member = group_.roster().at(slot);
    if (!member.present || !member.enabled) continue;
    const GroupFix& fix = group_.store().at(slot);
    if (!fix.present) continue;  // has not told us where they are -- not a marker

    const GroupVisibility visibility = groupSlotVisibility(slot);
    if (visibility == GroupVisibility::Hidden) {
      ++tooOld;
      continue;
    }

    double mercX = 0.0;
    double mercY = 0.0;
    MapProjection::lonLatToMerc(static_cast<double>(fix.latE7) / 1e7, static_cast<double>(fix.lonE7) / 1e7, mercX,
                                mercY);
    // Wide projection for the same reason pins use it: a member can be tens of
    // kilometres away, which overflows the int16 path.
    int32_t sx = 0;
    int32_t sy = 0;
    proj_.projectMercWide(mercX, mercY, sx, sy);

    const PinShapeFrame& frame = kPinShapeFrames[0];
    if (sx < -frame.w || sy < -frame.h || sx > screenW + frame.w || sy > screenH + frame.h) {
      // No edge marker for a member yet, deliberately: the pins' one merges
      // overlapping marks into a count, and a merged marker that eats somebody's
      // initials answers the wrong question. The Group list carries the distance
      // and the direction until that is built (../../../docs/group-markers.md).
      ++offPanel;
      continue;
    }

    const bool stale = visibility == GroupVisibility::Stale;
    drawGroupBalloon(static_cast<int>(sx), static_cast<int>(sy), member.acr, stale);
    taken.add(static_cast<int>(sx) - frame.tipX, static_cast<int>(sy) - frame.tipY, frame.w, frame.h);
    // The label says what the balloon cannot: how far, and how old. Distance only
    // once the rung is wide enough that the eye cannot judge it; age only when
    // the position has gone stale, so a group riding together draws no text at
    // all (GroupFix.h, groupMarkerLabel).
    const uint32_t metres = hasReceivedAny_ ? PinGeo::distanceM(riderLatE7(), riderLonE7(), fix.latE7, fix.lonE7) : 0;
    char label[kGroupLabelBytes];
    if (groupMarkerLabel(wantDistance && hasReceivedAny_, metres, stale,
                         groupFixAge(fix, MapGroup::utcNowOrZero(), millis()), label, sizeof(label)) != 0 &&
        !drawGroupLabel(static_cast<int>(sx), static_cast<int>(sy), label, taken)) {
      ++labelsDropped;
    }
    ++drawn;
  }

  // The window starts at the frame, not at boot. What is drawn here *is* the
  // answer the next check compares against, so re-basing both on every draw
  // means a marker goes grey one window after it goes stale -- rather than up to
  // two, which is what a boot-aligned clock gave and what made a panel look
  // broken for ten minutes on 2026-09-16.
  groupAgeCheckedMs_ = millis();
  groupAgeSignature_ = groupAgeSignature();

  // Never silent: a member who is not on the panel is the case this feature
  // exists for, and the log is what says which of the three reasons it was.
  if (drawn > 0 || tooOld > 0 || offPanel > 0) {
    LOG_DBG(kLogTag, "group: %d drawn, %d too old, %d off the panel, %d label(s) with nowhere clear", drawn, tooOld,
            offPanel, labelsDropped);
  }
}

void MapActivity::groupRowText(size_t slot, char* buf, size_t bufLen) const {
  if (buf == nullptr || bufLen == 0) return;
  const GroupFix& fix = group_.store().at(slot);
  if (!fix.present) {
    // Not "0 m", not "unknown": they have simply never told us, which is a
    // different thing from being at a coordinate we do not trust.
    snprintf(buf, bufLen, "--");
    return;
  }

  char distance[16] = "--";
  const char* sector = "";
  if (hasReceivedAny_) {
    const uint32_t metres = PinGeo::distanceM(riderLatE7(), riderLonE7(), fix.latE7, fix.lonE7);
    PinGeo::formatDistance(metres, distance, sizeof(distance));
    sector = MapPointQuery::sectorName(MapPointQuery::sector8(riderLatE7(), riderLonE7(), fix.latE7, fix.lonE7));
  }

  const GroupFixAge age = groupFixAge(fix, MapGroup::utcNowOrZero(), millis());
  if (!age.known) {
    // A position with no date, which is every replayed one on a device with no
    // clock. `?` rather than a number nobody can stand behind.
    snprintf(buf, bufLen, "%s %s ?", distance, sector);
    return;
  }
  if (age.seconds < 3600) {
    // "min", not "m" -- `distance` just before it is also in "m" under a
    // kilometre (PinGeo::formatDistance), same ambiguity as the pin label
    // (GroupFix.h, groupMarkerLabel).
    snprintf(buf, bufLen, "%s %s %lumin", distance, sector, static_cast<unsigned long>(age.seconds / 60));
  } else {
    snprintf(buf, bufLen, "%s %s %luh", distance, sector, static_cast<unsigned long>(age.seconds / 3600));
  }
}

void MapActivity::openGroupMenu() {
  const size_t count = group_.groupCount();
  if (count == 0) {
    // A roster is edited on the card or over the console, so there is nothing
    // for the rider to press here. Say so instead of opening an empty list.
    dropMenuBackdrop();
    showPinNotice(tr(STR_GROUP_EMPTY));
    return;
  }

  std::vector<std::string> options;
  std::vector<std::string> values;
  options.reserve(count);
  values.reserve(count);

  char row[32];
  for (size_t index = 0; index < count; ++index) {
    const size_t slot = group_.slotForIndex(index);
    const GroupMember& member = group_.roster().at(slot);
    // Acronym first, because that is what is on the panel: the list has to be
    // readable against the markers without a second lookup.
    std::string label = member.acr;
    if (member.name[0] != '\0') {
      label += " ";
      label += member.name;
    }
    options.push_back(label);
    groupRowText(slot, row, sizeof(row));
    values.emplace_back(row);
  }

  optionPopup_.showWithValues(StrId::STR_MAP_GROUP, options, values, 0, [this](int idx) {
    // Deferred, like every other popup opened from inside a popup callback.
    pendingGroupArg_ = static_cast<uint8_t>(group_.slotForIndex(static_cast<size_t>(idx)));
    pendingGroupPopup_ = GroupPopup::Show;
  });
  optionPopup_.setSize(BaseTheme::OptionPopupSize::Menu);
  dropBackdropIfPopupOutgrew();
  optionPopup_.processRender(renderer, mappedInput);
}

void MapActivity::showGroupMemberOnMap(size_t slot) {
  dropMenuBackdrop();
  if (slot >= GroupRoster::kSlotCount) return;
  const GroupFix& fix = group_.store().at(slot);
  if (!fix.present) return;

  endPlaceView();
  // Observation mode wholesale, exactly as showPinOnMap() does it and for the
  // same reasons -- the next fix must not yank the frame back, and "Follow mode"
  // already knows the way home.
  if (screenMode_ == MapScreenMode::Follow) {
    screenMode_ = MapScreenMode::Observe;
    observeReturnLatE7_ = lastLatE7_;
    observeReturnLonE7_ = lastLonE7_;
    observeReturnHeading_ = lastHeading_;
    observeReturnSeq_ = lastDrawnSeq_;
  }

  LOG_INF(kLogTag, "show group member %s at %ld,%ld", group_.roster().at(slot).acr, static_cast<long>(fix.latE7),
          static_cast<long>(fix.lonE7));
  redrawDueMs_ = 0;
  showBusy();
  renderViewport(fix.latE7, fix.lonE7, anchorHeading_, lastDrawnSeq_);
}

void MapActivity::servicePendingGroupPopup() {
  const GroupPopup which = pendingGroupPopup_;
  const size_t arg = pendingGroupArg_;
  pendingGroupPopup_ = GroupPopup::None;
  pendingGroupArg_ = 0;
  // Exhaustive switch, no default, so a new value cannot land here silently.
  switch (which) {
    case GroupPopup::None:
      return;
    case GroupPopup::List:
      openGroupMenu();
      return;
    case GroupPopup::Show:
      showGroupMemberOnMap(arg);
      return;
  }
}

#endif  // ENABLE_GROUP_MARKERS

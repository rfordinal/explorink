#pragma once

#include <BoardConfig.h>
#include <HalClock.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <SdCardFontRegistry.h>

#include <algorithm>
#include <cstring>
#include <iterator>
#include <string>
#include <vector>

#include "CrossPointSettings.h"
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
// For the two Group rows that drive the running node rather than a field:
// kLoraBeaconChoices, loraPresenceSetBeacon(), loraPresenceSetName().
#include "lora/LoraPresence.h"
#endif
#include "KOReaderCredentialStore.h"
#include "ReaderFontSizes.h"
#include "activities/settings/SettingsActivity.h"
#include "util/DictionaryRegistry.h"

// Build the font family setting dynamically. When registry is non-null, SD card fonts
// are appended after the built-in fonts. Otherwise only built-in fonts are listed.
inline SettingInfo buildFontFamilySetting(const SdCardFontRegistry* registry) {
  // Built-in font labels (StrId)
  std::vector<StrId> enumValues = {StrId::STR_NOTO_SERIF, StrId::STR_NOTO_SANS};
  // Runtime string labels for SD card fonts
  std::vector<std::string> enumStringValues;

  // Reserve: first CrossPointSettings::BUILTIN_FONT_COUNT entries use StrId, rest use strings
  if (registry) {
    const auto& families = registry->getFamilies();
    enumStringValues.reserve(families.size());
    std::transform(families.begin(), families.end(), std::back_inserter(enumStringValues),
                   [](const SdCardFontFamilyInfo& f) { return f.name; });
  }

  // Capture the SD font count for the lambdas
  const int sdFontCount = static_cast<int>(enumStringValues.size());

  // Total option count = built-in + SD card families
  // For the combined enumStringValues: we need all entries as strings (built-in names + SD names)
  // The render code checks enumStringValues first, then enumValues. So we build enumStringValues
  // with all options when SD fonts are present.
  std::vector<std::string> allStringValues;
  if (sdFontCount > 0) {
    allStringValues.push_back(I18N.get(StrId::STR_NOTO_SERIF));
    allStringValues.push_back(I18N.get(StrId::STR_NOTO_SANS));
    allStringValues.insert(allStringValues.end(), enumStringValues.begin(), enumStringValues.end());
  }

  SettingInfo s;
  s.nameId = StrId::STR_FONT_FAMILY;
  s.type = SettingType::ENUM;
  s.enumValues = std::move(enumValues);
  s.enumStringValues = std::move(allStringValues);
  s.key = "fontFamily";
  s.category = StrId::STR_CAT_READER;
  s.inTextSettings = true;  // matches the static font-family entry it replaces

  // Capture registry families by copy for the lambdas
  std::vector<std::string> sdFamilyNames;
  if (registry) {
    const auto& families = registry->getFamilies();
    sdFamilyNames.reserve(families.size());
    std::transform(families.begin(), families.end(), std::back_inserter(sdFamilyNames),
                   [](const SdCardFontFamilyInfo& f) { return f.name; });
  }

  s.valueGetter = [sdFamilyNames]() -> uint8_t {
    // If an SD card font is selected, find its index
    if (SETTINGS.sdFontFamilyName[0] != '\0') {
      for (int i = 0; i < static_cast<int>(sdFamilyNames.size()); i++) {
        if (sdFamilyNames[i] == SETTINGS.sdFontFamilyName) {
          return static_cast<uint8_t>(CrossPointSettings::BUILTIN_FONT_COUNT + i);
        }
      }
      // SD font name not found in registry — fall through to built-in
    }
    return SETTINGS.fontFamily < CrossPointSettings::BUILTIN_FONT_COUNT ? SETTINGS.fontFamily : 0;
  };

  s.valueSetter = [sdFamilyNames](uint8_t v) {
    if (v < CrossPointSettings::BUILTIN_FONT_COUNT) {
      SETTINGS.fontFamily = v;
      SETTINGS.sdFontFamilyName[0] = '\0';
    } else {
      int sdIdx = v - CrossPointSettings::BUILTIN_FONT_COUNT;
      if (sdIdx < static_cast<int>(sdFamilyNames.size())) {
        strncpy(SETTINGS.sdFontFamilyName, sdFamilyNames[sdIdx].c_str(), sizeof(SETTINGS.sdFontFamilyName) - 1);
        SETTINGS.sdFontFamilyName[sizeof(SETTINGS.sdFontFamilyName) - 1] = '\0';
      }
    }
  };

  return s;
}

// Build the font size setting dynamically: the options are the point sizes the
// active family actually ships, so an SD family built at 10/12/14 offers three
// sizes and a family built at 8..18 offers six. The selected point size persists
// in SETTINGS.fontPointSize (saved/loaded manually in CrossPointSettings::
// toJson/fromJson — the generic loop skips dynamic entries), while the ENUM
// contract shared with the web UI stays index-based.
inline SettingInfo buildFontSizeSetting(const SdCardFontRegistry* registry) {
  // Captured by copy: getSettingsList() returns by value and the lambdas outlive
  // this call, so they must not reference the registry.
  const std::vector<uint8_t> sizes = readerFontPointSizes(registry, SETTINGS.sdFontFamilyName);

  // "pt" is deliberately not translated — see the matching note in
  // TextSettingsActivity::rebuildSizeList().
  std::vector<std::string> labels;
  labels.reserve(sizes.size());
  for (const uint8_t pt : sizes) {
    labels.push_back(std::to_string(pt) + " pt");
  }

  SettingInfo s;
  s.nameId = StrId::STR_FONT_SIZE;
  s.type = SettingType::ENUM;
  s.enumStringValues = std::move(labels);
  s.key = "fontSize";
  s.category = StrId::STR_CAT_READER;
  s.inTextSettings = true;  // matches the static font-size entry it replaces

  s.valueGetter = [sizes]() -> uint8_t {
    const uint8_t pt = snapToNearestPointSize(sizes, SETTINGS.fontPointSize);
    for (int i = 0; i < static_cast<int>(sizes.size()); i++) {
      if (sizes[i] == pt) return static_cast<uint8_t>(i);
    }
    return 0;
  };

  s.valueSetter = [sizes](uint8_t v) {
    if (v < sizes.size()) SETTINGS.fontPointSize = sizes[v];
  };

  return s;
}

// Build the dictionary selection setting dynamically from the folders discovered
// under /dictionaries. "None" plus one option per dictionary; the selected folder
// name persists in SETTINGS.dictionaryName (saved/loaded manually in
// CrossPointSettings::toJson/fromJson — the generic loop skips dynamic entries).
inline SettingInfo buildDictionarySetting(const std::vector<DictionaryEntry>& dictionaries) {
  std::vector<std::string> folderNames;
  folderNames.reserve(dictionaries.size());
  std::transform(dictionaries.begin(), dictionaries.end(), std::back_inserter(folderNames),
                 [](const DictionaryEntry& d) { return d.name; });

  SettingInfo s;
  s.nameId = StrId::STR_DICTIONARY;
  s.type = SettingType::ENUM;
  s.enumStringValues.reserve(folderNames.size() + 1);
  s.enumStringValues.push_back(I18N.get(StrId::STR_NONE_OPT));
  s.enumStringValues.insert(s.enumStringValues.end(), folderNames.begin(), folderNames.end());
  s.category = StrId::STR_CAT_READER;

  s.valueGetter = [folderNames]() -> uint8_t {
    for (size_t i = 0; i < folderNames.size(); i++) {
      // Compare within the settings field capacity: an over-long folder name is
      // stored truncated, and must still match its list entry.
      if (strncmp(folderNames[i].c_str(), SETTINGS.dictionaryName, sizeof(SETTINGS.dictionaryName) - 1) == 0) {
        return static_cast<uint8_t>(i + 1);
      }
    }
    return 0;  // "None", also when the stored folder no longer exists
  };

  s.valueSetter = [folderNames](uint8_t v) {
    if (v == 0 || v > folderNames.size()) {
      SETTINGS.dictionaryName[0] = '\0';
      return;
    }
    strncpy(SETTINGS.dictionaryName, folderNames[v - 1].c_str(), sizeof(SETTINGS.dictionaryName) - 1);
    SETTINGS.dictionaryName[sizeof(SETTINGS.dictionaryName) - 1] = '\0';
  };

  return s;
}

// Shared settings list used by both the device settings UI and the web settings API.
// Each entry has a key (for JSON API) and category (for grouping).
// ACTION-type entries and entries without a key are device-only.
//
// The static list is constructed exactly once (master's optimization, #1086 +
// #1636) so the per-entry SettingInfo cost is paid once; every call then copies
// it. When an SdCardFontRegistry is supplied AND has SD card fonts installed,
// the font-family entry is replaced in that copy with a registry-aware version.
// The font-size entry is always rebuilt, since its options are point sizes read
// from the active family rather than a fixed enum.
inline std::vector<SettingInfo> getSettingsList(const SdCardFontRegistry* registry = nullptr,
                                                const std::vector<DictionaryEntry>* dictionaries = nullptr) {
  static const std::vector<SettingInfo> baseList = [] {
    // The menu offers five of the seven stored modes -- Custom and
    // LocationCustom dropped (docs/settings-menu.md, "Pruning Sleep Screen"):
    // both relied on a BMP, and the only on-device way to set one,
    // BmpViewerActivity::doSetSleepCover()'s "set as sleep screen" action, has
    // no path to it from Home today (the reader-era file browser it needs is
    // itself unreachable -- grep `goToFileBrowser` callers). QuickResume stays:
    // it is NOT the same thing as the independent STR_QUICK_RESUME_TIMEOUT row
    // below -- that toggle only applies to an auto-sleep-from-timeout
    // (main.cpp:2804-2807 guards it on `fromTimeout`), so a rider who wants
    // quick resume on a *manual* sleep (the sleep button, a deliberate press)
    // needs this mode, not the toggle.
    //
    // The stored byte still carries the full SLEEP_SCREEN_MODE range -- a
    // settings.json a power user hand-edited to Custom still renders that way
    // (SleepActivity.cpp) -- so this is a DynamicEnum, not an Enum: the picker
    // shows this short list and the getter/setter below translate between its
    // index and the real enum value. fromJson() migrates LocationCustom only
    // (CrossPointSettings.cpp, "sleepScreen mode") -- Custom is left stored
    // as-is, because unlike LocationCustom it has that real (if currently
    // unreachable) on-device setter, and migrating it away would silently
    // discard a value a rider actually chose, the one thing this project's own
    // hide-don't-delete convention exists to prevent.
    static constexpr uint8_t kVisibleSleepScreenModes[] = {CrossPointSettings::DARK, CrossPointSettings::LIGHT,
                                                           CrossPointSettings::LOCATION, CrossPointSettings::BLANK,
                                                           CrossPointSettings::QUICK_RESUME};

    std::vector<StrId> statusBarClockValues(CrossPointSettings::STATUS_BAR_CLOCK_MODE_COUNT);
    statusBarClockValues[CrossPointSettings::STATUS_BAR_CLOCK_HIDE] = StrId::STR_HIDE;
    statusBarClockValues[CrossPointSettings::STATUS_BAR_CLOCK_RIGHT] = StrId::STR_DIR_RIGHT;
    statusBarClockValues[CrossPointSettings::STATUS_BAR_CLOCK_LEFT] = StrId::STR_DIR_LEFT;

    std::vector<SettingInfo> v = {
        // --- Display ---
        // No JSON key: the full range is hand-serialised in CrossPointSettings.cpp
        // ("sleepScreen mode"), same reason as loraBeaconSec above -- a DynamicEnum
        // row writing through a key would store the narrowed 0-4 index instead of
        // the real 0-6 mode.
        SettingInfo::DynamicEnum(
            StrId::STR_SLEEP_SCREEN,
            {StrId::STR_DARK, StrId::STR_LIGHT, StrId::STR_LOCATION, StrId::STR_NONE_OPT, StrId::STR_QUICK_RESUME},
            [] {
              switch (SETTINGS.sleepScreen) {
                case CrossPointSettings::LIGHT:
                  return uint8_t{1};
                case CrossPointSettings::LOCATION:
                  return uint8_t{2};
                case CrossPointSettings::BLANK:
                  return uint8_t{3};
                case CrossPointSettings::QUICK_RESUME:
                  return uint8_t{4};
                default:
                  // DARK, LocationCustom until fromJson() migrates it away, and
                  // Custom -- which fromJson() deliberately leaves alone (see
                  // the comment above kVisibleSleepScreenModes), so a device
                  // with a real Custom BMP set shows "Dark" here until the
                  // rider picks something from this list, at which point it is
                  // a real DARK rather than a mislabeled Custom. The render
                  // path is unaffected either way: SleepActivity.cpp switches
                  // on the raw stored value, not on this display mapping.
                  return uint8_t{0};
              }
            },
            [](const uint8_t idx) {
              if (idx < std::size(kVisibleSleepScreenModes)) SETTINGS.sleepScreen = kVisibleSleepScreenModes[idx];
            },
            nullptr, StrId::STR_CAT_DISPLAY),
        // Configures the Custom/LocationCustom BMP the menu no longer offers
        // picking (see the Sleep Screen row above) -- hidden rather than deleted,
        // same reason as every other row in this file: the field keeps existing
        // and keeps working for a settings.json that still names Custom by hand.
        SettingInfo::Enum(StrId::STR_SLEEP_COVER_MODE, &CrossPointSettings::sleepScreenCoverMode,
                          {StrId::STR_FIT, StrId::STR_CROP}, "sleepScreenCoverMode", StrId::STR_CAT_DISPLAY)
            .withHidden(),
        SettingInfo::Enum(StrId::STR_SLEEP_COVER_FILTER, &CrossPointSettings::sleepScreenCoverFilter,
                          {StrId::STR_NONE_OPT, StrId::STR_FILTER_CONTRAST, StrId::STR_INVERTED},
                          "sleepScreenCoverFilter", StrId::STR_CAT_DISPLAY)
            .withHidden(),
        SettingInfo::Enum(StrId::STR_QUICK_RESUME_TIMEOUT, &CrossPointSettings::quickResumeSleepScreen,
                          {StrId::STR_STATE_OFF, StrId::STR_STATE_ON}, "quickResumeSleepScreen",
                          StrId::STR_CAT_DISPLAY),
        SettingInfo::Enum(StrId::STR_HIDE_BATTERY, &CrossPointSettings::hideBatteryPercentage,
                          {StrId::STR_NEVER, StrId::STR_IN_READER, StrId::STR_ALWAYS}, "hideBatteryPercentage",
                          StrId::STR_CAT_DISPLAY),
        // Hidden: it counts *pages of a book* between full refreshes and has
        // exactly one consumer, ReaderActivity.cpp:34. The map screen decides
        // its own refresh cadence.
        SettingInfo::Enum(
            StrId::STR_REFRESH_FREQ, &CrossPointSettings::refreshFrequency,
            {StrId::STR_PAGES_1, StrId::STR_PAGES_5, StrId::STR_PAGES_10, StrId::STR_PAGES_15, StrId::STR_PAGES_30},
            "refreshFrequency", StrId::STR_CAT_DISPLAY)
            .withHidden(),
        SettingInfo::Enum(StrId::STR_UI_THEME, &CrossPointSettings::uiTheme,
                          {StrId::STR_THEME_CLASSIC, StrId::STR_THEME_LYRA, StrId::STR_THEME_LYRA_EXTENDED,
                           StrId::STR_THEME_ROUNDEDRAFF},
                          "uiTheme", StrId::STR_CAT_DISPLAY),
        SettingInfo::Toggle(StrId::STR_SUNLIGHT_FADING_FIX, &CrossPointSettings::fadingFix, "fadingFix",
                            StrId::STR_CAT_DISPLAY),
#if FREEINK_CAP_FRONTLIGHT
        // The frontlight level, 10 to 100 % in tens. Off is deliberately not a
        // value here: it is a state the two buttons produce (the home key's hold
        // toggles, the user button's hold walks the rungs), and storing it would
        // lose the level the rider chose. That is also why the row carries no
        // JSON key -- frontlightOn and frontlightBrightness are serialised by
        // hand in CrossPointSettings.cpp, and a second writer would fight it.
        SettingInfo::Value(StrId::STR_FRONTLIGHT, &CrossPointSettings::frontlightBrightness, {10, 100, 10}, nullptr,
                           StrId::STR_CAT_DISPLAY),
#endif
#if FREEINK_CAP_WARMLIGHT
        // Warm/cool mix, only on boards with a second frontlight channel (X4 Pro
        // today). Gated on FREEINK_CAP_WARMLIGHT rather than FREEINK_CAP_FRONTLIGHT
        // so single-channel boards (de-link, LilyGo, Murphy, Paper Mono) never see
        // a row for a mix their hardware can't produce. Opens a slider dialog
        // (SettingsActivity::openFrontlightColorTemperaturePicker(), same pattern
        // as STR_TIME_TO_SLEEP) rather than cycling in place -- no JSON key here
        // for the same hand-serialization reason as frontlightBrightness above.
        SettingInfo::Value(StrId::STR_FRONTLIGHT_COLOR_TEMP, &CrossPointSettings::frontlightColorTemperature,
                           {0, 100, 5}, nullptr, StrId::STR_CAT_DISPLAY),
#endif

    // --- Map ---
#ifdef FREEINK_CAP_GNSS
        // Where the map's position comes from: off (default) the phone over
        // BLE, on the receiver on this board (MapActivity::onEnter(), which
        // only calls gnssStart() when this is set).
        //
        // Compiled in only where a receiver exists. FREEINK_CAP_GNSS is set in
        // env:t5s3pro and env:gh_release_t5s3pro and nowhere else, and it means
        // "this build has a receiver", never the console (GnssAccess.h). On an
        // X4 or X4 Pro build there is no driver to switch to, so a row here
        // would be a toggle that does nothing.
        //
        // It has a row at all because not having one cost a bring-up session.
        // 2026-09-03 this was reported as a GNSS regression: it had been left at
        // 0 by the previous day's BLE test, it persists in settings.json, and
        // with no screen and no boot log naming it the symptom is
        // indistinguishable from dead hardware. A setting a rider can be left
        // sitting on needs somewhere a rider can see it
        // (../docs/gnss-to-map-plan.md, "And it was reported as a GNSS
        // regression").
        // The label says GNSS and not GPS because GPS would be false, not merely
        // pedantic: the L76K on this board emits `GPGSV` *and* `GLGSV`, and an
        // `inview` of 19 was measured as 10 GPS plus 9 GLONASS
        // (../docs/gnss.md, "GPS and GLONASS in this configuration"). The
        // satellite count this toggle turns on is a sum across constellations
        // (`Gnss::satsInView()`), so a "GPS" label would misname our own
        // readout. The only other UI string with "GPS" in it is the phone app's
        // name, ExplorInk GPS, which is a product name and not a claim about a
        // receiver.
        SettingInfo::Toggle(StrId::STR_MAP_GNSS_POSITION, &CrossPointSettings::mapGnssPosition, "mapGnssPosition",
                            StrId::STR_CAT_MAP),
        // How long the satellite wait screen holds before it opens the map by
        // itself (GnssAcquireActivity.h). Same build gate as the row above --
        // without a receiver there is no wait to limit.
        //
        // A row rather than a constant because the right answer is the rider's
        // and it changes with what they are doing: somebody parked and watching
        // the sky fill wants no limit, somebody who just wants their map wants
        // two minutes. The screen states the countdown while it runs, so the
        // setting is never something that happens to them silently.
        SettingInfo::Enum(StrId::STR_MAP_GNSS_WAIT, &CrossPointSettings::mapGnssWaitLimit,
                          {StrId::STR_GNSS_WAIT_NEVER, StrId::STR_GNSS_WAIT_2MIN, StrId::STR_GNSS_WAIT_5MIN,
                           StrId::STR_GNSS_WAIT_10MIN},
                          "mapGnssWaitLimit", StrId::STR_CAT_MAP),
#ifdef ENABLE_GNSS_CMD
        // One CSV row per accepted fix to /explorink/gnss.csv (GnssLog.h).
        // **Bench builds only since 0.3.0**, behind the console's flag and not
        // the receiver's: a release env has the receiver and not this row. A
        // track log on a card is a record of where the rider went, and a
        // release build carries it only as a deliberate later decision (parent
        // CLAUDE.md, "Security"), not because it rode in on the capability flag.
        //
        // **The label says "track" on purpose.** This writes where the rider
        // went, not a single point, so on a lost or stolen device the file is a
        // record of their movements (the field's own comment,
        // CrossPointSettings.h). A rider switching it on has to be told that by
        // the row itself -- "GNSS log" would read as diagnostics.
        //
        // Off by default and the default does not move. A row makes it
        // reachable, which is the point: before this it needed a USB cable and
        // CMD:SETTING, so the one person who could turn it on was whoever had
        // the device on a desk. Reaching it is not the same as defaulting it on.
        SettingInfo::Toggle(StrId::STR_MAP_GNSS_LOG, &CrossPointSettings::mapGnssLog, "mapGnssLog", StrId::STR_CAT_MAP),
#endif  // ENABLE_GNSS_CMD
#endif
        // Off by default. On, the map screen asks the phone for a tile as soon
        // as it hatches one, and shows a transfer icon in the header while the
        // transfer is in flight (MapActivity::maybeAutoSyncTiles(),
        // docs/missing-tiles.md). It spends the phone's mobile data, so the
        // rider turns it on deliberately or not at all.
        SettingInfo::Toggle(StrId::STR_MAP_AUTOSYNC_TILES, &CrossPointSettings::mapAutoSyncTiles, "mapAutoSyncTiles",
                            StrId::STR_CAT_MAP),
        // On by default, unlike the two data-spending toggles around it: this
        // one is "does this device deal in POIs at all", and *when* a shard is
        // fetched is mapTileFreshnessMode's question
        // (../docs/point-layer-lifecycle.md, decision 2). Off dims the map
        // menu's `Nearby` row and stops the marks being drawn.
        SettingInfo::Toggle(StrId::STR_MAP_NEARBY_POINTS, &CrossPointSettings::mapPointsEnabled, "mapPointsEnabled",
                            StrId::STR_CAT_MAP),
        // Off by default, and it stays off until the panel cost of edge markers
        // has been measured (CrossPointSettings::mapPinsOffscreen). Pins inside
        // the viewport are drawn either way.
        SettingInfo::Toggle(StrId::STR_MAP_PINS_OFFSCREEN, &CrossPointSettings::mapPinsOffscreen, "mapPinsOffscreen",
                            StrId::STR_CAT_MAP),
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
        // --- Group ---
        //
        // **Its own tab since 2026-10-30, not the Map tab's tail.** These three
        // and the radio rows below them were spread across the Map tab and the
        // Group screen's own control rows, with `loraMeshOn` carrying a row in
        // both -- two places showing one switch, which is how a rider ends up
        // believing the radio is off because the other screen said so
        // (docs/settings-menu.md, "The Group tab").
        //
        // The group's dots. On by default and free with an empty roster
        // (CrossPointSettings::mapGroupMarkers).
        SettingInfo::Toggle(StrId::STR_MAP_GROUP_MARKERS, &CrossPointSettings::mapGroupMarkers, "mapGroupMarkers",
                            StrId::STR_CAT_GROUP),
        // Their positions to the card's black box. On: the feature's whole point
        // is that the trace outlives the ride.
        SettingInfo::Toggle(StrId::STR_MAP_GROUP_LOG_PEERS, &CrossPointSettings::mapGroupLogPeers, "mapGroupLogPeers",
                            StrId::STR_CAT_GROUP),
        // The rider's own trace into the same file. **Off by default**, and the
        // label says "my track" rather than "black box": switching this on
        // writes where the rider went, on a card that is lost with the device.
        // Same call, same wording rule as the GNSS track row above.
        SettingInfo::Toggle(StrId::STR_MAP_GROUP_LOG_SELF, &CrossPointSettings::mapGroupLogSelf, "mapGroupLogSelf",
                            StrId::STR_CAT_GROUP),
#endif
    // Off by default -- the GPS/tile/BLE readout is diagnostic text, not
    // something a rider needs. Same field the map's own menu toggles live
    // (MapActivity::openMapMenu()).
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
        // The LoRa radio. Off out of the box: a listening SX1262 costs 5.4 mA
        // continuously and drags the shared GNSS rail up with it
        // (CrossPointSettings::loraMeshOn). This row only says the radio *may*
        // be used -- it runs while the map or the Group screen is open and at
        // no other time.
        //
        // **The Group screen's Radio row is the same field, deliberately.**
        // Maintainer's call, 2026-10-30: somebody setting the group up should
        // not have to walk between two screens to finish, so the controls
        // appear in both places and both write here. Not a duplicate of the
        // kind this pass removed -- that one was two *names* for one switch
        // (docs/settings-menu.md, "The Group tab").
        SettingInfo::Toggle(StrId::STR_MAP_LORA, &CrossPointSettings::loraMeshOn, "loraMeshOn", StrId::STR_CAT_GROUP),
        // How often this device tells the air where it is. Off by default:
        // transmitting is what a stolen or lost device must not do on its own,
        // and it is the only row here that spends the battery rather than
        // reading it (../docs/lora-mesh.md, "When a position goes out").
        //
        // The same five values the Group screen's row cycles through, and the
        // 70 s floor is enforced in LoraPresence rather than here -- a cap a
        // settings row could clear would not be a cap.
        //
        // DynamicEnum and not Enum: the stored field is `loraBeaconSec`, a
        // uint16_t holding seconds, and a plain Enum row can only point at a
        // uint8_t. Writing the index to a second field would have given the
        // cadence two homes -- the exact defect this pass is removing -- so
        // the row converts instead, and the row carries no JSON key because
        // CrossPointSettings already persists the seconds by hand.
        //
        // It also goes through loraPresenceSetBeacon() rather than writing the
        // field, so the running node picks the new cadence up without a
        // restart, the same call the Group screen's row makes.
        SettingInfo::DynamicEnum(
            StrId::STR_LORA_BEACON_ROW,
            {StrId::STR_LORA_BEACON_OFF, StrId::STR_LORA_BEACON_70S, StrId::STR_LORA_BEACON_2MIN,
             StrId::STR_LORA_BEACON_5MIN, StrId::STR_LORA_BEACON_15MIN},
            [] {
              // A cadence the console set to something outside the five reads
              // as the nearest one at or below it, and never as "Never" unless
              // it really is off -- a row that showed 0 for a running beacon
              // would be a lie about a radio that is transmitting.
              // Through loraPresenceStatus(), not SETTINGS directly, so this row
              // and the Group screen's row cannot disagree -- they read one
              // accessor. Reading the field here while the screen read the
              // running cache is how one cadence came to be shown two ways.
              const uint32_t current = loraPresenceStatus().beaconSec;
              constexpr size_t n = sizeof(kLoraBeaconChoices) / sizeof(kLoraBeaconChoices[0]);
              uint8_t best = 0;
              for (size_t i = 0; i < n; ++i) {
                if (current >= kLoraBeaconChoices[i]) best = static_cast<uint8_t>(i);
              }
              return best;
            },
            [](const uint8_t index) {
              constexpr size_t n = sizeof(kLoraBeaconChoices) / sizeof(kLoraBeaconChoices[0]);
              if (index < n) loraPresenceSetBeacon(kLoraBeaconChoices[index]);
            },
            nullptr, StrId::STR_CAT_GROUP),
        // What this device calls itself on the air. Same field and the same
        // setter as the Group screen's row.
        //
        // **It is broadcast, so it is not a place for a name.** The advert
        // carries it in clear to everyone in radio range, roster or not
        // (../docs/lora-mesh.md), which is why the label says "this device's
        // name" and the default is empty.
        [] {
          // The advert carries at most sizeof(loraNodeName) - 1, so the
          // keyboard has to stop there rather than silently truncating on
          // save (CrossPointSettings::loraNodeName).
          SettingInfo s = SettingInfo::DynamicString(
              StrId::STR_LORA_NAME_ROW,
              [] {
                // The **running node's** name, not SETTINGS.loraNodeName.
                // They are not the same: a device that has never been named
                // by hand still advertises one, derived from its key, and
                // only an explicit rename ever reaches the settings field.
                // Reading the field here left this row blank on a board whose
                // Group screen plainly showed `EI-3e8f` -- found on a T5 S3
                // Pro, 2026-10-30, and the whole point of this pass is that
                // one thing does not get shown two ways.
                return std::string(loraPresenceStatus().nodeName);
              },
              [](const std::string& name) { loraPresenceSetName(name.c_str()); }, nullptr, StrId::STR_CAT_GROUP);
          // The buffer size, matching SettingInfo::String()'s convention --
          // the row that reads it subtracts one for the character limit.
          s.stringMaxLen = sizeof(CrossPointSettings::loraNodeName);
          return s;
        }(),
#endif
        SettingInfo::Toggle(StrId::STR_MAP_DEBUG_INFO, &CrossPointSettings::mapDebugInfo, "mapDebugInfo",
                            StrId::STR_CAT_MAP),
        // Manual (default): zoom is the button ladder, unchanged. Auto
        // reserves the setting for a speed/junction-driven picker that is not
        // wired up yet (docs/map-data-spec.md, "Auto zoom picks a rung").
        SettingInfo::Enum(StrId::STR_MAP_ZOOM_MODE, &CrossPointSettings::mapZoomMode,
                          {StrId::STR_MANUAL, StrId::STR_AUTO}, "mapZoomMode", StrId::STR_CAT_MAP),
        // Heading up (default, track-up): the frame's "up" is the rider's
        // heading. North up: the frame never rotates off true north.
        SettingInfo::Enum(StrId::STR_MAP_ROTATION_MODE, &CrossPointSettings::mapRotationMode,
                          {StrId::STR_MAP_ROTATION_HEADING_UP, StrId::STR_MAP_ROTATION_NORTH_UP}, "mapRotationMode",
                          StrId::STR_CAT_MAP),
        // Auto (default): the frame's heading (when rotation mode is Heading
        // up) tracks every incoming fix, same as before this setting existed.
        // Manual: the frame heading freezes at whatever it was when this was
        // switched on, until switched back.
        SettingInfo::Enum(StrId::STR_MAP_HEADING_MODE, &CrossPointSettings::mapHeadingMode,
                          {StrId::STR_AUTO, StrId::STR_MAP_HEADING_FROZEN}, "mapHeadingMode", StrId::STR_CAT_MAP),
        // Off (default): the device never asks whether the tiles it holds have
        // been republished, which is how it behaved before this existed. Sync
        // screen: ask once when that screen opens. Live: ask from the map too,
        // on its own cooldown (docs/tile-freshness.md).
        SettingInfo::Enum(
            StrId::STR_MAP_TILE_FRESHNESS_MODE, &CrossPointSettings::mapTileFreshnessMode,
            {StrId::STR_MAP_FRESHNESS_OFF, StrId::STR_MAP_FRESHNESS_SYNC_SCREEN, StrId::STR_MAP_FRESHNESS_LIVE},
            "mapTileFreshnessMode", StrId::STR_CAT_MAP),

        // --- Reader ---
        // Built-in font-family entry. Replaced per-call with a registry-aware
        // version when SD fonts are installed.
        SettingInfo::Enum(StrId::STR_FONT_FAMILY, &CrossPointSettings::fontFamily,
                          {StrId::STR_NOTO_SERIF, StrId::STR_NOTO_SANS}, "fontFamily", StrId::STR_CAT_READER)
            .withTextSettings(),
        // Placeholder: the selectable sizes depend on the active font family, so
        // this entry is always replaced by buildFontSizeSetting() below. It only
        // fixes the setting's position in the Reader category.
        SettingInfo::Enum(StrId::STR_FONT_SIZE, nullptr, {}, "fontSize", StrId::STR_CAT_READER).withTextSettings(),
        SettingInfo::Enum(StrId::STR_LINE_SPACING, &CrossPointSettings::lineSpacing,
                          {StrId::STR_TIGHT, StrId::STR_NORMAL, StrId::STR_WIDE}, "lineSpacing", StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Value(StrId::STR_SCREEN_MARGIN, &CrossPointSettings::screenMargin,
                           {CrossPointSettings::SCREEN_MARGIN_MIN, CrossPointSettings::SCREEN_MARGIN_MAX,
                            CrossPointSettings::SCREEN_MARGIN_STEP},
                           "screenMargin", StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Enum(StrId::STR_PARA_ALIGNMENT, &CrossPointSettings::paragraphAlignment,
                          {StrId::STR_JUSTIFY, StrId::STR_ALIGN_LEFT, StrId::STR_CENTER, StrId::STR_ALIGN_RIGHT,
                           StrId::STR_BOOK_S_STYLE},
                          "paragraphAlignment", StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Toggle(StrId::STR_EMBEDDED_STYLE, &CrossPointSettings::embeddedStyle, "embeddedStyle",
                            StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Toggle(StrId::STR_FOCUS_READING, &CrossPointSettings::focusReadingEnabled, "focusReadingEnabled",
                            StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Toggle(StrId::STR_HYPHENATION, &CrossPointSettings::hyphenationEnabled, "hyphenationEnabled",
                            StrId::STR_CAT_READER)
            .withTextSettings(),
        // Moved out of the dead Reader tab and left in Display as a dimmed
        // placeholder. Today the field rotates the *reader* only
        // (EpubReaderActivity, TxtReaderActivity, SleepActivity read it; the
        // map and the rest of the UI do not), so offering it here would rotate
        // nothing the rider is looking at. It stays visible because a device
        // carried in landscape wants a real screen orientation and this is the
        // field that will carry it — see docs/settings-menu.md.
        SettingInfo::Enum(
            StrId::STR_SCREEN_ORIENTATION, &CrossPointSettings::orientation,
            {StrId::STR_PORTRAIT, StrId::STR_LANDSCAPE_CW, StrId::STR_ORIENTATION_INVERTED, StrId::STR_LANDSCAPE_CCW},
            "orientation", StrId::STR_CAT_DISPLAY)
            .withDisabled(),
        SettingInfo::Toggle(StrId::STR_EXTRA_SPACING, &CrossPointSettings::extraParagraphSpacing,
                            "extraParagraphSpacing", StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Toggle(StrId::STR_TEXT_AA, &CrossPointSettings::textAntiAliasing, "textAntiAliasing",
                            StrId::STR_CAT_READER)
            .withTextSettings(),
        SettingInfo::Enum(StrId::STR_IMAGES, &CrossPointSettings::imageRendering,
                          {StrId::STR_IMAGES_DISPLAY, StrId::STR_IMAGES_PLACEHOLDER, StrId::STR_IMAGES_SUPPRESS},
                          "imageRendering", StrId::STR_CAT_READER),
        // --- Controls ---
        SettingInfo::Enum(StrId::STR_SIDE_BTN_LAYOUT, &CrossPointSettings::sideButtonLayout,
                          {StrId::STR_PREV_NEXT, StrId::STR_NEXT_PREV, StrId::STR_DISABLED}, "sideButtonLayout",
                          StrId::STR_CAT_CONTROLS),
        // Hidden: reader-only tap zones (ReaderUtils.h). The map has its own
        // touch handling and does not read this.
        SettingInfo::Enum(StrId::STR_TOUCH_READER_CONTROLS, &CrossPointSettings::touchReaderControls,
                          {StrId::STR_STATE_OFF, StrId::STR_STATE_ON}, "touchReaderControls", StrId::STR_CAT_CONTROLS)
            .withHidden(),
        // Touch policy. Dropped below on a board with no digitizer, where it
        // would offer a choice between identical behaviours. Stays visible --
        // this one is the device's own input policy, not the reader's.
        //
        // Two values, not three: OFF is deliberately unreachable from here. A
        // rider who picked it could not get back to Settings to undo it, and on
        // an X4 Pro -- Back and Confirm both come from touch there -- that is a
        // device with no input at all. The lock lives on a gesture that can also
        // undo it (CrossPointSettings::touchLocked).
        SettingInfo::Enum(StrId::STR_TOUCH_MODE, &CrossPointSettings::touchMode,
                          {StrId::STR_TOUCH_MODE_ANYWHERE, StrId::STR_TOUCH_MODE_BUTTONS}, "touchMode",
                          StrId::STR_CAT_CONTROLS),
        // Hidden: it rotates the front-button mapping to follow
        // CrossPointSettings::orientation, which is the *reader's* orientation
        // (MappedInputManager.cpp:48). With the reader row gone there is
        // nothing left to follow.
        SettingInfo::Toggle(StrId::STR_FRONT_BTN_FOLLOW_ORIENTATION, &CrossPointSettings::frontButtonFollowOrientation,
                            "frontButtonFollowOrientation", StrId::STR_CAT_CONTROLS)
            .withHidden(),
        // Hidden: skip-chapter and rotate-the-page, both consumed only by the
        // reader activities (EpubReaderActivity, XtcReaderActivity).
        SettingInfo::Enum(StrId::STR_LONG_PRESS_BEHAVIOR, &CrossPointSettings::longPressButtonBehavior,
                          {StrId::STR_LONG_PRESS_BEHAVIOR_OFF, StrId::STR_LONG_PRESS_BEHAVIOR_SKIP,
                           StrId::STR_LONG_PRESS_BEHAVIOR_ORIENTATION},
                          "longPressButtonBehavior", StrId::STR_CAT_CONTROLS)
            .withHidden(),
        // Hidden: every option (KOReader sync, bookmark, dictionary) is a book
        // action, and EpubReaderActivity.cpp is the only reader of the field.
        SettingInfo::Enum(StrId::STR_LONG_PRESS_MENU, &CrossPointSettings::longPressMenuFunction,
                          {StrId::STR_KOSYNC, StrId::STR_DISABLED, StrId::STR_BOOKMARK_OPTION, StrId::STR_DICTIONARY},
                          "longPressMenuFunction", StrId::STR_CAT_CONTROLS)
            .withHidden(),
        SettingInfo::Enum(
            StrId::STR_SHORT_PWR_BTN, &CrossPointSettings::shortPwrBtn,
            {StrId::STR_IGNORE, StrId::STR_SLEEP, StrId::STR_PAGE_TURN, StrId::STR_FORCE_REFRESH, StrId::STR_FOOTNOTES},
            "shortPwrBtn", StrId::STR_CAT_CONTROLS),
        // Hidden: footnotes are an EPUB concept.
        SettingInfo::Toggle(StrId::STR_PWR_BTN_FOOTNOTE_BACK, &CrossPointSettings::pwrBtnFootnoteBack,
                            "pwrBtnFootnoteBack", StrId::STR_CAT_CONTROLS)
            .withHidden(),
        // Hidden: the file browser is the book library's entry point
        // (ReaderUtils.h).
        SettingInfo::Toggle(StrId::STR_BACK_SHORT_TO_FILE_BROWSER, &CrossPointSettings::backShortToFileBrowser,
                            "backShortToFileBrowser", StrId::STR_CAT_CONTROLS)
            .withHidden(),

        // --- System ---
        SettingInfo::Value(
            StrId::STR_TIME_TO_SLEEP, &CrossPointSettings::sleepTimeoutMinutes,
            {CrossPointSettings::MIN_SLEEP_TIMEOUT_MINUTES, CrossPointSettings::MAX_SLEEP_TIMEOUT_MINUTES, 1},
            "sleepTimeoutMinutes", StrId::STR_CAT_SYSTEM),
        // Hidden, all three: the file browser's dotfile filter, the recent-books
        // list, and moving a finished book to /read. Book-library housekeeping.
        SettingInfo::Toggle(StrId::STR_SHOW_HIDDEN_FILES, &CrossPointSettings::showHiddenFiles, "showHiddenFiles",
                            StrId::STR_CAT_SYSTEM)
            .withHidden(),
        SettingInfo::Toggle(StrId::STR_REMOVE_READ_FROM_RECENTS, &CrossPointSettings::removeReadBooksFromRecents,
                            "removeReadBooksFromRecents", StrId::STR_CAT_SYSTEM)
            .withHidden(),
        SettingInfo::Toggle(StrId::STR_MOVE_FINISHED_TO_READ, &CrossPointSettings::moveFinishedToReadFolder,
                            "moveFinishedToReadFolder", StrId::STR_CAT_SYSTEM)
            .withHidden(),

        // OPDS download folder: persisted + web-exposed, but category-less so it
        // is hidden from the on-device Settings screen (edited via OPDS UI).
        SettingInfo::String(StrId::STR_OPDS_DOWNLOAD_FOLDER, &SETTINGS.opdsDownloadFolder[0],
                            sizeof(SETTINGS.opdsDownloadFolder), "opdsDownloadFolder"),
        // OPDS download filename format: persisted + web-exposed, category-less so it
        // is hidden from the on-device Settings screen (cycled from the OPDS UI).
        SettingInfo::Enum(StrId::STR_OPDS_FILENAME_FORMAT, &CrossPointSettings::opdsFilenameFormat,
                          {StrId::STR_FMT_AUTHOR_TITLE, StrId::STR_FMT_TITLE_AUTHOR, StrId::STR_FMT_TITLE},
                          "opdsFilenameFormat"),

        // --- KOReader Sync (web-only, uses KOReaderCredentialStore) ---
        SettingInfo::DynamicString(
            StrId::STR_KOREADER_USERNAME, [] { return KOREADER_STORE.getUsername(); },
            [](const std::string& v) {
              KOREADER_STORE.setCredentials(v, KOREADER_STORE.getPassword());
              KOREADER_STORE.saveToFile();
            },
            "koUsername", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicString(
            StrId::STR_KOREADER_PASSWORD, [] { return KOREADER_STORE.getPassword(); },
            [](const std::string& v) {
              KOREADER_STORE.setCredentials(KOREADER_STORE.getUsername(), v);
              KOREADER_STORE.saveToFile();
            },
            "koPassword", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicString(
            StrId::STR_SYNC_SERVER_URL, [] { return KOREADER_STORE.getServerUrl(); },
            [](const std::string& v) {
              KOREADER_STORE.setServerUrl(v);
              KOREADER_STORE.saveToFile();
            },
            "koServerUrl", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicEnum(
            StrId::STR_DOCUMENT_MATCHING, {StrId::STR_FILENAME, StrId::STR_BINARY},
            [] { return static_cast<uint8_t>(KOREADER_STORE.getMatchMethod()); },
            [](uint8_t v) {
              KOREADER_STORE.setMatchMethod(static_cast<DocumentMatchMethod>(v));
              KOREADER_STORE.saveToFile();
            },
            "koMatchMethod", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicEnum(
            StrId::STR_SEND_METADATA, {StrId::STR_STATE_OFF, StrId::STR_STATE_ON},
            [] { return static_cast<uint8_t>(KOREADER_STORE.getSendMetadata()); },
            [](uint8_t v) {
              KOREADER_STORE.setSendMetadata(v != 0);
              KOREADER_STORE.saveToFile();
            },
            "koSendMetadata", StrId::STR_KOREADER_SYNC),
        SettingInfo::DynamicEnum(
            StrId::STR_SYNC_BEHAVIOR, {StrId::STR_ASK_EVERY_TIME, StrId::STR_SMART_SYNC},
            [] { return static_cast<uint8_t>(KOREADER_STORE.getSyncBehavior()); },
            [](uint8_t v) {
              KOREADER_STORE.setSyncBehavior(static_cast<KOReaderSyncBehavior>(v));
              KOREADER_STORE.saveToFile();
            },
            "koSyncBehavior", StrId::STR_KOREADER_SYNC),
        // --- Status Bar Settings (web-only, uses StatusBarSettingsActivity) ---
        SettingInfo::Toggle(StrId::STR_CHAPTER_PAGE_COUNT, &CrossPointSettings::statusBarChapterPageCount,
                            "statusBarChapterPageCount", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Toggle(StrId::STR_BOOK_PROGRESS_PERCENTAGE, &CrossPointSettings::statusBarBookProgressPercentage,
                            "statusBarBookProgressPercentage", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_PROGRESS_BAR, &CrossPointSettings::statusBarProgressBar,
                          {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE}, "statusBarProgressBar",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_PROGRESS_BAR_THICKNESS, &CrossPointSettings::statusBarProgressBarThickness,
                          {StrId::STR_PROGRESS_BAR_THIN, StrId::STR_PROGRESS_BAR_MEDIUM, StrId::STR_PROGRESS_BAR_THICK},
                          "statusBarProgressBarThickness", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_TITLE, &CrossPointSettings::statusBarTitle,
                          {StrId::STR_BOOK, StrId::STR_CHAPTER, StrId::STR_HIDE}, "statusBarTitle",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Toggle(StrId::STR_BATTERY, &CrossPointSettings::statusBarBattery, "statusBarBattery",
                            StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_XTC_STATUS_BAR, &CrossPointSettings::xtcStatusBarMode,
                          {StrId::STR_HIDE, StrId::STR_BOTTOM, StrId::STR_TOP}, "xtcStatusBarMode",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        // Clock entries (web settings only; device UI uses ClockOffsetActivity for the offset).
        // Range 0..104 = quarter-hour steps from UTC-12:00 to UTC+14:00, biased by 48.
        SettingInfo::Enum(StrId::STR_CLOCK, &CrossPointSettings::statusBarClock, std::move(statusBarClockValues),
                          "statusBarClock", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Value(StrId::STR_CLOCK_UTC_OFFSET, &CrossPointSettings::clockUtcOffsetQ, {0, 104, 1},
                           "clockUtcOffsetQ", StrId::STR_CUSTOMISE_STATUS_BAR),
        SettingInfo::Enum(StrId::STR_CLOCK_FORMAT, &CrossPointSettings::clockFormat,
                          {StrId::STR_CLOCK_FORMAT_24H, StrId::STR_CLOCK_FORMAT_12H}, "clockFormat",
                          StrId::STR_CUSTOMISE_STATUS_BAR),
        // Persistence flag for NTP debounce. Resetting from the web UI forces a re-sync
        // on next WiFi connect, which is useful when crossing time zones.
        SettingInfo::Toggle(StrId::STR_CLOCK_SYNCED, &CrossPointSettings::clockHasBeenSynced, "clockHasBeenSynced",
                            StrId::STR_CUSTOMISE_STATUS_BAR),
    };
    // Only show tilt page turn setting when the QMI8658 IMU is present (X3)
    if (halTiltSensor.isAvailable()) {
      // Insert after the short power button setting (end of Controls section)
      for (auto it = v.begin(); it != v.end(); ++it) {
        if (it->nameId == StrId::STR_SHORT_PWR_BTN) {
          // Hidden: turning pages by tilting. The IMU itself may earn a map
          // use later; this row is not it.
          v.insert(it + 1, SettingInfo::Enum(StrId::STR_TILT_PAGE_TURN, &CrossPointSettings::tiltPageTurn,
                                             {StrId::STR_STATE_OFF, StrId::STR_NORMAL, StrId::STR_INVERTED},
                                             "tiltPageTurn", StrId::STR_CAT_CONTROLS)
                               .withHidden());
          break;
        }
      }
    }
    return v;
  }();

  std::vector<SettingInfo> v = baseList;
  if (!BoardConfig::hasTouch()) {
    v.erase(std::remove_if(v.begin(), v.end(),
                           [](const SettingInfo& s) {
                             return s.nameId == StrId::STR_TOUCH_READER_CONTROLS || s.nameId == StrId::STR_TOUCH_MODE;
                           }),
            v.end());
  }
  if (BoardConfig::hasTouch()) {
    v.erase(std::remove_if(v.begin(), v.end(),
                           [](const SettingInfo& s) {
                             return s.nameId == StrId::STR_FRONT_BTN_FOLLOW_ORIENTATION ||
                                    s.nameId == StrId::STR_SUNLIGHT_FADING_FIX;
                           }),
            v.end());
  }
  if (registry && registry->getFamilyCount() > 0) {
    auto it = std::find_if(v.begin(), v.end(), [](const SettingInfo& s) { return s.nameId == StrId::STR_FONT_FAMILY; });
    if (it != v.end()) {
      *it = buildFontFamilySetting(registry);
    }
  }
  {
    // Unconditional: even with no SD fonts installed the sizes come from the
    // built-in family rather than a fixed Small/Medium/Large/XL enum.
    auto it = std::find_if(v.begin(), v.end(), [](const SettingInfo& s) { return s.nameId == StrId::STR_FONT_SIZE; });
    if (it != v.end()) {
      *it = buildFontSizeSetting(registry);
    }
  }
  if (dictionaries && !dictionaries->empty()) {
    // Insert at the end of the Reader category (just before the first Controls entry).
    auto it =
        std::find_if(v.begin(), v.end(), [](const SettingInfo& s) { return s.category == StrId::STR_CAT_CONTROLS; });
    v.insert(it, buildDictionarySetting(*dictionaries));
  }
  return v;
}

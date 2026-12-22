#include <Arduino.h>
#ifndef SIMULATOR
#include <BatteryMonitor.h>  // the simulator's shim has no loadDesignCapacity()
#endif
#include <BoardConfig.h>
#include <Epub.h>
#include <FontCacheManager.h>
#include <FontDecompressor.h>
#include <FrontlightManager.h>
#include <GfxRenderer.h>
#include <GrayscaleFrame.h>
#include <HalClock.h>
#include <HalDisplay.h>
#include <HalGPIO.h>
#include <HalPowerManager.h>
#include <HalStorage.h>
#include <HalSystem.h>
#include <HalTiltSensor.h>
#include <I18n.h>
#include <Logging.h>
#include <PowerTelemetry.h>
#include <SPI.h>
#include <WiFi.h>
#include <builtinFonts/all.h>

#include <algorithm>
#if FREEINK_DEVICE_LILYGO
// The board's own support code: the PCA9535 expander behind the user button and
// the GNSS/LoRa power rail both live here.
#include <BoardT5S3.h>
// For the expander's direction register, which BoardT5S3 does not expose.
#include <Wire.h>
#endif

// Unconditional: deviceWallClockUtc() asks it for the time on every board, not
// only on one that builds the GNSS console. Gating this is what made the
// "device-wide" clock fail to compile on env:default the moment it actually
// moved out of the GNSS region.
#include <BlePositionServer.h>

#ifdef FREEINK_CAP_GNSS
#include <Gnss.h>
#include <Wire.h>
#include <esp_system.h>
#endif

#if (defined(ENABLE_LORA_CMD) || defined(ENABLE_LORA_MESH)) && !defined(FREEINK_CAP_LORA)
// The console and the mesh both ride the radio service below, which is the
// capability. Same split as FREEINK_CAP_GNSS / ENABLE_GNSS_CMD (GnssAccess.h):
// a release env carries the radio and the mesh, never the bench console.
#error "ENABLE_LORA_CMD and ENABLE_LORA_MESH need FREEINK_CAP_LORA"
#endif

#ifdef FREEINK_CAP_LORA
#include <LoraRadio.h>
#endif

// relPathIsSafe: one rule for every host-supplied card path, shared with
// CMD:WALLETBENCH. Unconditional -- the wallet bench is not a LoRa build.
#include "activities/map/MapTransferReceiver.h"
#ifdef ENABLE_LORA_MESH
#include "activities/map/PinGeo.h"
#include "lora/BeaconPolicy.h"
#include "lora/LoraEventLine.h"
#include "lora/LoraEventLog.h"
#include "lora/LoraGroupId.h"
#include "lora/LoraPresence.h"
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
#include "activities/map/MapGroup.h"
#endif
#include "lora/PresenceMesh.h"
#endif

// The charger and the gauge sit on the same I2C bus. Reached at boot since
// 2026-11-26 (gaugeload below) and not only by a bring-up command, so this is
// no longer behind the command flags -- but it still cannot be unconditional.
// **env:simulator is a native build with no Wire.h and no BoardConfig**
// (platformio.ini, "the simulator ships its own reduced BoardConfig.h ... so
// the native build never pulls in ESP32 GPIO or Wire headers"), and making
// this include unconditional broke that environment on develop for an hour.
// Three environments built clean and nine exist.
#ifndef SIMULATOR
#include <Wire.h>

#include "PowerBus.h"
#endif
#include "TempReading.h"

#ifdef ENABLE_SDBUS_CMD
#include <esp_rom_crc.h>
#endif

#include <cstring>

#ifdef ENABLE_EPDLUT_CMD
#include <driver/LgfxEpdDriver.h>  // setLgfxFastLut, the CMD:EPDLUT bench hook
// Lives in a scratch edit of .pio/libdeps' Panel_EPD.cpp, which is a third-party
// file and not tracked, so it is absent from a clean checkout. **Weak on
// purpose**: an undefined weak symbol links as null instead of failing the
// build, so the tracked tree still compiles and CMD:EPDIDLE simply reports that
// this build has no instrument. Removing it outright once cost the measurement
// exactly when the question got harder; a landmine in the build would cost
// more. docs/t5s3-partial-refresh.md carries the patch to re-apply.
extern "C" int explorink_set_text_idle(int idle) __attribute__((weak));
#ifdef ENABLE_EPDSKIP_CMD
// The row-skip bench knobs, defined by scripts/patch_m5gfx.py in the M5GFX
// libdep. Not weak: the patch runs before every t5s3pro build, the only env
// with ENABLE_EPDLUT_CMD, so a link error here means the patch did not apply.
// Behind its own flag, which platformio.ini never sets: env:t5s3pro is also
// the published T5 S3 Pro image, and a command that reshapes the gate pulse
// has no business on a rider's board. Bench builds pass
// PLATFORMIO_BUILD_FLAGS=-DENABLE_EPDSKIP_CMD=1.
namespace lgfx {
inline namespace v1 {
extern volatile uint32_t epd_skip_ckv_us;
extern volatile bool epd_skip_le_raise;
extern volatile uint32_t epd_skip_zero_rows;
extern volatile bool epd_floor_last_pass;
}  // namespace v1
}  // namespace lgfx
#endif  // ENABLE_EPDSKIP_CMD
#endif
#include "CrossPointSettings.h"
#include "CrossPointState.h"
#include "DebugInput.h"
#include "DebugTouchLog.h"

// Every input sample in loop() goes through here so the gap between two of them
// can be measured. The gap IS the bug being chased: a GT911 holds exactly one
// unacknowledged frame and discards everything after it, so a wide gap turns a
// double tap into a single one (src/DebugTouchLog.h). Hooking the six call sites
// rather than HalGPIO::update() keeps the recorder in src/, which lib/hal cannot
// include and which the simulator replaces wholesale.
static inline void sampleInput() {
#ifdef ENABLE_TOUCHLOG_CMD
  DebugTouchLog::noteUpdate();
#endif
  gpio.update();
}
#include "CardRootMigration.h"
#include "GnssAccess.h"
#include "GnssFakeSky.h"
#include "GnssLog.h"
#include "KOReaderCredentialStore.h"
#include "LowVoltageLadder.h"
#include "MappedInputManager.h"
#include "MissingTilesStore.h"
#include "OpdsServerStore.h"
#include "PowerLog.h"
#include "RecentBooksStore.h"
#include "SdCardFontSystem.h"
#include "TouchPolicy.h"
#include "activities/Activity.h"
#include "activities/ActivityManager.h"
#include "activities/settings/SdFirmwareUpdateActivity.h"
#ifdef ENABLE_PATTERNLOCK_CMD
#include "activities/lock/PatternLockActivity.h"
#endif
#if defined(ENABLE_WALLET) && ENABLE_WALLET
// CMD:WALLETPROVISION refuses a pattern the gate could not walk, so it needs the
// grid's own well-formedness check -- the gate ACTIVITY is a separate include
// above and is gated on a different flag.
#include "activities/wallet/WalletAsset.h"
#include "activities/wallet/WalletCryptoDevice.h"
#include "activities/wallet/WalletGreyPage.h"
#include "activities/wallet/WalletKeyStore.h"
#if defined(ENABLE_WALLET_TEST_CMDS) && ENABLE_WALLET_TEST_CMDS
#include "activities/wallet/SyncCryptoDevice.h"
#endif
#include "activities/wallet/WalletStore.h"
#include "components/lock/PatternLock.h"
#endif
#include "components/UITheme.h"
#include "fontIds.h"
#include "images/LoadingIcon.h"
#include "util/ButtonNavigator.h"
#include "util/ScreenshotUtil.h"

GfxRenderer renderer(display);
MappedInputManager mappedInputManager(gpio, renderer);
ActivityManager activityManager(renderer, mappedInputManager);
FontDecompressor fontDecompressor;
SdCardFontSystem sdFontSystem;
// Inert on every board whose profile has no frontlight (X4, X3), so it is
// unconditional here — FrontlightManager::present() is the runtime question.
FrontlightManager frontlight;

namespace {
// Set when a gesture changed the light; loop() turns it into the one SD write.
// Never written from the input hook's own call site for a reason: the hook runs
// inside InputManager::update(), and a card write there would sit on the input
// path and block every other poll behind it.
bool frontlightStateChanged = false;

// True while a held button is still walking the frontlight rungs. loop() waits
// for it to clear before it writes the level to the card: a hold steps every
// 500 ms and each step would otherwise be its own SD write, on the input path,
// for a level the rider is still choosing.
bool frontlightHoldActive = false;

// The rungs a held user button walks through, off included. A cycle rather than
// an on/off toggle because the panel needs very different amounts of light at
// dusk and in full dark, and there is no other control for it on this board: no
// frontlight row in Settings, and touch is what gloves defeat.
//
// 10 % is the bottom rung on purpose: it is enough to read the panel in a dark
// tent and it is the one setting a rider can leave on for hours. 100 % costs
// about 43 mA off the cell at 40 % already (docs/devices/lilygo-t5-s3-pro.md),
// so the top rung is a look-at-it-now rung, not a ride setting.
constexpr uint8_t FRONTLIGHT_RUNGS[] = {0, 10, 30, 60, 100};

// The user button's hold. The home key keeps its own plain on/off below: the two
// inputs deliberately do different things now, because the key is the one a
// glove cannot reach and "give me light" is the gesture worth having there.
//
// Steps to the first rung strictly above the current brightness, wrapping to
// off. Comparing against the live brightness rather than a stored index is what
// keeps a value that is on no rung -- a settings.json from an older build, or a
// CMD:LIGHT during bring-up -- from stalling the cycle: 50 % steps to 60 %.
void cycleFrontlight(const char* source) {
  if (!frontlight.present()) return;
  const uint8_t current = frontlight.brightness();
  uint8_t next = 0;
  for (const uint8_t rung : FRONTLIGHT_RUNGS) {
    if (rung > current) {
      next = rung;
      break;
    }
  }
  frontlight.setBrightness(next);
  frontlightStateChanged = true;
  LOG_INF("BTN", "%s: frontlight %u%%", source, static_cast<unsigned>(frontlight.brightness()));
}

// The home key's hold: off from anywhere, on at the level in Settings. It reads
// SETTINGS.frontlightBrightness rather than FrontlightManager's own remembered
// level, so the Settings row and the user button's rungs are the only things
// that decide how bright "on" is -- one number, three ways to set it.
// The loop task's priority, raised from Arduino's 1 in setup(). It is the task
// that reads input, so it preempts a map compose on the render task (priority
// 1) instead of time-slicing with it, and the compose runs while the loop
// sleeps in its end-of-loop delay -- every iteration, see the skipLoopDelay()
// branch in loop().
//
// It was raised for a measured fault that T-2154 then fixed at its source. The
// render task inherited LoraService's 3 through the SPI bus the SX1262 shares
// with the card on a T5 S3 Pro, and kept it for the rest of a compose because
// RenderLock was a mutex: FreeRTOS gives an inherited priority back only once
// the holder holds no mutex at all (tasks.c, xTaskPriorityDisinherit). 765 ms
// loop gap, 2026-12-14 (docs/input-gestures.md, "On the boards, 2026-12-14").
// RenderLock is a semaphore now (ActivityManager.h, renderingSemaphore), so the
// lift ends with the bus transfer, and the same is true of the NimBLE host's,
// which no loop priority short of WiFi's could have covered. Kept at 3 because
// input-first is right on its own; the assert below keeps the loop from ever
// sitting under the radio task, so a render lifted for one transfer still
// time-slices with it.
constexpr unsigned kLoopTaskPriority = 3;
constexpr unsigned kLoraServiceTaskPriority = 3;
static_assert(kLoopTaskPriority >= kLoraServiceTaskPriority,
              "the loop must not sit below LoraService (kLoopTaskPriority)");

void toggleFrontlight(const char* source) {
  if (!frontlight.present()) return;
  if (frontlight.brightness() > 0) {
    frontlight.setBrightness(0);
  } else {
    frontlight.setBrightness(SETTINGS.frontlightBrightness);
  }
  frontlightStateChanged = true;
  LOG_INF("BTN", "%s: frontlight %u%%", source, static_cast<unsigned>(frontlight.brightness()));
}

// Not inside the T5 S3 Pro's button block below, and that is the point: any
// board with a capacitive home key and a digitizer carries this gesture
// (TouchPolicy::homeKeyDoubleTapLocksTouch()), the X4 Pro included.
void toggleTouchLock() {
  // One flag, flipped. Nothing has to be remembered across it: the mode the
  // rider chose lives in SETTINGS.touchMode and the lock never touches it, so
  // unlocking simply stops overriding it (TouchPolicy::mode()). The earlier
  // version stored DISABLED *into* touchMode and kept the previous value in RAM,
  // which lost it across a reboot and put a value in that field that the
  // Settings row does not list.
  SETTINGS.touchLocked = SETTINGS.touchLocked != 0 ? 0 : 1;
  // One SD write per deliberate tap, the same reasoning toggleFrontlight() above
  // carries: a handful of writes a ride, not one per interaction.
  SETTINGS.saveToFile();
  // The hint boxes appear or vanish with the mode and the layout reserves room
  // for them or does not, so the screen is repainted rather than nudged.
  activityManager.requestUpdate();
  LOG_INF("BTN", "Home key: touch %s", SETTINGS.touchLocked != 0 ? "locked" : "unlocked");
}

// How long BOOT must be held before it means sleep. On the T5 S3 Pro a shorter
// press means Back (boardButtonHook() below), so the two gestures share one
// number and it has to be long enough to tap deliberately with gloves on:
// 400 ms, the setting's own answer, is a window a rider misses and sleeps the
// device instead of stepping back.
//
// Wake is passed the same number, but it does not mean the same thing:
// verifyPowerButtonWakeup() subtracts the time already spent booting
// (HalGPIO.cpp:212-213), so what a wake actually requires is that the button is
// still down when setup() reaches that check -- 1 ms of it if boot took longer
// than 1500 ms. Sleep is the only gesture this number really gates.
uint16_t powerHoldDurationMs() {
#if FREEINK_DEVICE_LILYGO
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3) return 1500;
#endif
  return SETTINGS.getPowerButtonDuration();
}
}  // namespace

#if FREEINK_DEVICE_LILYGO
// ===========================================================================
// THE T5 S3 PRO'S BUTTON MAP. Read this before changing any of it.
// ===========================================================================
//
// Three sessions in a row mis-identified which switch is which here, because the
// silkscreen, the schematic and the firmware each use a different name for the
// same thing. The canonical hardware page is the parent repo's
// docs/devices/lilygo-t5-s3-pro.md, "The four physical buttons"; this table is
// what the firmware actually does with them.
//
// | Physical            | Schematic       | Reaches the MCU as    | Firmware job     |
// |---------------------|-----------------|-----------------------|------------------|
// | BOOT, left, top     | S2, net IO0     | GPIO0 = input.power   | tap = Back       |
// |                     |                 |                       | hold 1500ms =    |
// |                     |                 |                       |  sleep, wake too |
// | IO48 silkscreen,    | S3, net BUTTON  | PCA9535 U1 (0x20)     | tap = Confirm    |
// |   left, bottom      |                 |   pin IO1_0, polled   | hold 600ms = the |
// |   ("the user        |                 |   by boardButtonHook()|   next frontlight|
// |    button")         |                 |   below               |   rung           |
// | RST, right, top     | S1, net RST/EN  | nothing -- it is the  | none, and never  |
// |                     |                 |   hardware reset pin  |   readable       |
// | PWR, right, bottom  | S4, BQ25896 QON | nothing -- no MCU or  | none, and never  |
// |                     |                 |   expander pin at all |   readable       |
//
// **"The user button", "S3", "the IO48 one" and "the left bottom button" are all
// the same single switch.** It is NOT a home button, and GPIO48 has no switch on
// it anywhere in the schematic (GPIO48 is EP_CKV, the panel bus clock).
//
// **The capacitive home key is a fifth, separate input** and is not one of the
// four above. It is not a GPIO at all: the GT911 reports it in its own status
// byte, bit 0x10, and InputManager::serviceTouch() reads that bit on every board
// **regardless of TouchConfig::hasHomeKey** -- that flag is consulted nowhere in
// InputManager, so do not go looking for it as the switch that turns this key
// on. It is not unused, though: `TouchPolicy::homeKeyDoubleTapLocksTouch()`
// reads it through `BoardConfig::hasHomeKey()` to decide whether the key carries
// three gestures or one. Confirmed working on this panel 2026-09-05 (holding it
// turns the frontlight on). Its jobs are handled in loop(), not here:
//
//   home key tap        -> Confirm (Select), after the double-tap window
//   home key double tap -> lock / unlock the touch panel (toggleTouchLock)
//   home key hold       -> frontlight on / off (toggleFrontlight)
//
// **None of those three is specific to this board any more.** They are keyed on
// having a home key and a digitizer, so the X4 Pro gets all three; the table
// above is about the four physical switches, which really are this board's.
//
// Why the light hangs off a physical hold and not a touch control: gloves defeat
// the capacitive panel, and the light is exactly what a rider reaches for with
// gloves on. Why Back is on BOOT (2026-09-07): without it this board has no way
// out of a screen except touch, which is the input a glove removes, and BOOT's
// short press was doing nothing here -- shortPwrBtn defaults to IGNORE. Sleep
// and Back are now the same press told apart by how long it is held, which is
// what powerHoldDurationMs() above sets. Why the lock hangs off a double tap:
// nothing else on a touch board can stop the glass reacting to a bag, a palm or
// rain, and the single tap was worth keeping as Select. The cost is that Select
// through this key waits out the double-tap window -- a single tap cannot be
// known to be single until then.
//
// And while the lock is on, that single tap does not select at all
// (`MappedInputManager::pumpHomeKey()`), so the double tap is the only way out
// of it. On the X4 Pro that is not a detail: Back and Confirm both come from
// touch there, so a lock with no working unlock gesture would be a dead device.
namespace {
constexpr unsigned long USER_BUTTON_HOLD_MS = 600;
// A held button keeps stepping the light at this rate. Slow enough to let go on
// the rung you meant (five rungs take 2.6 s end to end), fast enough that
// walking the whole cycle is not a chore. There is no SD write per step: the
// hold sets a flag (frontlightHoldActive) and loop() saves the level once, once
// the button is up.
constexpr unsigned long USER_BUTTON_REPEAT_MS = 500;

// A synthetic press has to survive InputManager's debounce, which commits a
// state change only once two update() calls at least DEBOUNCE_DELAY (5 ms)
// apart saw the same state (InputManager.cpp, update()). Counting polls rather
// than wall time is what makes this survive a panel refresh: a millisecond
// window would expire unobserved while the main loop sits in a multi-second
// redraw, and the tap would be silently dropped. Both conditions must hold, so
// the pulse is long enough in time AND seen often enough.
constexpr uint8_t SYNTHETIC_CLICK_POLLS = 3;
constexpr unsigned long SYNTHETIC_CLICK_MS = 20;

// One synthetic press in flight at a time, as a key bitmask. Two gestures cannot
// overlap on a board with two buttons and one thumb, and if they did, the newer
// one is the one the rider meant.
uint8_t syntheticClickMask = 0;
uint8_t syntheticClickPolls = 0;
unsigned long syntheticClickSince = 0;

// Both taps are reported *after* release, never on the press edge: on either
// button the press could still turn out to be a hold, and an activity that acted
// at touch-down would have acted before the gesture was known.
void beginSyntheticClick(uint8_t button, unsigned long now) {
  syntheticClickMask = static_cast<uint8_t>(1U << button);
  syntheticClickPolls = 0;
  syntheticClickSince = now;
}

bool userButtonDown = false;
bool userButtonLongFired = false;
unsigned long userButtonDownAt = 0;
unsigned long userButtonRungAt = 0;

bool powerButtonLevelKnown = false;
bool powerButtonDown = false;
unsigned long powerButtonDownAt = 0;

// Runs inside InputManager::update() (one call per poll), i.e. in whatever task
// drives the main loop. Reads one PCA9535 input register over I2C; BoardT5S3
// takes the bus mutex for us, so this is safe next to the panel's own expander
// writes. The BOOT read is a plain digitalRead of the same pin and polarity
// InputManager samples for BTN_POWER (InputManager.cpp, getDigitalState()) --
// this only adds a meaning to it, it does not take the power button away.
uint8_t boardButtonHook() {
  const unsigned long now = millis();
  const bool down = BoardT5S3::readButton();

  if (down && !userButtonDown) {
    userButtonDown = true;
    userButtonLongFired = false;
    userButtonDownAt = now;
    // Drop a tap still being reported: a second press starting inside that
    // window would otherwise be seen as Confirm held down.
    syntheticClickMask = 0;
  } else if (down && now - userButtonDownAt >= USER_BUTTON_HOLD_MS &&
             (!userButtonLongFired || now - userButtonRungAt >= USER_BUTTON_REPEAT_MS)) {
    // Fires the moment the hold is long enough, not on release: the light
    // changes under the thumb, which is the feedback that says "let go now".
    // Then it keeps stepping while the button stays down, so a rider walks to
    // the rung they want with one press instead of four -- the light itself is
    // the readout, and letting go is how they stop.
    userButtonLongFired = true;
    userButtonRungAt = now;
    frontlightHoldActive = true;
    cycleFrontlight("User button hold");
  } else if (!down && userButtonDown) {
    userButtonDown = false;
    frontlightHoldActive = false;
    if (!userButtonLongFired) beginSyntheticClick(InputManager::BTN_CONFIRM, now);
  }

  const bool powerDown =
      digitalRead(BoardConfig::ACTIVE.input.power) == (BoardConfig::ACTIVE.input.powerActiveHigh ? HIGH : LOW);
  if (!powerButtonLevelKnown) {
    // The first poll after install lands while the button that woke the device
    // may still be held. Adopt the level instead of calling it a press edge, or
    // every wake would end in a Back the rider never asked for.
    powerButtonLevelKnown = true;
    powerButtonDown = powerDown;
  } else if (powerDown && !powerButtonDown) {
    powerButtonDown = true;
    powerButtonDownAt = now;
  } else if (!powerDown && powerButtonDown) {
    powerButtonDown = false;
    // A hold long enough to sleep never reaches here: loop() calls
    // enterDeepSleep() at the threshold, while the button is still down. The
    // check is for the case where it could not -- the two-second post-boot
    // sleep guard (allowSleepAt), or a screenshot combo -- where a long press
    // must not turn into a Back on release.
    if (now - powerButtonDownAt < powerHoldDurationMs()) {
      beginSyntheticClick(InputManager::BTN_BACK, now);
    }
  }

  if (!syntheticClickMask) return 0;
  ++syntheticClickPolls;
  if (syntheticClickPolls > SYNTHETIC_CLICK_POLLS && now - syntheticClickSince >= SYNTHETIC_CLICK_MS) {
    syntheticClickMask = 0;
    return 0;
  }
  return syntheticClickMask;
}
// --- Deselect the LoRa radio before the card comes up ----------------------
//
// The SD card and the SX1262 share one SPI bus on this board: MISO21 MOSI13
// SCLK14, with SD_CS12 against LORA_CS46 (BoardT5S3Pins.h). GPIO46 runs straight
// to the radio module's NSS with no pull-up, so nothing holds the radio
// deselected unless the firmware does.
//
// Measured 2026-09-03 with CMD:SDBUS, nine runs, each after a hard reset with a
// passing baseline read: with the radio deselected the card read correctly in
// every combination of rail and reset line. With it selected the read failed
// unless the radio was BOTH powered AND had its reset actively driven. So
// deselecting is the whole defence, and it is the only one this function needs.
//
// **Why this exists when freeink-sdk already fixes it.** The SDK's fix lives in
// prepareEpdPower(), which runs at display init -- and display init happens
// AFTER Storage.begin(). It covers the rest of the run; it cannot cover card
// detection. This covers card detection. Two windows, not two belts.
//
// The pin survives display init afterwards because lgfx::pinMode() writes no
// level for output mode, which is the same property that made the bug possible.
//
// **What this deliberately does NOT do.** It does not cut the shared GNSS/LoRa
// rail and it does not drive the radio's reset. An earlier version did both. The
// rail cut was wrong twice over: it is half of the condition that breaks the
// card, and it belongs to the battery question (T-244), not to this one. Do not
// couple them again.
void t5s3DeselectLoraRadio() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::LilyGoT5S3) return;

  // Read before writing. The level here is the pad's reset state, which nothing
  // on disk documents for GPIO46 -- it is a strapping pin -- so this line is the
  // only place that number has ever been observed. It also makes a silent
  // regression loud: if the SDK fix is ever lost, this still saves the card and
  // the log still says the pin came up asserted.
  pinMode(T5S3_LORA_CS, INPUT);
  const int before = digitalRead(T5S3_LORA_CS);

  pinMode(T5S3_LORA_CS, OUTPUT);
  digitalWrite(T5S3_LORA_CS, HIGH);

  LOG_INF("SDBUS", "LORA_CS (GPIO%d) was %s at boot, now deselected", T5S3_LORA_CS,
          before ? "high" : "LOW -- the radio was selected on the card's bus");
}
}  // namespace
#endif  // FREEINK_DEVICE_LILYGO

#if defined(FREEINK_CAP_GNSS) || defined(FREEINK_CAP_LORA)
// The GNSS receiver's power rail is a single PCA9535 expander pin that powers
// the LoRa radio along with it -- there is no way to have GNSS on this board
// without also powering the SX1262 (BoardT5S3Pins.h:70).
//
// That matters more than it looks. LORA_CS (GPIO46) is also handed to LovyanGFX
// as the panel bus's pin_oe *and* pin_pwr (LilyGoT5S3LgfxConfig.cpp:162,166),
// and it is left driven LOW from display init onward -- see the long comment on
// t5s3DeselectLoraRadio() above for why, and for why "every panel refresh
// asserts it" (what this comment used to say) is wrong. The radio therefore
// sits selected on the same SPI bus the SD card is on, where a second device
// driving MISO corrupts every card transfer.
//
// The defence is to hold the SX1262 in reset, which parks its MISO high-Z. It
// is done here rather than left to BoardT5S3::disableGpsLora(), because nothing
// in this firmware calls BoardT5S3::begin(): that function has never run on
// this board, so LORA_RST is undriven at boot and cannot be assumed low.
// Two subsystems, one switch. The GNSS receiver and the LoRa radio are powered
// by the same PCA9535 pin (BoardT5S3Pins.h:70), so whoever turns it off turns
// the other one off with it. A plain on/off call therefore cannot be correct:
// CMD:GNSS OFF must not kill a listening radio, and parking the radio must not
// blind a map that is following a fix.
//
// The users are a bitmask rather than a counter on purpose -- a counter gets
// out of step the first time a caller asks twice, and Gnss::begin() treats a
// second call as a no-op by design, so double calls are normal here.
//
// **The third user is a timer, not a subsystem.** Cutting this rail restarts
// the receiver from nothing: measured 2026-12-04 on board B, a 400 s drop took
// `NAV-STATUS` from 12 ephemerides, a complete almanac and valid UTC to all
// zeroes with the module's own run timer back at 15 s, while a 360 s stop with
// the rail *held* left it running and still collecting
// (`docs/gnss.md`, "The module holds no almanac and no ephemeris"). Rebuilding
// that cost 61 minutes behind a window the same evening. So a map exit that
// lasts a minute must not pay for a rebuild, and `kRailUserGnssLinger` is what
// holds the rail open across one.
enum RailUser : uint8_t {
  kRailUserGnss = 1 << 0,
  kRailUserLora = 1 << 1,
  kRailUserGnssLinger = 1 << 2,
};
static uint8_t t5s3RailUsers = 0;

// How long the rail stays up after the receiver stops. Default 300 s: the
// module's own retention across a dead rail is 180 s and gone by 300
// (`docs/gnss.md`, "Ephemeris survives a rail drop of 180 s and not 300 s"),
// so this covers the exits that retention does not, and the two together cover
// about eight minutes of being away from the map.
//
// **It is a knob because the counter-argument is current and nobody has
// measured it on this board.** A tracking L76K is 29 mA by datasheet against
// 20 uA in standby, and five minutes of that after every map exit is a real
// number a rider pays. `CMD:GNSS LINGER <seconds>` changes it without a
// reflash so the cost can be measured, 0 restores the old behaviour.
//
// **The window ends at deep sleep, not after it.** The timer runs in the main
// loop, which sleep stops, while the expander holds the rail -- so until
// 2026-12-10 a sleep from the map kept the receiver powered all night
// (t5s3RailCutForSleep(), which enterDeepSleep() now calls).
static constexpr uint32_t kGnssRailLingerDefaultMs = 300000;
static uint32_t gGnssRailLingerMs = kGnssRailLingerDefaultMs;
static uint32_t gGnssRailLingerSinceMs = 0;

static bool t5s3RailHold(uint8_t user, bool on) {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::LilyGoT5S3) return false;

  const uint8_t wanted = on ? (t5s3RailUsers | user) : static_cast<uint8_t>(t5s3RailUsers & ~user);
  const bool railWanted = wanted != 0;
  const bool railHeld = t5s3RailUsers != 0;
  if (railWanted == railHeld) {
    t5s3RailUsers = wanted;
    return true;
  }

  // Wire is normally already up from GT911 touch init (InputManager.cpp:839).
  // Only re-run the board's own I2C setup if the expander does not answer, so
  // a working bus is never reinitialised underneath the touch driver.
  if (!BoardT5S3::pca9535Present()) {
    BoardT5S3::beginI2C();
    if (!BoardT5S3::pca9535Present()) return false;
  }

  pinMode(T5S3_LORA_RST, OUTPUT);
  digitalWrite(T5S3_LORA_RST, LOW);

  // Level before direction, matching disableGpsLora(): switching an expander
  // pin to output first would drive whatever the output register happens to
  // hold, which on a cold boot is the PCA9535's power-on default of high.
  if (!BoardT5S3::writePca9535Pin(PCA9535_IO00_LORA_GPS_EN, railWanted)) return false;
  if (!BoardT5S3::setPca9535PinMode(PCA9535_IO00_LORA_GPS_EN, OUTPUT)) {
    // The write above already took effect and the direction may already have
    // been output from an earlier call, so a failure here can leave the rail
    // live while this function reports failure. Undo it before returning.
    if (railWanted) BoardT5S3::writePca9535Pin(PCA9535_IO00_LORA_GPS_EN, false);
    return false;
  }
  t5s3RailUsers = wanted;
  return true;
}

#endif  // FREEINK_CAP_GNSS || FREEINK_CAP_LORA

#ifdef FREEINK_CAP_GNSS
// The LilyGo T5 S3 Pro's on-board L76K receiver, the one instance (GnssAccess.h).
// It started as a bring-up instrument driven only from CMD:GNSS; the map, the
// satellite wait screen and the clock read it now, so it is compiled wherever
// the board has a receiver (FREEINK_CAP_GNSS), and CMD:GNSS below is the bench
// console on top of it (ENABLE_GNSS_CMD, docs/gnss.md).
Gnss gnss;

// The shape Gnss wants for its power hook: one bool, no idea who else is on the
// rail. Everything that knows about sharing stays above this line.
// Gnss::begin()/end() call this. On the way down it hands the rail to the
// linger timer instead of releasing it, so the mask does not cross zero and
// t5s3RailHold() leaves the expander pin alone -- which is the whole mechanism,
// and the reason this needs no new power code.
static bool gnssPowerEnable(bool on) {
  if (on) {
    // Coming back inside the window: the timer's claim is over, the receiver
    // owns the rail again.
    t5s3RailHold(kRailUserGnssLinger, false);
    return t5s3RailHold(kRailUserGnss, on);
  }
  if (gGnssRailLingerMs != 0) {
    gGnssRailLingerSinceMs = millis();
    t5s3RailHold(kRailUserGnssLinger, true);
  }
  return t5s3RailHold(kRailUserGnss, false);
}

// Called once per main loop. Releases the rail when the window has passed.
static void gnssRailLingerTick() {
  if ((t5s3RailUsers & kRailUserGnssLinger) == 0) return;
  if (millis() - gGnssRailLingerSinceMs < gGnssRailLingerMs) return;
  t5s3RailHold(kRailUserGnssLinger, false);
  LOG_INF("GNSS", "rail linger expired after %lu ms, receiver powered down",
          static_cast<unsigned long>(gGnssRailLingerMs));
}

// The device's wall clock. Defined just past the GNSS region, because its
// GNSS branch needs `gnss` and that instance lives inside it; declared here
// so gnssStart() below can seed aiding with it.
static uint32_t deviceWallClockUtc();

// Opens the receiver: rail up, UART up, with this board's pins and ring size.
// Declared in GnssAccess.h so the map can call it too -- CMD:GNSS ON was the
// only caller when this was inline, and a second caller must not carry a second
// copy of the pin numbers.
bool gnssStart() {
  GnssConfig config;
  config.serial = &Serial1;
  // Board header names these GPS_RXD / GPS_TXD, which does not say whose
  // RX it means. Read as MCU-side here: RXD 44 is where the S3 receives,
  // so it goes to the receiver's TX. Both are UART0's default pins on an
  // S3, free only because this env runs its console over USB CDC. If a
  // bring-up sees no bytes at all, swapping these two is the first thing
  // to try -- the symptom is identical to a dead receiver.
  config.rxPin = T5S3_GPS_RXD;
  config.txPin = T5S3_GPS_TXD;
  // L76K default per Quectel, still unverified against the datasheet.
  config.baud = 9600;
#ifdef GNSS_RX_BUFFER_BYTES
  // The board raises the library's modest default, because this board
  // blocks its main loop for seconds at a time and the library is meant
  // to run on ones that do not. platformio.ini carries the measurement
  // that picked the number.
  config.rxBufferBytes = GNSS_RX_BUFFER_BYTES;
#endif
  config.powerEnable = gnssPowerEnable;
  if (!gnss.begin(config)) return false;

  // Ask for all three constellations before anything else. The module was
  // running GPS+GLONASS (mode 5): a raw capture on 2026-09-04 carried 45 GPGSV
  // and 45 GLGSV sentences and not one GBGSV, and `gnss.md` had already noted
  // the set is configurable and that the vendor lists BeiDou.
  //
  // **Why it matters here and not as a nicety: this antenna's problem is
  // satellites in view, and BeiDou is about 45 more of them.** A weak signal
  // does not need a better satellite, it needs more chances at four usable
  // ones. Modes are from the official CASIC spec, 1.6.5 CAS04:
  //   1 GPS, 2 BDS, 3 GPS+BDS, 4 GLONASS, 5 GPS+GLONASS, 6 BDS+GLONASS,
  //   7 GPS+BDS+GLONASS.
  //
  // Sent on every start rather than saved to the module's flash: it costs one
  // 16-byte sentence, it cannot drift out of step with this code, and it wears
  // nothing out. **Unverified that this module accepts mode 7** -- the spec says
  // the supported subset is per product model and does not list the L76K's.
  // The check is cheap and needs no sky: a `$GBGSV` in `CMD:GNSS RAW ON` means
  // it took.
  if (!gnss.sendNmeaSentence("PCAS04,7")) {
    LOG_ERR("GNSS", "constellation request not sent");
  }

  // Seed the receiver before it starts searching. **Without this a cold start
  // cannot finish at the signal level this board delivers** -- reading the
  // ephemeris off the air needs more signal than merely tracking a satellite
  // does, and this antenna sits between the two (Gnss::injectAidIni has the
  // numbers and where they come from). A 15-minute walk on 2026-09-04 got no
  // fix at all; the receiver was tracking one satellite the whole time.
  //
  // Position comes from the persisted last fix, which is the same value the map
  // opens its first frame on, so it is as good as the device has and costs
  // nothing to pass. 50 km of claimed accuracy is deliberately loose: it is a
  // fix from some earlier trip, and on 2026-09-04 that meant Bratislava while
  // the device was in Barcelona. A seed that lies about its accuracy is worse
  // than a wide one, because the receiver trusts it.
  //
  // **Time whenever the device has ever had one this boot**, not only while a
  // phone is connected. A GNSS map session runs no BLE (MapActivity's
  // bleInUse_) and this board has no RTC, so asking the phone directly was
  // asking the one source that is guaranteed absent here -- and the aiding
  // went out position-only every single time.
  //
  // Measured 2026-10-30, board B on a walk: eleven minutes outdoors,
  // seventeen satellites in view, fifteen tracked, best C/N0 34 dB, and
  // `q` never left 0. Good sky and no fix is what an unaided-in-time cold
  // start looks like (docs/gnss.md, "no fix in 25 minutes").
  //
  // deviceWallClockUtc() answers from the latch when neither live source
  // does, so a second map session in the same boot -- or any session after a
  // phone has been seen once -- is now time-aided.
  if (SETTINGS.mapHasLastFix) {
    const uint32_t utc = deviceWallClockUtc();
    const bool haveTime = utc != 0;
    const double lat = static_cast<double>(SETTINGS.mapLastLatE7) / 1e7;
    const double lon = static_cast<double>(SETTINGS.mapLastLonE7) / 1e7;
    if (gnss.injectAidIni(lat, lon, haveTime, utc)) {
      // No coordinates at INF: a release image logs INF over USB, and this
      // position is the rider's last fix, readable by whoever holds the device
      // with a cable (parent CLAUDE.md, "Security"). DBG is compiled out there.
      LOG_INF("GNSS", "aiding sent, time %s", haveTime ? "included" : "not available");
      LOG_DBG("GNSS", "aiding position %.5f,%.5f", lat, lon);
    } else {
      LOG_ERR("GNSS", "aiding not sent, the frame was written short");
    }
  } else {
    // Worth a line rather than silence: this is the one case where the receiver
    // really does start from nothing, and it is the case that takes minutes.
    LOG_INF("GNSS", "no persisted fix to seed with, this is a cold start");
  }
  return true;
}

// Reads the PCA9535's own registers, which BoardT5S3 does not expose: it offers
// readPca9535Pin(), and that reads the INPUT port, i.e. the pin's level rather
// than its direction. Direction is the question here.
//
// Why direction answers anything: the expander comes out of power-on reset with
// every pin an input, and this firmware writes only port 1 (the EPD pins, in
// LilyGoT5S3LgfxConfig.cpp). Port 0 bit 0 is LORA_GPS_EN. So on a genuine power
// cycle it must still read as an input -- and if the receiver is nonetheless
// streaming NMEA, something outside this firmware is holding that rail on. If it
// reads as an output, a previous session latched it and the expander never lost
// power, which is the alternative this probe exists to exclude.
static bool gnssReadExpanderRegister(uint8_t reg, uint8_t* value) {
  BoardT5S3::ScopedI2CLock lock;
  Wire.beginTransmission(T5S3_PCA9535_ADDR);
  Wire.write(reg);
  if (Wire.endTransmission(false) != 0) return false;
  if (Wire.requestFrom(static_cast<uint8_t>(T5S3_PCA9535_ADDR), static_cast<uint8_t>(1)) != 1) {
    while (Wire.available()) Wire.read();
    return false;
  }
  *value = Wire.read();
  return true;
}

// Why the reset cause belongs in the PROBE reply and not in the boot log: the
// answer is only meaningful on a POWERON boot, and the ROM's own line is printed
// before the host can open the CDC, so it was missed on every attempt. This is
// read from the chip's retained reason, valid for the whole boot, so the
// precondition travels in the same line as the values it qualifies.
static const char* gnssResetReasonName() {
  switch (esp_reset_reason()) {
    case ESP_RST_POWERON:
      return "POWERON";
    case ESP_RST_EXT:
      return "EXT";
    case ESP_RST_SW:
      return "SW";
    case ESP_RST_PANIC:
      return "PANIC";
    case ESP_RST_INT_WDT:
      return "INT_WDT";
    case ESP_RST_TASK_WDT:
      return "TASK_WDT";
    case ESP_RST_WDT:
      return "WDT";
    case ESP_RST_DEEPSLEEP:
      return "DEEPSLEEP";
    case ESP_RST_BROWNOUT:
      return "BROWNOUT";
    case ESP_RST_SDIO:
      return "SDIO";
    default:
      return "UNKNOWN";
  }
}

#ifdef ENABLE_GNSS_CMD
// The raw sinks below are installed only by the CMD:GNSS handler, and they
// print every NMEA sentence -- GGA carries the position. Bench builds only.
// CMD:GNSS RAW passthrough. The parser hands over the sentence with its "*hh"
// checksum but without the leading '$', so put the '$' back: a line pasted out
// of this log is then feedable to any NMEA tool unchanged. The first version
// stripped the checksum too and produced lines that looked like NMEA and were
// not -- caught on hardware, 2026-08-31.
static void gnssRawSink(const char* sentence, size_t length) {
  logSerial.printf("GNSS_RAW:$%.*s\n", static_cast<int>(length), sentence);
}

// CMD:GNSS RAW BYTES passthrough. T-210: a CASIC binary reply (e.g. an
// ACK-ACK, `BA CE ...`) has no '$' and no NMEA checksum, so gnssRawSink()
// above never sees it -- every decisive answer in T-209's bench is exactly
// this shape. Buffered rather than printed per byte: at ~800 B/s that would be
// 800 log lines a second even with nothing but ordinary NMEA flowing, since
// this sink sees every byte, not only reply bytes. Flushed on either a 32-byte
// line or a 50 ms gap since the last byte, which is generous against a 9600
// baud line's own byte time (~1 ms) and short against the pause between two
// unrelated sentences.
static uint8_t gGnssRawByteBuf[32];
static size_t gGnssRawByteLen = 0;
static unsigned long gGnssRawByteLastMs = 0;

static void gnssFlushRawBytes() {
  if (gGnssRawByteLen == 0) return;
  char hex[sizeof(gGnssRawByteBuf) * 3 + 1];
  size_t pos = 0;
  for (size_t i = 0; i < gGnssRawByteLen; ++i) {
    pos +=
        static_cast<size_t>(snprintf(hex + pos, sizeof(hex) - pos, "%02X ", static_cast<unsigned>(gGnssRawByteBuf[i])));
  }
  logSerial.printf("GNSS_RAWBYTES:%s\n", hex);
  gGnssRawByteLen = 0;
}

static void gnssRawByteSink(uint8_t b) {
  const unsigned long now = millis();
  if (gGnssRawByteLen > 0 && (now - gGnssRawByteLastMs) > 50) {
    gnssFlushRawBytes();
  }
  gGnssRawByteBuf[gGnssRawByteLen++] = b;
  gGnssRawByteLastMs = now;
  if (gGnssRawByteLen >= sizeof(gGnssRawByteBuf)) {
    gnssFlushRawBytes();
  }
}
#endif  // ENABLE_GNSS_CMD
#endif

// ===========================================================================
// THE DEVICE'S WALL CLOCK
// ===========================================================================
//
// One place that answers "what time is it", so the LoRa advert stamp and the
// GNSS aiding seed cannot disagree.
//
// **It is a smaller change than its first commit message claimed, and that
// claim is corrected here rather than quietly dropped.** That message said
// GNSS aiding "went out position-only every single time" because it asked the
// phone while the map runs no BLE. False: `BlePositionServer::utcNow()` is
// itself a boot-long latch -- it anchors on any position packet carrying a
// time and nothing ever clears it, not disconnect and not `end()`
// (BlePositionServer.cpp). So aiding already had time on any boot where a
// phone had ever been seen. What this adds is the other direction: a time
// GNSS itself produced, surviving into a later session in the same boot.
//
// Still volatile, and that is the real gap. After a power-off the device
// knows nothing, which is exactly the case that walked for eleven minutes
// without a fix on 2026-10-30.
//
// **The board does have an RTC.** A battery-backed PCF8563 at 0x51, in the
// SDK's board profile and confirmed by LilyGo by mail on 2026-08-26
// (parent docs/devices/lilygo-t5-s3-pro.md). `"RTC not found"` at boot is a
// failing I2C probe on a part that is fitted, not a missing part. Earlier
// comments here and in docs/gnss.md said this board has none; getting that
// probe working would end the cold-boot problem outright, which is why
// T-2050 now names it first.
//
// A critical section rather than a mutex: the latch is three words, it is
// reached from the Arduino loop task and from the render task (through
// `loraPresenceStatus()`), and it must stay cheap. An earlier comment also
// claimed the LoRa service task reaches it -- it does not; that task only
// runs `gMesh.loop()`.
static portMUX_TYPE gClockMux = portMUX_INITIALIZER_UNLOCKED;
static uint32_t gClockBaseUtc = 0;
static uint32_t gClockBaseMs = 0;
static bool gClockKnown = false;

static void deviceClockLatch(const uint32_t utc) {
  // Stamped before the critical section, not inside it: BlePositionServer
  // takes its own anchor the same way and says why -- millis() has no
  // business inside one.
  const uint32_t nowMs = millis();
  portENTER_CRITICAL(&gClockMux);
  gClockBaseUtc = utc;
  gClockBaseMs = nowMs;
  gClockKnown = true;
  portEXIT_CRITICAL(&gClockMux);
}

// The best time this device has, or 0 if it has never had one this boot.
// A live source always wins and re-latches; the latch answers when none does.
static uint32_t deviceWallClockUtc() {
  // **GNSS first, phone second.** The phone's clock is whatever its OS
  // believes; the receiver's comes off the navigation message. Asking the
  // phone first meant a handset running minutes fast anchored the latch and
  // nothing could correct it for the rest of the boot -- while aiding went on
  // declaring that time accurate to 30 s, which Gnss.h warns makes the
  // receiver reject measurements that would have helped.
#ifdef FREEINK_CAP_GNSS
  if (gnss.running()) {
    const uint32_t gnssUtc = gnss.fix().utc;
    if (gnssUtc != 0) {
      deviceClockLatch(gnssUtc);
      return gnssUtc;
    }
  }
#endif
  uint32_t utc = 0;
  if (freeink::BlePositionServer::getInstance().utcNow(utc)) {
    deviceClockLatch(utc);
    return utc;
  }
  portENTER_CRITICAL(&gClockMux);
  const bool known = gClockKnown;
  const uint32_t base = gClockBaseUtc;
  const uint32_t baseMs = gClockBaseMs;
  portEXIT_CRITICAL(&gClockMux);
  if (!known) return 0;
  // Drifts like any millis clock. An advert timestamp and a GNSS time seed
  // both tolerate that; neither tolerates no time at all.
  return base + (millis() - baseMs) / 1000;
}

// Set by the low-voltage ladder's Shed rung (T-2142, lowVoltTick() below) and
// cleared only by external power. Declared up here because loraStart() reads it:
// loraStart() is the one door every LoRa user comes through -- the console, the
// mesh, the group screen -- so gating it there means nothing can bring the radio
// back up behind the shed.
static bool gLowVoltShed = false;
// Set by lowVoltBootGuard() just before it sleeps. enterDeepSleep() reads it to
// leave the resume state alone (a refused boot has no activity worth recording,
// and overwriting the last one would send the rider Home instead of back to
// their book once charged), and the power log reads it as rung 3.
static bool gLowVoltBootRefused = false;

#ifdef FREEINK_CAP_LORA
// The SX1262 on the T5 S3 Pro: the radio service (rail, start, stop, the
// service task, sleep parking) that the LoRa mesh and the group layer run on.
// It began as the bring-up console's own code, which is why the console's
// pieces still sit inside it. Those are gated on ENABLE_LORA_CMD, devel only,
// for three reasons any one of which is enough: the console transmits on its
// own (PING, PONG), it prints every received packet verbatim, which is
// somebody else's group traffic, and it answers anyone with a cable. The mesh
// is product since 0.3.0 (maintainer, 2026-12-22: LoRa and GNSS are this
// board's headline); the console is not.
LoraRadio lora;

// Every number here is a wire setting: change one and this board stops being
// able to hear the other one. The defaults come from LoraConfig, which carries
// MeshCore's own EU defaults so a bring-up board and a MeshCore node share a
// channel. FREQ and POWER below move them for a range test.
static LoraConfig gLoraConfig;

// Touched by both tasks, and every access is under the chip mutex -- the
// service task takes it around a read, the console holds it across its whole
// body. So these are plain: the mutex is the ordering, and `volatile` here
// would buy nothing (and in C++20 makes `++` a deprecated expression).
static bool gLoraPongMode = false;
static uint32_t gLoraRxCount = 0;
static uint32_t gLoraTxCount = 0;

#ifdef ENABLE_LORA_CMD
// Ping bookkeeping. One outstanding ping at a time: this measures a link, not
// throughput, and a queue would only hide which reply belongs to which send.
static uint32_t gLoraPingSeq = 0;
static unsigned long gLoraPingSentMs = 0;

// A pong that never comes has to expire, or the next reply -- minutes later,
// to a different ping -- would be reported with a round trip measured from the
// wrong send.
//
// **The wait is derived from the packet's own time on air, not fixed.** A
// constant is wrong at both ends of the rung ladder: 10 s is an age at
// SF8/BW62.5, and at SF12 it had already expired before the packet left the
// antenna -- measured 2026-09-17, a ping with 20,067 ms of air printed
// LORA_PING_TIMEOUT 55 ms after LORA_OK:ping (T-2030). MeshCore sizes its own
// timeouts off getEstAirtimeFor() for the same reason.
//
// Four times the round trip's own airtime, floored at 10 s so a fast rung keeps
// the behaviour the bench is used to: the reply is a different, longer packet,
// and the far end needs a moment to build it.
static constexpr unsigned long kLoraPongWaitFloorMs = 10000;
static unsigned long gLoraPongWaitMs = kLoraPongWaitFloorMs;

// Two stamps, because they answer different questions. The round trip is
// measured from when the send started -- that is what a link test means by
// "how long did the exchange take". The timeout runs from when the send
// *finished*, because until then the far end has not heard anything and
// counting against it is counting our own airtime as their silence.
static unsigned long gLoraPingDoneMs = 0;
#endif  // ENABLE_LORA_CMD

// Cleared by loraStop() in every build; only the console ever sets it, so in a
// release image it is always false and nothing waits on a pong.
static bool gLoraPingWaiting = false;

static const LoraPins kT5S3LoraPins = {
    static_cast<int8_t>(T5S3_LORA_CS),    // NSS 46, also the panel's pin_oe/pin_pwr
    static_cast<int8_t>(T5S3_LORA_IRQ),   // DIO1 10
    static_cast<int8_t>(T5S3_LORA_RST),   // NRESET 1
    static_cast<int8_t>(T5S3_LORA_BUSY),  // BUSY 47
};

// --- Radio servicing -------------------------------------------------------
//
// **The radio is serviced by its own task, not by loop().** Measured on this
// board 2026-09-16: a board rendering a map at zoom rung 6 heard 8 of 20
// packets, with no card error and no CRC failure. A map render runs
// synchronously inside MapActivity::loop() -- not in ActivityManager's render
// task -- so a rung 6 redraw owns the loop task for 3 to 3.9 s, and an SX126x
// holds exactly one packet. Everything after the first arrival inside that
// window was lost (parent docs/TODO.md, T-2023 and T-2019).
//
// Three properties this arrangement has to keep, and the reason for each:
//
//   Core 0. ActivityManager pins its render task to core 1 and the Arduino
//   loop task runs there too, so a radio task on core 0 is not behind either
//   of them for CPU. Priority 3 sits above the render task (1), equal to the
//   loop task (kLoopTaskPriority; a static_assert keeps it so), and far
//   below the BLE host's tasks, which must not be delayed by a radio read.
//
//   It never touches storage, the panel or the console. SdFat is not
//   thread-safe (lib/hal/HalStorage.cpp) and neither is an activity, so the
//   task reads the chip and queues the bytes; loop() does the printing. That
//   also keeps the "a received payload is attacker-controlled text" handling
//   in one place.
//
//   One mutex owns the chip. The SPI *bus* needs no new lock -- SD and the
//   radio share the global SPI object on this board (BoardConfig.h,
//   LILYGO_T5S3 has separateSpi=false), Arduino's SPI takes a real mutex per
//   transaction (esp32-hal-spi.c, SPI_MUTEX_LOCK; CONFIG_DISABLE_HAL_LOCKS is
//   not set in the pinned framework) and SdFat in SHARED_SPI mode releases CS
//   at the end of every card operation (SdSpiCard.cpp, readSectors -> readStop
//   -> spiStop). What is NOT protected by any of that is RadioLib's own chip
//   state and this class's rssi_/snr_ members, so every call into LoraRadio --
//   from the task and from the console alike -- happens under gLoraMutex.
static SemaphoreHandle_t gLoraMutex = nullptr;
static SemaphoreHandle_t gLoraWake = nullptr;
static QueueHandle_t gLoraRxQueue = nullptr;
static TaskHandle_t gLoraServiceTask = nullptr;

// **Intent, not state.** True when somebody asked the radio to listen; what the
// chip is actually doing is `lora.listening()`, and the two drift apart on
// every path that takes the radio out of receive without saying so -- a failed
// re-arm after a transmit, a carrier for a meter reading, the oscillator test.
// Keeping them as one flag was the first version of this code, and a review
// found four ways to strand it: the radio goes deaf while LORA_STATE reports
// health, which is the one failure this path must never produce.
//
// The service task closes the gap instead of trusting either: every pass, if
// the intent says listen and the chip is not listening, it re-arms and counts
// it. MeshCore carries the same watchdog in Dispatcher::loop() (cited in
// docs/lora-bringup.md, secondhand -- no local checkout).
//
// It also decides whether the task ticks at all: with nothing wanted it blocks
// forever, so a devel build whose radio was never turned on costs no power.
//
// This one and gLoraTxInFlight are the only two pieces of radio state that are
// `volatile`, because they are the only two the task reads **outside** the
// mutex -- it has to decide how long to wait before it can take a lock. Every
// other flag and counter here is plain, guarded by the mutex.
static volatile bool gLoraListenWanted = false;

// How often the watchdog above had to put the radio back into receive. A
// non-zero value on the bench is a finding, not noise: it names a path that
// stops reception without restoring it. Under the mutex like the counters
// above.
static uint32_t gLoraRearmCount = 0;

// Sends that never reported TxDone and had to be abandoned. Same reasoning.
static uint32_t gLoraTxTimeouts = 0;

// A send started by the service task and not yet finished. Its own flag rather
// than lora.transmitting(): the task reads this outside the chip mutex to
// decide whether to tick, and reaching into LoraRadio there would race a
// console CMD:LORA OFF deleting the object under it. Only the service task
// writes it, always under the lock.
static volatile bool gLoraTxInFlight = false;
static unsigned long gLoraTxStartedMs = 0;

// How long a send may stay on air before the task gives up on it. Generous on
// purpose: time on air at a slow spreading factor on a narrow bandwidth runs
// into seconds, and cutting a legitimate send short would look like a link
// failure. This bound exists for a chip that missed its own TxDone, not for a
// slow one.
static constexpr unsigned long kLoraTxTimeoutMs = 30000;

// The pong payload lives here rather than on the task's stack: a 64-byte frame
// plus snprintf's float formatting is the deepest this task's 4 kB gets, and
// the buffer is only ever touched under the chip mutex.
#ifdef ENABLE_LORA_CMD
static char gLoraPongPayload[64];
#endif

// Set false by CMD:LORA ISR OFF, to prove the tick alone still delivers. Like
// the counters, only ever touched under the mutex.
// **The tick is not a fallback nobody exercises**: a missed DIO1 edge would
// leave the radio deaf while listening() still reports health, which is the
// worst failure this path can have, so there is a way to test the path that
// catches it.
static bool gLoraIsrWanted = true;

// How long the service task waits for DIO1 before looking at the pin anyway.
// 100 ms against a packet whose time on air is about 150 ms at SF8/62.5 kHz:
// short enough that a missed interrupt costs no packet, long enough that a
// listening radio wakes the CPU ten times a second and not more.
static constexpr uint32_t kLoraServiceTickMs = 100;

// One received packet, as the service task read it. Sized to the same 64 bytes
// the old loop()-side buffer used.
struct LoraRxEvent {
  uint32_t arrivedMs;  // when the task read it, not when loop() got to print it
  int16_t length;      // -1: a packet arrived damaged
  int16_t error;
  float rssi;
  float snr;
  float freqErrorHz;
  bool pongStarted;
  uint8_t data[64];
};

// Depth 8. The queue exists so the radio can be re-armed without waiting for
// loop(), and 8 covers a full 3.9 s render at the bench's 1.2 s packet spacing
// with room to spare. A full queue rejects the **incoming** event, so what is
// lost is the newest console line rather than a packet -- by the time anything
// is queued the chip is already listening again. (An earlier comment here said
// "the oldest", which is not what xQueueSend does.)
static constexpr size_t kLoraRxQueueDepth = 8;

// Counted rather than ignored: a drop here means the console fell behind, and
// on a bench that counts packets the difference between "not heard" and "heard
// but not printed" is the entire finding. Read and written from both tasks and
// deliberately not under the chip mutex -- the queue send happens outside it --
// so the two accesses are atomic builtins rather than a plain load and store.
static uint32_t gLoraRxQueueDrops = 0;

// RAII around the chip mutex. Every path into LoraRadio takes it -- grep for
// `lora.` and each hit is either inside the service task's locked section or
// under the lock the CMD:LORA handler takes for its whole body.
// Recursive, for the same reason HalStorage's is (lib/hal/HalStorage.cpp): the
// entry points lock themselves so a caller cannot forget, and the console holds
// the lock across its whole body before calling them. **The re-entry is the
// console's**, not the sleep path's -- CMD:LORA OFF holds this lock and then
// calls loraStop(), which takes it again; deep sleep and the two restarts call
// loraStop() without holding it and would not deadlock on a plain mutex. An
// earlier version of this comment named the sleep path, which was wrong.
class LoraLock {
 public:
  LoraLock() {
    if (gLoraMutex != nullptr) xSemaphoreTakeRecursive(gLoraMutex, portMAX_DELAY);
  }
  ~LoraLock() {
    if (gLoraMutex != nullptr) xSemaphoreGiveRecursive(gLoraMutex);
  }
  LoraLock(const LoraLock&) = delete;
  LoraLock& operator=(const LoraLock&) = delete;
};

// Interrupt context. Gives the semaphore and nothing else: reading the packet
// means SPI, SPI means a mutex, and a mutex may not be taken in an ISR.
static void IRAM_ATTR loraDio1Isr() {
  // Null-checked, unlike an ordinary give: if the semaphore failed to allocate
  // at boot the console still runs (the radio just never gets serviced), and
  // giving a null handle from interrupt context would turn an out-of-memory
  // boot into a crash on the first packet.
  if (gLoraWake == nullptr) return;
  BaseType_t higherPriorityWoken = pdFALSE;
  xSemaphoreGiveFromISR(gLoraWake, &higherPriorityWoken);
  if (higherPriorityWoken == pdTRUE) portYIELD_FROM_ISR();
}

// Three words for three answers. `unknown` is the one that matters: it means
// the test could not be run, not that it failed, and a bench that reads it as
// a pass or a fail is reading a number nobody measured.
#ifdef ENABLE_LORA_CMD
static const char* loraOscText(LoraRadio::OscillatorVerdict v) {
  switch (v) {
    case LoraRadio::OscillatorVerdict::Started:
      return "ok";
    case LoraRadio::OscillatorVerdict::Failed:
      return "FAILED";
    default:
      return "unknown";
  }
}
#endif  // ENABLE_LORA_CMD

// Ends whatever the radio was doing, in one place.
//
// **Every path out of transmitting goes through here**, which is the shape
// MeshCore's `RadioLibWrapper::idle()` has for the same reason: a stop, a
// reconfigure and a failed start each leave the chip somewhere, and a state
// that is cleared on only some of those paths is the bug. Reviewed
// 2026-09-18, before this existed: `CMD:LORA OFF` during an async pong left
// `gLoraTxInFlight` true forever, because `lora.end()` destroyed the chip's
// own flag while the service task's early return on `!ready()` never reached
// the line that clears ours. The task then ticked every 100 ms for the rest of
// the session and `LORA_STATE` reported `tx_air=1` on a radio that was off.
//
// It deliberately does NOT touch gLoraListenWanted. That is the caller's
// intent, not the chip's state, and the service task's watchdog is what puts
// receive back -- see loraServiceStep().
static void loraEndRadioActivity() {
  if (lora.ready() && lora.transmitting()) lora.abortTransmit();
  gLoraTxInFlight = false;
}

// Records what the caller wants the radio to be doing and kicks the task, so a
// radio that just started listening is serviced now rather than at the end of
// the previous wait.
static void loraWantListening(bool wanted) {
  gLoraListenWanted = wanted;
  if (gLoraWake != nullptr) xSemaphoreGive(gLoraWake);
}

#ifdef ENABLE_LORA_CMD
// Prints a received payload without trusting it. Anything off the air is
// attacker-controlled text on a device whose console a stranger can also reach
// (parent docs/TODO.md, T-222), so control bytes never reach the terminal.
static void loraPrintPayload(const LoraRxEvent& event) {
  char text[65];
  size_t out = 0;
  const size_t length = event.length > 0 ? static_cast<size_t>(event.length) : 0;
  for (size_t i = 0; i < length && out < sizeof(text) - 1; ++i) {
    const uint8_t b = event.data[i];
    text[out++] = (b >= 0x20 && b < 0x7F) ? static_cast<char>(b) : '.';
  }
  text[out] = '\0';
  // The frequency error is the oscillator's answer at the other end of the
  // link: it is what the receiver had to absorb inside its bandwidth, and it
  // does not depend on distance -- which makes the desk a valid place to ask.
  //
  // at= is the service task's millis(), not this line's: a render can hold the
  // console for seconds after the packet was already read and answered, and a
  // bench that timed arrivals by when they printed would be measuring the
  // panel. Every other number here was captured with the packet.
  logSerial.printf("LORA_RX:at=%lu len=%u rssi=%.1f snr=%.1f ferr=%.0fHz text=%s\n",
                   static_cast<unsigned long>(event.arrivedMs), static_cast<unsigned>(length),
                   static_cast<double>(event.rssi), static_cast<double>(event.snr),
                   static_cast<double>(event.freqErrorHz), text);
}
#endif  // ENABLE_LORA_CMD

#ifdef ENABLE_LORA_MESH
// Defined further down, with the rest of the mesh node -- it needs `lora` and
// loraStop() needs it, so one of the two has to be forward declared.
static void meshStop();
#endif

// Starts the radio: rail first, then the chip. Kept apart from the rail call
// because the rail is shared with the GNSS receiver and this must not be the
// thing that turns that off (t5s3RailHold above).
static bool loraStart() {
  LoraLock lock;
  if (lora.ready()) return true;
  if (gLowVoltShed) {
    LOG_INF("LORA", "not starting: shed by the low-voltage ladder until external power");
    return false;
  }
  if (!t5s3RailHold(kRailUserLora, true)) return false;

  // The datasheet's power-on timing is tens of microseconds, but the rail here
  // goes through an I2C expander write and a regulator, and the GNSS bring-up
  // measured its own part needing time after the same switch.
  delay(10);

  if (!lora.begin(kT5S3LoraPins, gLoraConfig)) {
    t5s3RailHold(kRailUserLora, false);
    return false;
  }

  // Attached even when the ISR is not wanted, and then detached, rather than
  // conditionally attached: one place decides, and CMD:LORA ISR reads back
  // what is actually armed instead of what somebody meant to arm.
  lora.setPacketAction(loraDio1Isr);
  if (!gLoraIsrWanted) lora.clearPacketAction();
  return true;
}

static void loraStop() {
  LoraLock lock;
#ifdef ENABLE_LORA_MESH
  // Before the chip goes away under it.
  meshStop();
#endif
  loraWantListening(false);
  loraEndRadioActivity();

  // Before end(), because end() parks the chip by holding NRESET low -- and
  // that line moving with an interrupt still armed on DIO1 is a wake for a
  // packet that does not exist.
  lora.clearPacketAction();
  lora.end();
  gLoraPongMode = false;
  gLoraPingWaiting = false;

  // Drive the reset line here as well, and unconditionally. LoraRadio::park()
  // returns immediately when the object never started -- which is exactly the
  // state after a reboot that left a live radio behind, because the expander
  // holds the rail through a reset while LORA_RST reverts to an undriven
  // input. Without this line, CMD:LORA OFF would print OK and change nothing
  // on a board whose radio is powered and out of reset on the card's bus.
  pinMode(T5S3_LORA_RST, OUTPUT);
  digitalWrite(T5S3_LORA_RST, LOW);

  if (!t5s3RailHold(kRailUserLora, false)) {
    // The rail is shared, so a failure here is a battery problem rather than a
    // data one -- but it must not be silent, because LORA_STATE prints the
    // software mask and would then disagree with the hardware.
    LOG_ERR("LORA", "rail release failed -- expander did not answer");
  }
}

#ifdef ENABLE_LORA_CMD
// Applies a changed wire setting to a running radio. Re-begin() rather than a
// setter: one place decides the whole configuration, and a radio configured
// half by begin() and half by setOutputPower() is how a link test starts lying
// about what it measured.
//
// Restores what the radio was doing, which the first version of this did not:
// after a power change the board silently stopped listening, and in a range
// test a responder that has gone deaf looks exactly like a link that has run
// out of range.
static bool loraReconfigure() {
  LoraLock lock;
  if (!lora.ready()) return true;  // nothing running; the new value applies at the next ON

  // **No `wasListening` snapshot.** An earlier version took one here and used
  // it to decide what to restore, which is reading the chip's state to find
  // the caller's intent -- the exact conflation this design exists to avoid.
  // Found in review 2026-09-18: during an async pong the chip is not
  // listening, so a POWER or SF command mid-transmit restored "not listening"
  // and left `pong=1` on a radio that had gone deaf. MeshCore does not keep
  // such a snapshot either; every config change there drops to `idle()` and
  // the loop re-arms receive.
  loraEndRadioActivity();
  lora.clearPacketAction();
  lora.end();
  if (!lora.begin(kT5S3LoraPins, gLoraConfig)) {
    gLoraPongMode = false;
    loraWantListening(false);
    return false;
  }
  // The interrupt belongs to the RadioLib module the begin() above replaced, so
  // it has to be attached again. Forgetting this is a radio that still answers
  // every console command and never reports a packet until the next tick.
  lora.setPacketAction(loraDio1Isr);
  if (!gLoraIsrWanted) lora.clearPacketAction();

  // The intent is untouched, so the watchdog in loraServiceStep() puts receive
  // back on its next pass -- within one tick. Re-arming here as well only
  // closes that tick, and its failure is not fatal: the watchdog retries and
  // counts, which is more than this return value could say.
  if (gLoraListenWanted) lora.startListening();
  return true;
}
#endif  // ENABLE_LORA_CMD

#ifdef ENABLE_LORA_MESH
// The mesh node, and everything MeshCore needs handed to it.
//
// **Mesh mode and the bring-up console are exclusive, and that is deliberate.**
// An SX126x holds one received packet; two owners polling it is two readers of
// a one-slot buffer. So `CMD:LORA MESH ON` hands the chip to the Dispatcher for
// the duration and the PING/PONG path is refused meanwhile, rather than both
// being half-available. The raw console stays because it is the instrument that
// answers "is this radio alive at all", which a protocol cannot answer.
static LoraMeshRadio gMeshRadio(lora);
static ArduinoMillis gMeshMillis;
static StdRNG gMeshRng;

// A clock that counts from an arbitrary epoch until something sets it. The
// board has a PCF85063 and a GNSS receiver that both know better, and wiring
// either into this is a later pass -- what it costs today is that our own
// adverts carry a timestamp nobody can date. It is *our* adverts only: a peer's
// timestamp is theirs, and the age this device shows is computed from its own
// uptime for exactly this reason (src/lora/LoraPeerTable.h, heardUptimeMs).
static VolatileRTCClock gMeshRtc;

// Sixteen packets. MeshCore's own companion builds use 16 to 32; this node
// originates one advert at a time and forwards nothing, so the pool only has to
// absorb a burst of inbound. Static, not heap: a pool a stranger in radio range
// can drive is a pool that must not be able to grow.
static StaticPoolPacketManager gMeshPackets(16);
static SimpleMeshTables gMeshTables;
static PresenceMesh gMesh(gMeshRadio, gMeshMillis, gMeshRng, gMeshRtc, gMeshPackets, gMeshTables);

static bool gMeshRunning = false;

// What our advert calls us. Two or three letters is what the map markers use;
// this is longer because it is what another MeshCore node shows in a contact
// list, where an acronym means nothing. Defaults from the public key at
// MESH ON, so two boards on a bench are never both called the same thing.
static char gMeshNodeName[21] = {0};

// Seconds between automatic adverts, 0 = off.
//
// **Off is the default and that is a security decision, not a stub.** An advert
// is a plaintext broadcast of this device's name and position to anyone in
// range, readable by any MeshCore node; a lost or stolen device that beacons is
// a rider's track handed to whoever holds it (parent docs/lora.md, "Security of
// the mesh channel"). The rider turns it on, the same rule tile freshness
// follows.
static uint32_t gMeshBeaconSec = 0;

// What the cadence row means, the three states it drives and where the numbers
// come from now live in `lora/BeaconPolicy.h`, which is the arithmetic with no
// clock, no radio and no settings in it -- and therefore the part a host test
// can see. This file keeps the side effects: reading the time, asking for the
// position, sending, and writing the row.

// How long a BLE position stays usable after the last packet that changed it.
//
// The phone writes at 1 Hz, so thirty seconds is thirty missed writes -- long
// enough that a hiccup in the link does not blank the beacon, short enough
// that a phone left behind in a hut stops speaking for its owner within half
// a minute. Read off the phone's own cadence, not measured.
static constexpr uint32_t kMeshBlePosMaxAgeMs = 30000;

// What the last advert said, so the next one can decide whether it has news.
static bool gMeshBeaconEverSent = false;
static unsigned long gMeshLastSentMs = 0;
static int32_t gMeshLastSentLatE7 = 0;
static int32_t gMeshLastSentLonE7 = 0;
static bool gMeshLastSentHadFix = false;

// Where the rider stopped, and when.
//
// **The anchor is not the last position sent.** That one answers "does the
// group know where I am"; this one answers "have I stopped", and they move at
// different times -- a rider who walks 60 m and halts has an unchanged
// last-sent position and a brand new stop. Re-anchored whenever the fix
// leaves kSettleRadiusM, which is also what clears the announced latch.
//
// Not reset by meshStart(): the schedule survives the screen gate, and a stop
// does not stop being a stop because the rider opened Home.
// What the last advert that actually went out was for. Mirrors the `tx` row's
// detail column so a console reading and the file cannot disagree.
static LoraTxReason gMeshLastTxReason = LoraTxReason::None;

static bool gMeshSettleValid = false;
static bool gMeshSettledAnnounced = false;
static unsigned long gMeshSettleSinceMs = 0;
static int32_t gMeshSettleLatE7 = 0;
static int32_t gMeshSettleLonE7 = 0;

// When the file log last recorded a declined transmit. **Deliberately not
// `gMeshLastSentMs`**: that one anchors the hourly silence cap, and writing a
// log stamp into it would postpone the parked heartbeat for as long as the
// rider stood still. One number per question.
static bool gMeshDeclineLogged = false;
static unsigned long gMeshLastDeclineLogMs = 0;

#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
// One heard position on its way to the group layer.
//
// **It goes through a queue because of which task is which.** onAdvertRecv()
// runs on the radio task, and MapGroup::groupPosition() writes a black box row
// to the SD card and reads a roster the UI task edits. A card write inside the
// radio service loop costs packets -- an SX126x holds exactly one -- and
// touching the roster from two tasks is a race. So the radio task copies four
// numbers and returns; loop() does the rest, which is the same split the
// console's receive path already uses.
struct MeshPositionEvent {
  uint8_t pubKey[32];
  int32_t latE6;
  int32_t lonE6;
  uint32_t advertUtc;
};
static QueueHandle_t gMeshPosQueue = nullptr;
static uint32_t gMeshPosDrops = 0;

// Runs on the radio task. Copies and leaves.
static void meshPositionHook(const uint8_t pubKey[32], int32_t latE6, int32_t lonE6, uint32_t advertUtc) {
  if (gMeshPosQueue == nullptr) return;
  MeshPositionEvent ev;
  memcpy(ev.pubKey, pubKey, sizeof(ev.pubKey));
  ev.latE6 = latE6;
  ev.lonE6 = lonE6;
  ev.advertUtc = advertUtc;
  // Never blocks: a full queue costs one position, and a radio task waiting
  // here would cost packets, which is the thing the queue exists to avoid.
  if (xQueueSend(gMeshPosQueue, &ev, 0) != pdTRUE) ++gMeshPosDrops;
}
#endif  // ENABLE_GROUP_MARKERS

#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
// The radio's own file log. Same split as the position queue above and for a
// harder reason: an SD write takes HalStorage's mutex, the card shares the SPI
// bus with the radio, and the radio task is inside the chip mutex when it
// notices anything worth writing. Writing from there would put a card
// transaction inside a radio critical section on one bus -- so the radio task
// copies and the loop task writes (`lora/LoraEventLog.h`).
static QueueHandle_t gLoraLogQueue = nullptr;
static uint32_t gLoraLogDrops = 0;

// Callable from either task. Never blocks: a full queue costs a diagnostic
// line, and a radio task waiting here would cost packets.
static void loraLogPost(const LoraLogEvent& ev) {
  if (gLoraLogQueue == nullptr) return;
  if (xQueueSend(gLoraLogQueue, &ev, 0) != pdTRUE) ++gLoraLogDrops;
}

// Convenience for the rows that carry nothing but a kind.
static void loraLogSimple(LoraLogKind kind, uint32_t cadenceSec = 0, LoraTxDecline decline = LoraTxDecline::None) {
  LoraLogEvent ev{};
  ev.kind = kind;
  ev.cadenceSec = cadenceSec;
  ev.decline = decline;
  ev.uptimeMs = millis();
  loraLogPost(ev);
}

static uint32_t meshWallClockUtc() {
  // **Read-only now.** It used to set gMeshRtc on every call, which zeroed
  // that clock's accumulator every loop iteration and left gMeshRtc.tick()
  // doing nothing -- the dedup hazard the tick exists for then rested
  // entirely on this function being called often enough.
  //
  // Nothing needs gMeshRtc to be current except createAdvert(), and
  // meshSendAdvert() stamps it immediately before every send through
  // meshNextAdvertStamp(). So the one place that needs it sets it, and the
  // tick keeps counting in between.
  return deviceWallClockUtc();
}

// This run's identity, so a row can be told from one written before the last
// reboot.
//
// **The group layer's id when it exists, and that is the point**: the black box
// stamps the same number, so a row in one file joins a row in the other by
// eye. Without that layer the radio still needs an id, and the fallback is the
// same recipe for the same reason (MapGroup::bootId() has it in full): never
// zero, and the low bits of micros() mixed upward so two boots a millisecond
// apart cannot collide.
static uint32_t loraLogBootId() {
#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  return MapGroup::bootId();
#else
  static uint32_t id = 0;
  if (id == 0) {
    const uint32_t us = static_cast<uint32_t>(micros());
    id = (us << 11) ^ (us >> 7) ^ 0x9e3779b9u;
    if (id == 0) id = 1;
  }
  return id;
#endif
}
#endif  // ENABLE_LORA_MESH

// Who currently wants the radio up. The radio runs while this is non-zero and
// is parked the moment it reaches zero.
//
// **Two holders, and they are deliberately not equal.** The screen holder is
// the product rule: the map or the LoRa list is open, and the rider has
// allowed the radio at all (`loraMeshOn`). The console holder is the bench
// instrument: `CMD:LORA MESH ON` forces the radio up on any screen and
// **ignores `loraMeshOn`**, because bring-up on a fresh card has to be
// possible before anything has been enabled through a UI.
//
// That asymmetry is written down rather than left to be discovered: the devel
// console can do a thing the product cannot, which is the whole point of it
// being compiled out of every release build.
enum : uint8_t {
  kMeshHolderScreen = 1 << 0,
  kMeshHolderConsole = 1 << 1,
};
static uint8_t gMeshHolders = 0;

// The floor under that interval, in seconds.
//
// 70 is not a round number: a ~100-byte MeshCore packet at this channel's
// settings (SF8, BW 62.5 kHz) is 615 to 714 ms of airtime depending on the
// preamble, so one packet a minute is 1.1 % duty cycle and one every 70 seconds
// is the first cadence that fits under a 1 % sub-band. Which sub-band 869.618
// MHz actually sits in is still open -- Meshtastic's own region table puts
// EU_868 at 10 %, which would make this very conservative, and no primary ETSI
// reading has been done (parent docs/TODO.md, T-285). So the floor is set by
// the stricter of the two candidates until somebody reads the standard.
static constexpr uint32_t kMeshBeaconMinSec = 70;

// Sends one advert, with the receiver's position when it has one.
//
// **No fix means no coordinate, never a zero.** 0,0 is a place in the Atlantic,
// and the difference between "has not told us" and "is at 0,0" is one this
// whole layer keeps (docs/group-markers.md). Takes the chip mutex because it
// touches Dispatcher state the service task also walks; it starts no transmit
// itself -- the packet is queued and the service task puts it on the air.
// Where this device thinks it is, from whichever radio is supplying it.
//
// **The advert used to read `gnss.fix()` and nothing else, which was wrong on
// every default board.** `mapGnssPosition` defaults to 0, meaning the map
// takes its position from the phone over BLE -- so on a stock device the
// receiver has no fix, the advert carried no coordinate, and the beacon then
// decided it had no news and fell back to one nameplate an hour. Spotted by
// the maintainer 2026-10-23, after a bench run where board A sent twice in
// four minutes with a 70 s cadence armed.
//
// **One source, chosen the way the map chooses it**, because the group must
// not be told something different from what the rider is looking at. The map
// can additionally be pushed to BLE by the acquisition screen
// (`forcePhonePosition_`); that is a per-session UI state and is deliberately
// not read here -- this runs outside any activity, and a beacon that changed
// source depending on which screen was open would be a third rule nobody
// could predict.
//
// Returns degrees * 1e7, the scale everything else on this device stores.
static bool meshSelfPosition(int32_t& latE7, int32_t& lonE7, uint16_t* accuracyM = nullptr) {
  // Unstated until a source says otherwise, so a caller that gets no figure
  // behaves exactly as it did before accuracy existed here.
  if (accuracyM != nullptr) *accuracyM = MapFixTrust::kAccuracyUnstated;
#ifdef FREEINK_CAP_GNSS
  if (SETTINGS.mapGnssPosition != 0) {
    const GnssFix& fix = gnss.fix();
    if (!fix.valid || fix.quality == 0) return false;
    latE7 = static_cast<int32_t>(fix.latitude * 1e7);
    lonE7 = static_cast<int32_t>(fix.longitude * 1e7);
    // **Left unstated, and that is the finding rather than an omission.**
    // This receiver reports no accuracy in any protocol and cannot be made
    // to, and HDOP cannot stand in for one: a 16 h ride of 12,026 fixes found
    // 2.2 % of consecutive pairs physically implausible at a median HDOP of
    // 2.3, with the four biggest jumps sitting just under the line that would
    // have broken the marker's ring. Geometry does not see multipath
    // (`activities/map/../../docs/marker-fix-trust.md`, "A ride says HDOP
    // misses what the rider sees"). A number that misses the cases it exists
    // to catch is worse than no number, so the move threshold stays flat
    // here.
    return true;
  }
#endif

  freeink::PositionUpdate update;
  if (!freeink::BlePositionServer::getInstance().getLatest(update)) return false;

  // **`getLatest()` answers with the last packet ever received, not with a
  // current one.** A phone that walked out of range leaves its last position
  // sitting there for the rest of the boot, and broadcasting that as our own
  // would be the device claiming a position fresher than it is -- the one
  // thing the group layer promises never to do (`group-markers.md`). There is
  // no receive timestamp in the packet, and the connection flag cannot stand
  // in for one: `connIntervalMs()` is cleared only by NimBLE's disconnect
  // callback, and a link that died without it read as connected for hours
  // (firmware CLAUDE.md, "Before acting on a telemetry counter"). So this
  // stamps its own clock the first time it sees a packet it has not seen
  // before, exactly like MapGroup stamps `recvUtc`.
  static uint8_t lastSeq = 0;
  static uint32_t lastUtc = 0;
  static uint32_t lastChangeMs = 0;
  static bool everSeen = false;
  if (!everSeen || update.seq != lastSeq || update.utc != lastUtc) {
    lastSeq = update.seq;
    lastUtc = update.utc;
    lastChangeMs = millis();
    everSeen = true;
  }
  if ((millis() - lastChangeMs) > kMeshBlePosMaxAgeMs) return false;

  latE7 = update.lat;
  lonE7 = update.lon;
  // The phone's own fused figure, and the only honest accuracy this device
  // ever sees. kAccuracyUnstated when it reported none.
  if (accuracyM != nullptr) *accuracyM = update.accuracyM;
  return true;
}

// `why` goes in the log row and nowhere else. Defaulted to Manual because the
// two callers that are not the beacon -- the screen's button and the console
// -- are exactly the ones that have no rule behind them, so the default is
// the truth rather than a placeholder.
// The timestamp the next advert will carry: `want`, or one second past the
// last one we sent if `want` is not strictly greater.
//
// Two bugs share this fix. A repeated payload is dropped by every receiver
// that still remembers its hash, and a stamp that moves backwards makes this
// node's newest advert look older than one a peer already holds. Both are
// reachable: without a clock the stamp is derived from uptime, and with one it
// comes from whichever source answered last, which can disagree.
//
// Caller must hold LoraLock -- the only caller is meshSendAdvert(), which does.
static uint32_t meshNextAdvertStamp(uint32_t want) {
  static uint32_t lastStamp = 0;
  if (want <= lastStamp) want = lastStamp + 1;
  lastStamp = want;
  return want;
}

const char* loraAdvertResultText(const LoraAdvertResult result) {
  switch (result) {
    case LoraAdvertResult::Sent:
      return "sent";
    case LoraAdvertResult::MeshOff:
      return "mesh off -- no screen is holding the radio up";
    case LoraAdvertResult::NoClock:
      return "no wall clock -- the device has had no time from GNSS or the phone";
    case LoraAdvertResult::PoolEmpty:
      return "packet pool empty";
    case LoraAdvertResult::TooLong:
      return "encoded advert is over the size limit";
  }
  return "unknown";
}

// `allowNoClock` is the pairing escape hatch, and it is **only ever true for a
// deliberate press**: the screen's "Announce me now" and the console's ADVERT.
//
// The clock guard exists because a bogus timestamp made a receiver hide the
// sender's marker (2026-10-23, docs/lora-mesh.md). That harm needs a position:
// PresenceMesh::onAdvertRecv() only reaches the position layer when the advert
// carries lat/lon, and the heard-node table ages rows from the local millis()
// that stamped them. So an advert with **no position** cannot be mis-dated,
// and it is exactly what pairing needs -- a key and a name.
//
// The beacon never gets this. Without a clock our timestamp is seconds since
// boot, and a device that reboots then appears to jump backwards to a receiver
// that remembers it. One such frame when a rider asks for it is a fair price
// for being able to pair indoors; a stream of them on a shared public channel
// is not.
static LoraAdvertResult meshSendAdvert(LoraTxReason why = LoraTxReason::Manual, bool allowNoClock = false) {
  LoraLock lock;
  if (!gMeshRunning) return LoraAdvertResult::MeshOff;

  // **No wall clock, no transmit.** Checked here rather than only at the
  // beacon because there are three callers -- the console, the screen's
  // "announce me now" and the cadence -- and a bench advert with a bogus
  // timestamp poisons a real receiver exactly as thoroughly as an automatic
  // one. See meshWallClockUtc().
  const uint32_t wallUtc = meshWallClockUtc();
  if (wallUtc == 0 && allowNoClock) {
    // **Force the stamp to move.** MeshCore hashes the whole advert payload
    // and a receiver silently drops a hash it has seen
    // (meshcore SimpleMeshTables::wasSeen). Without a clock the stamp is a
    // deterministic function of uptime and the Ed25519 signature is
    // deterministic too, so two presses in one second -- or a reboot and a
    // press at the same uptime -- build a byte-identical frame that the peer
    // we are trying to pair with throws away. Same reason MeshCore itself
    // carries getCurrentTimeUnique(), which createAdvert() does not call.
    gMeshRtc.setCurrentTime(meshNextAdvertStamp(gMeshRtc.getCurrentTime()));
    // Identity only. hasLoc is forced false below, so nothing in this frame
    // can be placed on anybody's map, which is what makes an unknown
    // timestamp harmless here.
    const PresenceMesh::AdvertResult pairResult = gMesh.sendSelfAdvert(gMeshNodeName, false, 0, 0);
    LoraLogEvent pairEv{};
    const bool pairSent = pairResult == PresenceMesh::AdvertResult::Sent;
    pairEv.kind = pairSent ? LoraLogKind::AdvertTx : LoraLogKind::TxDeclined;
    pairEv.decline = pairSent ? LoraTxDecline::None : LoraTxDecline::PoolEmpty;
    pairEv.txReason = pairSent ? why : LoraTxReason::None;
    snprintf(pairEv.name, sizeof(pairEv.name), "%s", gMeshNodeName);
    pairEv.hasLoc = false;
    pairEv.uptimeMs = millis();
    loraLogPost(pairEv);
    if (pairSent) {
      gMeshLastTxReason = why;
      gMeshLastSentMs = millis();
      gMeshLastSentHadFix = false;
      // **gMeshBeaconEverSent stays untouched.** It is the beacon's own
      // "have I ever introduced myself properly" flag, and BeaconPolicy only
      // ever sends Reason::First while it is false. Setting it from a
      // clockless pairing frame -- which carries no position and no real time
      // -- made a device that then received a clock skip its first real
      // advert and fall through to the one-hour keepalive.
      return LoraAdvertResult::Sent;
    }
    return pairResult == PresenceMesh::AdvertResult::TooLong ? LoraAdvertResult::TooLong : LoraAdvertResult::PoolEmpty;
  }
  if (wallUtc == 0) {
    LoraLogEvent noclock{};
    noclock.kind = LoraLogKind::TxDeclined;
    noclock.decline = LoraTxDecline::NoClock;
    noclock.uptimeMs = millis();
    loraLogPost(noclock);
    return LoraAdvertResult::NoClock;
  }
  // Re-stamped on every send rather than seeded once at meshStart(). The
  // clock can arrive long after the radio did -- a phone connects, or the
  // receiver gets its date sentence -- and MeshCore's own tick() only counts
  // on from whatever it was last told. Setting it from the true clock here
  // costs nothing and is always right, including across the moment it first
  // appears.
  // Monotonic for the same reason the clockless path above is: a receiver
  // drops a repeated payload hash, and a stamp that goes backwards -- a phone
  // handing over a time behind the latched clock, say -- makes this node's
  // adverts look older than ones the peer already holds.
  gMeshRtc.setCurrentTime(meshNextAdvertStamp(wallUtc));

  int32_t latE7 = 0;
  int32_t lonE7 = 0;
  const bool hasLoc = meshSelfPosition(latE7, lonE7);
  // MeshCore's advert carries 1e6 degrees. The conversion lives here and
  // nowhere else, so the beacon's movement test and the packet can never be
  // comparing two different roundings of one position.
  const int32_t latE6 = latE7 / 10;
  const int32_t lonE6 = lonE7 / 10;
  const PresenceMesh::AdvertResult meshResult = gMesh.sendSelfAdvert(gMeshNodeName, hasLoc, latE6, lonE6);
  const bool sent = meshResult == PresenceMesh::AdvertResult::Sent;

  // Logged here rather than at the callers, because there are three of them --
  // the console, the screen's "announce me now" and the beacon -- and a
  // transmit that is not in the file is the one thing this log must never
  // miss. What it carries is what actually went out, position included: on a
  // walk the question "did my own coordinate ever leave the device" is as
  // common as "did I hear anybody".
  LoraLogEvent ev{};
  ev.kind = sent ? LoraLogKind::AdvertTx : LoraLogKind::TxDeclined;
  // PoolEmpty for both refusals the mesh can give: the log's vocabulary is a
  // file format and gains a value in its own pass, not in this one. The
  // console and the screen carry the exact cause today.
  ev.decline = sent ? LoraTxDecline::None : LoraTxDecline::PoolEmpty;
  ev.txReason = sent ? why : LoraTxReason::None;
  snprintf(ev.name, sizeof(ev.name), "%s", gMeshNodeName);
  ev.hasLoc = sent && hasLoc;
  ev.latE6 = latE6;
  ev.lonE6 = lonE6;
  ev.uptimeMs = millis();
  loraLogPost(ev);

  // **What the last advert said, recorded here rather than at the beacon.**
  // There are three callers -- the beacon, the screen's "announce me now" and
  // the console -- and until 2026-10-29 only the beacon moved these. So a
  // manual advert left `gMeshLastSentMs` where it was and the beacon then
  // spent a second packet one floor period after the *previous* automatic
  // one, with a fresh position already on the air. The duty cycle is per
  // device, not per mechanism, so the one place that actually transmits is
  // the one place that may record it.
  if (sent) {
    gMeshLastTxReason = why;
    gMeshLastSentMs = millis();
    gMeshLastSentHadFix = hasLoc;
    gMeshLastSentLatE7 = latE7;
    gMeshLastSentLonE7 = lonE7;
    gMeshBeaconEverSent = true;
  }

  switch (meshResult) {
    case PresenceMesh::AdvertResult::Sent:
      return LoraAdvertResult::Sent;
    case PresenceMesh::AdvertResult::TooLong:
      return LoraAdvertResult::TooLong;
    case PresenceMesh::AdvertResult::PoolEmpty:
      break;
  }
  return LoraAdvertResult::PoolEmpty;
}

// Brings the node up: radio first, then identity, then the Dispatcher.
//
// One function because there are three callers -- the console, the LoRa nodes
// screen and boot -- and three copies of this sequence is three places for the
// identity load to be forgotten. `persisted` reports whether the key reached
// the card, which the caller shows rather than swallows: a node whose key dies
// at the next boot still works today and is a different thing from one that
// does not.
static bool meshStart(bool& persisted) {
  LoraLock lock;
  persisted = false;
  if (gMeshRunning) {
    persisted = gMesh.identityPersisted();
    return true;
  }
  if (!loraStart()) return false;

  // **False here means do not run**, not "running without a card". The card
  // holds a key this device cannot re-derive, so a read that fails against a
  // file which exists is a reason to stay silent rather than to invent a new
  // identity on top of a good one (PresenceMesh::beginIdentity()).
  if (!gMesh.beginIdentity()) {
    loraStop();  // give the rail and the chip back; we took them just above
    return false;
  }
  persisted = gMesh.identityPersisted();

  gMeshRadio.setSpreadingFactor(gLoraConfig.spreadingFactor);
  gMesh.begin();
  gMeshRunning = true;

  // The console's own receive intent is dropped, so the watchdog in
  // loraServiceStep() cannot fight the Dispatcher over the chip once the mesh
  // hands it back at MESH OFF.
  loraWantListening(false);

  // The rider's name if they set one, otherwise derived from the key -- which
  // is the one thing that already differs between two boards on a bench, so
  // neither is ever nameless and they are never both called the same thing.
  if (SETTINGS.loraNodeName[0] != '\0') {
    snprintf(gMeshNodeName, sizeof(gMeshNodeName), "%s", SETTINGS.loraNodeName);
  } else {
    snprintf(gMeshNodeName, sizeof(gMeshNodeName), "EI-%02x%02x", gMesh.self_id.pub_key[0], gMesh.self_id.pub_key[1]);
  }

  // Seed the clock from the receiver when it already knows the time. Without
  // this the timestamp our adverts carry counts from MeshCore's own arbitrary
  // epoch, which is a number no other node can date -- and the board has a
  // GNSS receiver that supplies wall clock before it has a fix (docs/gnss.md).
  // It is not required for the mesh to work; it is required for the timestamp
  // to mean anything.
  // Seeded from whichever source has a real time, not from the receiver only:
  // on a default board the clock arrives over BLE with the position. Kept
  // correct afterwards by meshSendAdvert(), which re-stamps before every
  // packet -- this one only makes the node's first moments dateable.
  if (const uint32_t wallUtc = meshWallClockUtc(); wallUtc != 0) gMeshRtc.setCurrentTime(wallUtc);

#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  if (gMeshPosQueue == nullptr) gMeshPosQueue = xQueueCreate(8, sizeof(MeshPositionEvent));
  gMesh.setPositionHook(gMeshPosQueue != nullptr ? &meshPositionHook : nullptr);
#endif

  gMeshBeaconSec = SETTINGS.loraBeaconSec;

  if (gLoraLogQueue == nullptr) {
    gLoraLogQueue = xQueueCreate(12, sizeof(LoraLogEvent));
    // Once per boot, at the first time the radio comes up, and not in setup():
    // a device whose radio is never switched on has nothing to rotate, and
    // the clock is more likely to be set by now than it was at boot.
    LoraEventLog::rotate(meshWallClockUtc(), LoraEventLog::kKeepDays);
  }
  gMesh.setEventHook(gLoraLogQueue != nullptr ? &loraLogPost : nullptr);
  // **The first row of every session, and the one that makes the rest
  // readable.** Every silence below it is explained by the cadence this row
  // carries, which is why declines do not need a row of their own per tick.
  loraLogSimple(LoraLogKind::RadioUp, gMeshBeaconSec);
  // A decline only counts against the cadence inside one session.
  gMeshDeclineLogged = false;

  // **The send schedule is deliberately not reset here.** The radio now starts
  // and stops every time the rider opens and leaves the map, and an advert on
  // every entry would turn flipping between screens into a transmitter. What
  // carries across is gMeshLastSentMs: the floor is measured from the last
  // thing actually sent, not from the last time a screen opened.
  return true;
}

// The screen's view of the node. See src/lora/LoraPresence.h for why these
// copy rather than hand out a reference.
LoraPresenceStatus loraPresenceStatus() {
  LoraLock lock;
  LoraPresenceStatus out{};
  out.meshRunning = gMeshRunning;
  // **The live cadence while the radio runs, the stored one while it does
  // not.** gMeshBeaconSec is a cache loaded at meshStart() and zeroed at
  // meshStop(), so with the radio off it reads 0 -- and the Group screen then
  // showed "Never" for a device configured to beacon every 15 minutes, and
  // one press cycled from that 0 to 70 s and saved it, destroying the rider's
  // choice silently. Reading the setting when there is no running radio is
  // the same correction LORA_STATE already carries a few hundred lines down.
  //
  // It is deliberately not "always the setting": CMD:LORA BEACON is a bench
  // override that writes the cache only, and while the radio is up the cache
  // is what is actually on the air.
  out.beaconSec = gMeshRunning ? gMeshBeaconSec : SETTINGS.loraBeaconSec;
  out.advertsRejected = gMesh.advertsRejected();
  out.peerCount = gMesh.peers().count();
  out.identityPersisted = gMesh.identityPersisted();
  out.hasWallClock = meshWallClockUtc() != 0;
  snprintf(out.nodeName, sizeof(out.nodeName), "%s", gMeshNodeName);
  out.nowUptimeMs = millis();
  return out;
}

LoraPresenceIndicator loraPresenceIndicator() {
  // Deliberately unlocked -- see the declaration for why.
  return LoraPresenceIndicator{gMeshRunning, gMeshBeaconSec != 0};
}

size_t loraPresenceSnapshot(LoraPeer* out, size_t max) {
  LoraLock lock;
  const LoraPeerTable& peers = gMesh.peers();
  const size_t n = peers.count() < max ? peers.count() : max;
  for (size_t i = 0; i < n; ++i) out[i] = peers.at(i);
  return n;
}

bool loraPresenceSetMesh(bool on, bool& persisted) {
  persisted = false;
  SETTINGS.loraMeshOn = on ? 1 : 0;
  SETTINGS.saveToFile();

  // Called from the Group screen's row and the map menu's toggle
  // (MapActivity.cpp), both a rider's press, so the screen holder follows the
  // switch directly: turning the radio on means it is wanted now, and turning
  // it off means it is not.
  loraPresenceHoldRadio(on);
  if (on && !gMeshRunning) return false;
  persisted = gMesh.identityPersisted();
  return true;
}

bool loraPresenceSetBeacon(uint32_t seconds) {
  if (seconds != 0 && seconds < kMeshBeaconMinSec) return false;
  LoraLock lock;
  gMeshBeaconSec = seconds;
  SETTINGS.loraBeaconSec = static_cast<uint16_t>(seconds);
  SETTINGS.saveToFile();
  return true;
}

void loraPresenceSetName(const char* name) {
  LoraLock lock;
  snprintf(SETTINGS.loraNodeName, sizeof(SETTINGS.loraNodeName), "%s", name != nullptr ? name : "");
  SETTINGS.saveToFile();
  if (SETTINGS.loraNodeName[0] != '\0') {
    snprintf(gMeshNodeName, sizeof(gMeshNodeName), "%s", SETTINGS.loraNodeName);
  } else if (gMeshRunning) {
    // Cleared, so fall back to the key-derived default rather than going
    // nameless -- a blank name on the air is a row nobody can tell apart.
    snprintf(gMeshNodeName, sizeof(gMeshNodeName), "EI-%02x%02x", gMesh.self_id.pub_key[0], gMesh.self_id.pub_key[1]);
  }
}

LoraAdvertResult loraPresenceAdvertNow() {
  // The screen's row. A rider pressing it is pairing, so it may go out
  // without a clock -- identity only.
  return meshSendAdvert(LoraTxReason::Manual, /*allowNoClock=*/true);
}

// The one place the policy's vocabulary becomes the log file's. Kept here
// rather than in either header so neither side depends on the other: the
// policy is arithmetic and the log is a file format.
static LoraTxReason loraTxReasonFor(BeaconPolicy::Reason reason) {
  switch (reason) {
    case BeaconPolicy::Reason::First:
      return LoraTxReason::First;
    case BeaconPolicy::Reason::FixChanged:
      return LoraTxReason::FixChanged;
    case BeaconPolicy::Reason::Moved:
      return LoraTxReason::Moved;
    case BeaconPolicy::Reason::Settled:
      return LoraTxReason::Settled;
    case BeaconPolicy::Reason::Moving:
      return LoraTxReason::Moving;
    case BeaconPolicy::Reason::Keepalive:
      return LoraTxReason::Keepalive;
    case BeaconPolicy::Reason::NoClock:
    case BeaconPolicy::Reason::NoNews:
      break;
  }
  // Not reachable: both of those are Decline actions and never reach a send.
  return LoraTxReason::None;
}

// Decides whether this node has anything to say, and says it.
//
// **The rules are not here.** `BeaconPolicy::decide()` is the arithmetic --
// the floor, the three things that earn an advert, and the decline-row
// throttle -- with no clock, no radio and no settings in it, so a host test
// can argue with it (`lora/BeaconPolicy.h`). This function is the side
// effects: it reads the time and the position, calls that, and does what it
// says.
//
// Runs on the loop task, under the chip mutex taken inside meshSendAdvert().
static void meshBeaconTick() {
  if (!gMeshRunning || gMeshBeaconSec == 0) return;

  const unsigned long now = millis();

  // **A guard, not a rule.** The floor below is BeaconPolicy's to own and it
  // tests this again; this copy exists only to keep meshSelfPosition() off
  // every loop tick. That function carries static state -- it stamps when the
  // phone's sequence number last changed, which is what dates a BLE position
  // -- so how often it is called is observable, and a refactor that moved the
  // call earlier would quietly change what `kMeshBlePosMaxAgeMs` measures.
  if (gMeshBeaconEverSent && (now - gMeshLastSentMs) < gMeshBeaconSec * 1000UL) return;

  // The same source the advert will carry, asked once. **Not `gnss.fix()`:**
  // on a default board the position comes from the phone, and reading the
  // receiver here would decide "nothing has changed" about a number the
  // packet was never going to contain (meshSelfPosition()).
  int32_t latE7 = 0;
  int32_t lonE7 = 0;
  uint16_t accuracyM = MapFixTrust::kAccuracyUnstated;
  const bool hasFix = meshSelfPosition(latE7, lonE7, &accuracyM);

  // The stop detector, maintained here because this is the one place that
  // reads a position on a schedule. Resolution is one floor period, which is
  // all kSettleHoldFloors needs.
  if (!hasFix) {
    gMeshSettleValid = false;
    gMeshSettledAnnounced = false;
  } else if (!gMeshSettleValid ||
             PinGeo::distanceM(gMeshSettleLatE7, gMeshSettleLonE7, latE7, lonE7) > BeaconPolicy::kSettleRadiusM) {
    gMeshSettleValid = true;
    gMeshSettledAnnounced = false;
    gMeshSettleSinceMs = now;
    gMeshSettleLatE7 = latE7;
    gMeshSettleLonE7 = lonE7;
  }

  BeaconPolicy::Input in;
  in.hasSentEver = gMeshBeaconEverSent;
  in.sinceLastSentMs = static_cast<uint32_t>(now - gMeshLastSentMs);
  in.floorMs = gMeshBeaconSec * 1000UL;
  in.hasWallClock = meshWallClockUtc() != 0;
  in.hasFix = hasFix;
  in.lastSentHadFix = gMeshLastSentHadFix;
  // Computed only when both ends are real positions; the policy does not read
  // it otherwise, and PinGeo on a pair of zeroes would be an answer about
  // nothing.
  in.movedM =
      (hasFix && gMeshLastSentHadFix) ? PinGeo::distanceM(gMeshLastSentLatE7, gMeshLastSentLonE7, latE7, lonE7) : 0;
  in.accuracyM = accuracyM;
  in.stillForMs = gMeshSettleValid ? static_cast<uint32_t>(now - gMeshSettleSinceMs) : 0;
  in.settledAnnounced = gMeshSettledAnnounced;
  in.declineLoggedEver = gMeshDeclineLogged;
  in.sinceLastDeclineLogMs = static_cast<uint32_t>(now - gMeshLastDeclineLogMs);

  const BeaconPolicy::Decision decision = BeaconPolicy::decide(in);

  if (decision.action == BeaconPolicy::Action::Nothing) return;

  if (decision.action == BeaconPolicy::Action::Decline) {
    if (decision.logDecline) {
      // **Its own stamp, and `gMeshLastSentMs` must not be touched here.**
      // That one is what the hourly silence cap is measured from, so moving
      // it forward on a decline would postpone the parked heartbeat for as
      // long as the rider stood still -- which is exactly the case the
      // heartbeat exists for (an hour in a pub on a hike).
      loraLogSimple(LoraLogKind::TxDeclined, 0,
                    decision.reason == BeaconPolicy::Reason::NoClock ? LoraTxDecline::NoClock : LoraTxDecline::NoNews);
      gMeshLastDeclineLogMs = now;
      gMeshDeclineLogged = true;
    }
    return;
  }

  if (meshSendAdvert(loraTxReasonFor(decision.reason)) != LoraAdvertResult::Sent) {
    // Said out loud rather than retried on the next loop: a pool that cannot
    // give out a packet will not give one out 10 ms later either, and a silent
    // beacon is the failure this whole section exists to make visible.
    logSerial.printf("LORA_ERR:beacon advert not sent\n");
    return;
  }

  // What went out is recorded by meshSendAdvert(), which is the only place
  // that transmits. The one thing left here is the stop latch: a Settled
  // advert is one per stop, and the anchor moving is what re-arms it.
  if (decision.reason == BeaconPolicy::Reason::Settled) gMeshSettledAnnounced = true;
}

// The radio runs only while a screen that may use it is open.
//
// **Maintainer's rule, 2026-10-21, and it corrects an assumption in the first
// version.** On this device an open map is not "somebody is looking at the
// screen" -- it is the state the device lives in during a ride, pocket
// included. So the map (and this feature's own list) are exactly the times the
// radio is wanted, and everywhere else -- Home, settings, the browser -- it is
// not wanted at all: no transmit *and no receive*.
//
// That second half is the one that pays. A listening SX1262 costs 5.4 mA
// continuously against roughly 3 mA that a 30-second beacon adds
// (../../docs/lora.md, "What a beacon cadence costs"), so gating receive is
// most of the saving and gating transmit is almost none of it. The reason to
// gate transmit is airtime and privacy, not battery.
//
// `loraMeshOn` therefore means "the radio may be used", not "the radio is
// running". This decides when.
static void meshApplyHolders() {
  const bool wanted = gMeshHolders != 0;
  if (wanted == gMeshRunning) return;

  if (!wanted) {
    // Before loraStop(), so the row is posted while the radio is still the
    // thing that was running. The queue is drained on the loop task either
    // way, but the ordering in the file should read as it happened.
    loraLogSimple(LoraLogKind::RadioDown);
    // loraStop() stops the mesh, parks the chip with NRESET low so the card
    // gets its MISO back, and releases this user's claim on the shared
    // GNSS/LoRa rail -- the receiver keeps the rail up if it still wants it.
    loraStop();
    return;
  }
  bool persisted = false;
  if (!meshStart(persisted)) {
    LOG_ERR("LORA", "the radio was wanted and did not start: err=%d", lora.lastError());
    gMeshHolders = 0;  // nothing is holding a radio that is not there
  }
}

void loraPresenceHoldRadio(bool wanted) {
  // The rider's switch gates the screens and only the screens. A console hold
  // is a bench override and goes around it -- see the holder enum.
  if (wanted && SETTINGS.loraMeshOn == 0) wanted = false;

  if (wanted) {
    gMeshHolders |= kMeshHolderScreen;
  } else {
    gMeshHolders &= static_cast<uint8_t>(~kMeshHolderScreen);
  }
  meshApplyHolders();
}

static void meshStop() {
  LoraLock lock;
  if (!gMeshRunning) return;
  gMeshRunning = false;
  gMeshBeaconSec = 0;
  // Nothing can still be holding a radio that is down -- a stale holder would
  // mean the next screen exit decides nothing and the mask lies about why.
  gMeshHolders = 0;

  // The chip is left listening otherwise, and nothing would put it down: the
  // console's own re-arm watchdog is driven by gLoraListenWanted, which MESH ON
  // cleared. A radio nobody is reading still costs 5.4 mA continuously
  // (docs/lora-bringup.md), which on a device this size is a real share of the
  // idle budget and would read as a mystery.
  lora.stopListening();
}
#endif  // ENABLE_LORA_MESH

// One servicing step. Runs on the radio task, under the chip mutex.
//
// Four things in order, and the order is the design: finish a send that is on
// air, put the radio back into receive if something took it out, read at most
// one packet (an SX126x holds one, so one read empties it and poll()'s own
// re-arm readies the chip), and answer a PING.
static bool loraServiceStep(LoraRxEvent& event) {
  LoraLock lock;
  if (!lora.ready()) return false;

#ifdef ENABLE_LORA_MESH
  // The mesh owns the chip when it is running, and takes the whole step: its
  // Dispatcher finishes its own sends, re-arms its own receive and reads its
  // own packets. Running the console's version of those three underneath it is
  // two owners of a one-packet buffer. Nothing is queued for printing either --
  // what a mesh packet means is a job for onAdvertRecv(), not for a hex dump.
  if (gMeshRunning) {
    gMesh.loop();
    return false;
  }
#endif

  // A send in flight owns the chip. Nothing else may run until TxDone, and the
  // radio is not listening meanwhile -- which is why this is first.
  if (lora.transmitting()) {
    const int done = lora.finishTransmit();
    if (done == 0) {
      // Never came back. Bound it: a chip that missed its own TxDone would
      // otherwise hold transmitting() forever and the radio would never listen
      // again. The bound is generous on purpose -- time on air at a slow
      // spreading factor on a narrow bandwidth is seconds, and this must not
      // cut a legitimate send short.
      if (millis() - gLoraTxStartedMs > kLoraTxTimeoutMs) {
        lora.abortTransmit();
        gLoraTxInFlight = false;
        gLoraTxTimeouts++;
      }
      return false;
    }
    gLoraTxInFlight = false;
    if (done > 0) gLoraTxCount++;
    // Listening is restored by the watchdog below, on this same pass.
  }

  // The watchdog. `gLoraListenWanted` is what somebody asked for; listening()
  // is what the chip is doing. Every path that separates them -- a failed
  // re-arm after a transmit, a carrier, the oscillator test -- is repaired
  // here within one tick instead of leaving a radio that reports health and
  // hears nothing.
  if (gLoraListenWanted && !lora.listening()) {
    if (lora.startListening()) {
      gLoraRearmCount++;
    } else {
      // Nothing else to try. The count stays honest and the next tick retries;
      // a radio that cannot be put into receive is a hardware answer, not a
      // state to paper over.
      return false;
    }
  }

  const int length = lora.poll(event.data, sizeof(event.data));
  if (length == 0) return false;

  event.arrivedMs = millis();
  event.length = static_cast<int16_t>(length);
  event.error = static_cast<int16_t>(lora.lastError());
  event.rssi = lora.rssi();
  event.snr = lora.snr();
  // Read in the same order the loop()-side code read it -- after poll()'s
  // re-arm, not before. The number is the instrument the oscillator question
  // was measured with (docs/lora-bringup.md), and moving the read would change
  // what it reports without anyone deciding to.
  event.freqErrorHz = lora.frequencyError();
  event.pongStarted = false;
  if (length < 0) return true;

  // A NUL inside the buffer, so the string compares below cannot run past the
  // packet. The byte at index `length` is free: poll() never fills the last
  // slot beyond what it returns.
  const size_t textEnd =
      static_cast<size_t>(length) < sizeof(event.data) ? static_cast<size_t>(length) : sizeof(event.data) - 1;
  event.data[textEnd] = '\0';
  const char* text = reinterpret_cast<const char*>(event.data);

#ifdef ENABLE_LORA_CMD
  if (gLoraPongMode && strncmp(text, "PING ", 5) == 0) {
    // The reply carries what only this end can know -- how well it heard the
    // ping. That is the whole point of a link test: the sender learns both
    // directions from one exchange.
    //
    // **startTransmit(), never transmit().** RadioLib's blocking send spins on
    // yield(), which on ESP32 Arduino is vPortYield() and hands the CPU only to
    // equal-or-higher priority work -- so this task, at priority 3 on core 0,
    // would starve core 0's idle task for the whole time on air. The pinned
    // sdkconfig watches exactly that task and panics on it
    // (CONFIG_ESP_TASK_WDT_CHECK_IDLE_TASK_CPU0=y, PANIC=y, 5 s), and seconds
    // of air is what a slow spreading factor on a narrow bandwidth costs. The
    // blocking call stays for the console, which runs on core 1 whose idle task
    // nothing watches.
    snprintf(gLoraPongPayload, sizeof(gLoraPongPayload), "PONG %s %.1f %.1f", text + 5, static_cast<double>(event.rssi),
             static_cast<double>(event.snr));
    if (lora.startTransmit(gLoraPongPayload)) {
      gLoraTxInFlight = true;
      gLoraTxStartedMs = millis();
      event.pongStarted = true;
    } else {
      event.error = static_cast<int16_t>(lora.lastError());
    }
  }
#else
  (void)text;
#endif
  return true;
}

// The radio task. Core 0 and priority 3 for the reasons at the top of this
// section; the wait is the only thing worth reading twice.
//
// It waits on DIO1's semaphore, but never on that alone. A missed edge -- a
// give lost while the queue was full, a re-arm that raced the pin -- would
// leave a listening radio permanently deaf while LORA_STATE still reported
// listening=1, and nothing downstream could tell that from quiet air. The tick
// makes that failure cost one packet instead of all of them, and it is also
// what drives the re-arm watchdog and the transmit timeout above.
//
// With nothing wanted and nothing on air it blocks forever instead of ticking,
// so this task costs nothing on a board whose radio was never turned on.
static void loraServiceTaskFn(void*) {
  for (;;) {
#ifdef ENABLE_LORA_MESH
    // A running mesh always ticks: its Dispatcher has outbound scheduling, a
    // duty-cycle budget and a receive watchdog, and all three are driven by
    // loop() being called rather than by an interrupt.
    const bool ticking = gLoraListenWanted || gLoraTxInFlight || gMeshRunning;
#else
    const bool ticking = gLoraListenWanted || gLoraTxInFlight;
#endif
    xSemaphoreTake(gLoraWake, ticking ? pdMS_TO_TICKS(kLoraServiceTickMs) : portMAX_DELAY);

    LoraRxEvent event;
    if (!loraServiceStep(event)) continue;

    // Never blocks. By the time anything reaches this line the chip is already
    // listening again, so a full queue costs a console line and not a packet --
    // and a task that waited here would be exactly the stall it exists to
    // remove.
    if (xQueueSend(gLoraRxQueue, &event, 0) != pdTRUE) {
      __atomic_fetch_add(&gLoraRxQueueDrops, 1, __ATOMIC_RELAXED);
    }
  }
}

// Creates the mutex, the queue and the task. Called once from setup(), before
// any console command can reach the radio: the mutex has to exist before the
// first LoraLock, and creating it lazily would put that race into the one
// place that must not have one.
static void loraServiceBegin() {
  gLoraMutex = xSemaphoreCreateRecursiveMutex();
  gLoraWake = xSemaphoreCreateBinary();
  gLoraRxQueue = xQueueCreate(kLoraRxQueueDepth, sizeof(LoraRxEvent));
  if (gLoraMutex == nullptr || gLoraWake == nullptr || gLoraRxQueue == nullptr) {
    LOG_ERR("LORA", "service objects not created -- radio console disabled");
    return;
  }

  // Core 0: ActivityManager pins its render task to core 1 and the Arduino
  // loop task runs there too. Priority 3 is above both of those (they run at
  // 1) and far below the BLE host, which must not wait behind a radio read.
  // 4096 bytes of stack: this path is RadioLib plus a 64-byte buffer, with no
  // printing and no filesystem in it.
  const BaseType_t created = xTaskCreatePinnedToCore(&loraServiceTaskFn, "LoraService", 4096, nullptr,
                                                     kLoraServiceTaskPriority, &gLoraServiceTask, 0);
  if (created != pdPASS) {
    gLoraServiceTask = nullptr;
    LOG_ERR("LORA", "service task not created -- radio console disabled");
  }
}

// Called from loop(). Prints what the service task already read and answered,
// and expires a ping that never got one. No radio work happens here -- that is
// the whole change: a redraw may hold this for seconds without costing a
// packet.
static void loraDrain() {
  if (gLoraRxQueue == nullptr) return;

#ifdef ENABLE_LORA_MESH
  // **MeshCore's clock only advances when somebody ticks it**, and nothing else
  // in this firmware does. Their own examples call this from loop() and it
  // looks like boilerplate; it is not.
  //
  // An advert carries that clock's value as its timestamp, and a receiver
  // discards a packet whose hash it has already seen (`MeshTables::wasSeen`,
  // Mesh.cpp). A frozen clock therefore makes every advert byte-identical to
  // the last one, so the *first* one is received and every one after it is
  // silently dropped at the far end -- with nothing wrong on the sending side
  // and no error anywhere to read.
  //
  // Measured 2026-10-20: board B logged `adv=1 age=206s` while board A had
  // been beaconing for three minutes. An hour went into the sender before the
  // receiver's dedup was suspected.
  gMeshRtc.tick();

  // The beacon. Here rather than on the radio task because the position it
  // sends comes from the GNSS receiver, which is polled from loop() -- and
  // because an advert is queued, not transmitted, so this costs no radio time.
  meshBeaconTick();

#if defined(ENABLE_GROUP_MARKERS) && ENABLE_GROUP_MARKERS
  // Who the heard-nodes table must never evict to make room for a stranger
  // (T-2042). Rebuilt every tick rather than hooked to each roster edit --
  // twelve string compares is nothing next to gMesh.loop() itself, and a
  // card-loaded roster is covered with no extra wiring. Read here, on the task
  // that owns the roster, and pushed under the chip mutex -- never computed
  // live inside onAdvertRecv (see the membership check a few lines down, and
  // PresenceMesh::setPriorityIds()).
  {
    char priorityIds[GroupRoster::kSlotCount][kLoraGroupIdBytes];
    size_t priorityCount = 0;
    const GroupRoster& roster = MapGroup::getInstance().roster();
    for (size_t slot = 0; slot < GroupRoster::kSlotCount; ++slot) {
      const GroupMember& m = roster.at(slot);
      if (!m.present) continue;
      for (size_t i = 0; i < m.idCount; ++i) {
        if (strncmp(m.ids[i], "lora-", 5) == 0) {
          memcpy(priorityIds[priorityCount], m.ids[i], kLoraGroupIdBytes);
          ++priorityCount;
          break;  // one LoRa id is enough to protect this member's slot
        }
      }
    }
    LoraLock lock;
    gMesh.setPriorityIds(priorityIds, priorityCount);
  }

  // Heard positions into the group layer. This is the seam docs/lora.md
  // promised before any radio existed: a LoRa frame, a BLE relay and a console
  // line all arrive at groupPosition(), and nothing above it knows which spoke.
  if (gMeshPosQueue != nullptr) {
    MeshPositionEvent ev;
    while (xQueueReceive(gMeshPosQueue, &ev, 0) == pdTRUE) {
      char id[kLoraGroupIdBytes];
      loraGroupId(ev.pubKey, id, sizeof(id));

      // **Membership is checked here, on this task, and never on the radio
      // task.** It also keeps strangersRefused() meaningful: on a public
      // channel most adverts are strangers, and counting every passing node
      // from Graz would drown the number that says somebody is talking *at*
      // this group.
      MapGroup& group = MapGroup::getInstance();
      if (group.roster().findId(id) >= GroupRoster::kSlotCount) {
        // **The row that explains an empty map while the radio is busy.**
        // The advert parsed, the signature verified, and the position was
        // still thrown away because nobody added this node -- which looks
        // from the panel exactly like hearing nothing at all. Logged with the
        // key so the id can be pasted straight into the roster.
        LoraLogEvent refused{};
        refused.kind = LoraLogKind::PosRefused;
        memcpy(refused.key, ev.pubKey, sizeof(refused.key));
        refused.hasKey = true;
        refused.hasLoc = true;
        refused.latE6 = ev.latE6;
        refused.lonE6 = ev.lonE6;
        refused.uptimeMs = millis();
        loraLogPost(refused);
        continue;
      }

      GroupFix fix;
      fix.present = true;
      // MeshCore's advert carries 1e6 degrees and GroupFix stores 1e7, so the
      // last digit is always zero. That is a unit conversion and not extra
      // precision -- about 11 cm either way, which is far finer than anything
      // this feature should be read as promising.
      fix.latE7 = static_cast<int32_t>(static_cast<int64_t>(ev.latE6) * 10);
      fix.lonE7 = static_cast<int32_t>(static_cast<int64_t>(ev.lonE6) * 10);
      fix.utc = ev.advertUtc;  // their clock, believed about nothing
      fix.recvUtc = MapGroup::utcNowOrZero();
      fix.recvUptimeMs = millis();
      fix.source = GroupFixSource::Lora;
      group.groupPosition(id, fix);
    }
  }
#endif

  // The event log, drained last so a position refused above is already in the
  // queue and lands in file order. **Bounded per tick**: a card write is
  // milliseconds and the loop also drives the panel, so a burst that arrived
  // while the UI was busy is spread over ticks rather than stalling one.
  if (gLoraLogQueue != nullptr) {
    const uint32_t utc = meshWallClockUtc();
    const uint32_t boot = loraLogBootId();
    LoraLogEvent ev;
    for (int i = 0; i < 4 && xQueueReceive(gLoraLogQueue, &ev, 0) == pdTRUE; ++i) {
      LoraEventLog::append(ev, utc, boot);
    }
  }
  if (gLoraLogDrops != 0) {
    // Said out loud: a gap in a file whose job is explaining gaps would be
    // read as the radio having been quiet.
    logSerial.printf("LORA_LOG_DROPPED:%lu\n", static_cast<unsigned long>(gLoraLogDrops));
    gLoraLogDrops = 0;
  }
#endif

#ifdef ENABLE_LORA_CMD
  // From gLoraPingDoneMs, not gLoraPingSentMs: the wait starts when our packet
  // is off the antenna. See the two stamps above.
  if (gLoraPingWaiting && (millis() - gLoraPingDoneMs) > gLoraPongWaitMs) {
    gLoraPingWaiting = false;
    logSerial.printf("LORA_PING_TIMEOUT:seq=%lu after=%lums\n", static_cast<unsigned long>(gLoraPingSeq),
                     gLoraPongWaitMs);
  }

  const uint32_t dropped = __atomic_exchange_n(&gLoraRxQueueDrops, 0, __ATOMIC_RELAXED);
  if (dropped != 0) {
    // The packets were heard and answered; it is the printing that could not
    // keep up. Said out loud because a silent gap in the log would read as
    // lost traffic on a bench whose whole question is how much traffic is lost.
    logSerial.printf("LORA_RX_UNPRINTED:%lu\n", static_cast<unsigned long>(dropped));
  }

  LoraRxEvent event;
  while (xQueueReceive(gLoraRxQueue, &event, 0) == pdTRUE) {
    if (event.length < 0) {
      // A damaged packet is evidence too: at the edge of range it is the first
      // thing that happens, well before packets stop arriving altogether.
      logSerial.printf("LORA_RX_ERR:crc or read failed err=%d rssi=%.1f\n", static_cast<int>(event.error),
                       static_cast<double>(event.rssi));
      continue;
    }

    gLoraRxCount++;
    loraPrintPayload(event);

    if (event.pongStarted) {
      // "started", not "sent": the service task hands the packet to the chip
      // and learns of TxDone on a later pass, so by the time this prints the
      // send may still be on air. LORA_STATE's tx counter is what says it
      // completed.
      logSerial.printf("LORA_OK:pong started for %s\n", reinterpret_cast<const char*>(event.data) + 5);
      continue;
    }

    const char* text = reinterpret_cast<const char*>(event.data);
    if (gLoraPongMode && strncmp(text, "PING ", 5) == 0) {
      logSerial.printf("LORA_ERR:pong not sent err=%d\n", static_cast<int>(event.error));
      continue;
    }

    if (gLoraPingWaiting && strncmp(text, "PONG ", 5) == 0 && strtoul(text + 5, nullptr, 10) == gLoraPingSeq) {
      // **The sequence is compared, not just the word.** The reply has carried
      // it since the first version and nothing read it, so a late pong for a
      // ping that had already timed out -- or a pong meant for another node --
      // closed the current wait and printed a round trip that never happened.
      // MeshCore matches its acks by an explicit 4-byte id for the same reason,
      // and its code carries the note that the same ack can arrive more than
      // once.
      //
      // One outstanding ping by design (see the seq bookkeeping above), so a
      // single value is enough where MeshCore needs a table.
      //
      // Measured from the task's arrival stamp, not from now: the console may
      // be several seconds behind a render and a round trip timed here would
      // report the panel's latency as the link's.
      const unsigned long rtt = event.arrivedMs - gLoraPingSentMs;
      gLoraPingWaiting = false;
      logSerial.printf("LORA_PONG:rtt=%lums here_rssi=%.1f here_snr=%.1f there=%s\n", rtt,
                       static_cast<double>(event.rssi), static_cast<double>(event.snr), text + 5);
    }
  }
#else
  // Without the console nothing is printed: a raw packet is somebody else's
  // traffic, and only the console ever asks the radio to listen outside the
  // mesh, so this queue stays empty in a release image. Emptied anyway, so a
  // change that starts filling it cannot grow into a stuck queue.
  __atomic_exchange_n(&gLoraRxQueueDrops, 0, __ATOMIC_RELAXED);
  LoraRxEvent event;
  while (xQueueReceive(gLoraRxQueue, &event, 0) == pdTRUE) {
    if (event.length >= 0) gLoraRxCount++;
  }
#endif  // ENABLE_LORA_CMD
}
#endif  // FREEINK_CAP_LORA

#ifndef SIMULATOR
// The gauge-bus I2C helpers (powerbus::) live in PowerBus.h, shared with
// BoardTemps' read of the gauge temperature for power.csv.

// **`CMD:BATT GAUGE` and `CMD:BATT PROVISION` sit behind their own flag, not
// behind `ENABLE_BATT_CMD`.** That one is set for `env:default` as well, and
// `env:default` is the ESP32-C3 binary for the X4 *and the X3* -- which carries
// the same BQ27220 at the same address. A provisioning write compiled into that
// binary would stand one runtime comparison away from burning this board's cell
// capacity into a different board's gauge, persistently. Both commands were
// built for the T5 S3 Pro and are tested on it, so that is the only environment
// they ship in. Widening the flag to the X3 is a deliberate later decision for
// whoever measures that board, with its own hardware pass -- the same reasoning
// `CMD:BATT` already gives for its own gating.
#ifdef ENABLE_GAUGE_CMD
constexpr bool kGaugeCmdEnabled = true;
#else
constexpr bool kGaugeCmdEnabled = false;
#endif

#ifdef ENABLE_GAUGE_CMD
// The BQ27220's data memory, read and write. Register access alone cannot reach
// it: a data-memory parameter is moved through ManufacturerAccessControl
// (0x3E/0x3F) into the MACData block (0x40..0x5F), with MACDataSum() (0x60) and
// MACDataLen() (0x61) closing the transfer. SLUUBD4A 2.29-2.31 and 3.1.
//
// **Why this exists as a namespace rather than inline in the command.** The read
// half was written inline for CMD:BATT DM, and the write half needs the same
// arming sequence and the same checksum with one byte of difference. Two copies
// of the trickiest I2C sequence in this tree is how they drift apart, and a
// drifted *write* corrupts a gauge rather than printing a wrong number.
namespace gaugedm {

constexpr uint8_t kMacControl = 0x3E;  // ManufacturerAccessControl
constexpr uint8_t kMacData = 0x40;     // MACData()
constexpr uint8_t kMacDataSum = 0x60;  // MACDataSum(), MACDataLen() follows at 0x61
constexpr uint8_t kOperationStatus = 0x3A;
constexpr uint16_t kCfgUpdateBit = 0x0400;  // OperationStatus()[CFGUPDATE], SLUUBD4A 2.27

constexpr uint16_t kSubSealed = 0x0030;
constexpr uint16_t kSubEnterCfgUpdate = 0x0090;
constexpr uint16_t kSubExitCfgUpdateReinit = 0x0091;
// **The TRM gives two different unseal keys and does not acknowledge either.**
// SLUUBD4A 3.3 says "two identical words stored in ROM with a value of
// 0x8000 8000"; its own worked example at 6.1 step 1 writes 0x0414 then 0x3672
// instead. Linux's bq27xxx table carries 0x04143672 as the unseal key for the
// bq27425, so that pair is not a typo in the example either.
//
// **6.1's pair is tried first, against the normative text, on evidence.** The
// SDK's own `bq27220LoadStep()` sends only that pair and gets into a sealed
// gauge on this board; 3.3's pair has never been seen to work on one.
constexpr uint16_t kUnsealKeyA = 0x8000;   // SLUUBD4A 3.3
constexpr uint16_t kUnsealKeyB1 = 0x0414;  // SLUUBD4A 6.1 step 1
constexpr uint16_t kUnsealKeyB2 = 0x3672;

// Control() takes its subcommand little-endian at 0x00/0x01.
bool controlSub(uint8_t addr, uint16_t sub) {
  TwoWire& w = powerbus::wire();
  w.beginTransmission(addr);
  w.write(0x00);
  w.write(static_cast<uint8_t>(sub & 0xFF));
  w.write(static_cast<uint8_t>((sub >> 8) & 0xFF));
  return w.endTransmission(true) == 0;
}

// SEC[1:0] from OperationStatus: 3 sealed, 2 unsealed, 1 full access.
bool security(uint8_t addr, uint8_t& out) {
  uint16_t opStatus = 0;
  if (!powerbus::read16(addr, kOperationStatus, opStatus)) return false;
  out = static_cast<uint8_t>((opStatus >> 1) & 0x03);
  return true;
}

// Arm the block transfer and read it back in ONE incremental read from 0x3E.
// Reading each byte at its own address re-arms the transfer and never delivers
// it -- paid for on the bench, see CMD:BATT DM.
bool readBlock(uint8_t addr, uint16_t dmAddr, uint8_t* block, uint8_t& dataLen, bool& echoOk, bool& sumOk) {
  echoOk = sumOk = false;
  TwoWire& w = powerbus::wire();
  w.beginTransmission(addr);
  w.write(kMacControl);
  w.write(static_cast<uint8_t>(dmAddr & 0xFF));
  w.write(static_cast<uint8_t>((dmAddr >> 8) & 0xFF));
  if (w.endTransmission(true) != 0) return false;
  delay(15);  // the transfer is not instant; the TRM polls, this waits past it

  uint8_t mac[36] = {0};
  w.beginTransmission(addr);
  w.write(kMacControl);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(sizeof(mac)), static_cast<uint8_t>(true)) !=
      static_cast<int>(sizeof(mac))) {
    return false;
  }
  for (size_t i = 0; i < sizeof(mac); ++i) mac[i] = w.read();
  memcpy(block, mac + 2, 32);

  // MACDataLen counts the two address bytes, the data, and the sum and length
  // bytes themselves -- the TRM's 32-byte example writes 0x24 (36).
  const int len = static_cast<int>(mac[35]) - 4;
  if (len <= 0 || len > 32) return true;  // answered, but not a believable block
  dataLen = static_cast<uint8_t>(len);
  uint8_t calc = static_cast<uint8_t>(mac[0] + mac[1]);
  for (int i = 0; i < len; ++i) calc = static_cast<uint8_t>(calc + block[i]);
  calc = static_cast<uint8_t>(255 - calc);
  echoOk = mac[0] == static_cast<uint8_t>(dmAddr & 0xFF) && mac[1] == static_cast<uint8_t>((dmAddr >> 8) & 0xFF);
  sumOk = calc == mac[34] && echoOk;
  return true;
}

// Write one 16-bit data-memory parameter. Big-endian, because the TRM's own
// Design Capacity example reads the MSB at 0x40 -- the opposite order to every
// standard command on this chip, which is exactly the kind of detail that only
// shows up as a gauge reporting nonsense afterwards.
bool writeWord(uint8_t addr, uint16_t dmAddr, uint16_t value) {
  const uint8_t addrLo = static_cast<uint8_t>(dmAddr & 0xFF);
  const uint8_t addrHi = static_cast<uint8_t>((dmAddr >> 8) & 0xFF);
  const uint8_t hi = static_cast<uint8_t>((value >> 8) & 0xFF);
  const uint8_t lo = static_cast<uint8_t>(value & 0xFF);

  TwoWire& w = powerbus::wire();
  w.beginTransmission(addr);
  w.write(kMacControl);
  w.write(addrLo);
  w.write(addrHi);
  if (w.endTransmission(true) != 0) return false;
  delay(5);

  w.beginTransmission(addr);
  w.write(kMacData);
  w.write(hi);
  w.write(lo);
  if (w.endTransmission(true) != 0) return false;
  delay(5);

  // "Subcommands that require block data are not executed until MACDataSum()
  // and MACDataLen() are written together as a word" (SLUUBD4A 2.31), so this
  // is one transaction and not two.
  const uint8_t sum = static_cast<uint8_t>(255 - static_cast<uint8_t>(addrLo + addrHi + hi + lo));
  w.beginTransmission(addr);
  w.write(kMacDataSum);
  w.write(sum);
  w.write(static_cast<uint8_t>(2 + 2 + 2));  // two address bytes, two data bytes, sum and length
  return w.endTransmission(true) == 0;
}

// **This gauge ignores key words sent back to back.** The first version waited
// 5 ms between them and failed on a sealed board B, 2026-11-26, with both key
// pairs -- while the SDK's own sequence, which waits 1500 ms between every
// Control() word, got into the same part minutes earlier. The same chip is
// already known to ignore a Control() subcommand split in two (`writeReg16` in
// freeink-sdk's BatteryMonitor.cpp), so the gap is the difference, not the keys.
//
// The pair must still be consecutive "with no other data being written to the
// Control() register in between" (SLUUBD4A 3.3), so the security check happens
// after a pair and never between the two halves of one.
constexpr unsigned long kKeyGapMs = 1500;

bool unsealWithKeys(uint8_t addr, uint16_t first, uint16_t second) {
  if (!controlSub(addr, first)) return false;
  delay(kKeyGapMs);
  if (!controlSub(addr, second)) return false;
  delay(kKeyGapMs);
  uint8_t sec = 0;
  return security(addr, sec) && sec != 3;
}

bool unseal(uint8_t addr) {
  if (unsealWithKeys(addr, kUnsealKeyB1, kUnsealKeyB2)) return true;
  return unsealWithKeys(addr, kUnsealKeyA, kUnsealKeyA);
}

// ENTER_CFG_UPDATE's own note says the host must wait at least 2 s before the
// flag can be read (SLUUBD4A 2.2.21), so this polls well past that rather than
// trusting one read.
bool enterCfgUpdate(uint8_t addr) {
  if (!controlSub(addr, kSubEnterCfgUpdate)) return false;
  for (int i = 0; i < 40; ++i) {
    delay(100);
    uint16_t opStatus = 0;
    if (powerbus::read16(addr, kOperationStatus, opStatus) && (opStatus & kCfgUpdateBit)) return true;
  }
  return false;
}

// Exit WITH re-initialisation, deliberately: FullChargeCapacity() is loaded
// from the data memory "on initialization" (SLUUBD4A 1.1.2), so a capacity
// written without a re-init would sit in data memory and not reach the register
// the percentage is computed from.
bool exitCfgUpdate(uint8_t addr) {
  if (!controlSub(addr, kSubExitCfgUpdateReinit)) return false;
  for (int i = 0; i < 40; ++i) {
    delay(100);
    uint16_t opStatus = 0;
    if (powerbus::read16(addr, kOperationStatus, opStatus) && !(opStatus & kCfgUpdateBit)) return true;
  }
  return false;
}

bool seal(uint8_t addr) { return controlSub(addr, kSubSealed); }

}  // namespace gaugedm

// **Teaching the gauge what cell it is attached to.** T-2076: the T5 S3 Pro's
// BQ27220 carries TI's factory `Design Capacity` and `Learned Full Charge
// Capacity` of 3000 mAh against LilyGo's own 1500 mAh cell, and
// StateOfCharge() is RemainingCapacity() over FullChargeCapacity()
// (SLUUBD4A 2.21) -- so a full pack reads near half.
//
// **This is the bench half. The boot half is the SDK's**, driven by
// `gaugeload::tick()` below: `BatteryMonitor::loadDesignCapacity()`, a step
// machine that never blocks the loop. A rider cannot run a console command, and
// the fix does not stick either -- both boards provisioned by hand on
// 2026-11-23/24 were back at 3000/3000 three days later, measured. So the
// device does it to itself and this command is for inspecting a board or
// forcing a write without waiting for a reboot.
//
// **The two are not the same code, and that is deliberate after a wrong turn.**
// For part of 2026-11-26 this function *was* the boot path, because the SDK
// loader looked like it wrote `Design Capacity` and abandoned
// `FullChargeCapacity` -- the register still read 3000 a minute after the write
// and across a reboot. It was an impatient read: FCC is loaded from data memory
// "on initialization" (SLUUBD4A 1.1.2) and follows it in 1.9 to 4.6 minutes,
// measured by polling a second board on purpose. The SDK loader does write both.
// Parent `docs/t5s3-power-path.md`, "The device loads it itself".
//
// **Three deliberate limits, each one someone else's lesson.**
//
// *It compares before it writes, and writes nothing on a gauge whose two words
// already match.* (The SDK's loader is the one that still sends a SEAL on such
// a boot -- `bq27220LoadStep`'s `close()` -- so "nothing to do" is not quite
// "nothing happens" over there.) The data memory is flash with finite
// endurance, which is the reason
// Linux refuses to push a devicetree capacity into an NVM-backed bq27xxx at all
// unless a build option says otherwise (`bq27xxx_battery_update_dm_block()`,
// "update to %u disallowed for flash/NVM data memory").
//
// *It is two parameters, not a profile.* LilyGo's own driver for this board
// writes a full CEDV table, but its header says that table was fitted for the
// T-Embed CC1101; a discharge curve fitted to another board's cell, written
// into flash, is worse than TI's defaults. Capacity is a fact about this board
// and is all that is claimed here.
//
// *It never writes an arbitrary address.* Named parameters only, no generic
// write. "None of the data written to memory is bounded by the fuel gauge"
// (SLUUBD4A 3.1), so a typo in a hex address is a misconfigured gauge rather
// than an error.
//
// The procedure is TI's, not anyone's code: unseal (3.3), ENTER_CFG_UPDATE
// (2.2.21), block write through MACData with MACDataSum and MACDataLen written
// together as a word (2.29-2.31), EXIT_CFG_UPDATE_REINIT so
// FullChargeCapacity() is reloaded, then read back and verify.
namespace gaugeprov {

constexpr uint16_t kCedvProfile1Base = 0x929B;  // GaugingConfig, then FCC, then DesignCapacity
constexpr uint8_t kFccOffset = 2;
constexpr uint8_t kDesignOffset = 4;

// **The capacity is a fact about one board, so this refuses to guess on any
// other.** `env:default` is the ESP32-C3 binary for the X4 *and the X3*, and the
// X3 carries the same BQ27220 at the same address -- measured 2026-11-26, with
// TI's 3000 mAh in its data memory and its gauge unsealed, so a write would go
// through. Without this gate the X3 would take the T5 S3 Pro's 1500 mAh,
// persistently, and FullChargeCapacity only learns back down 256 mAh per cycle
// (SLUUBD4A 1.1.3). The SDK's own X3 profiles pass 650, which is the **X4's**
// spec-sheet figure with no Xteink source behind it for the X3 -- parent
// `docs/TODO.md`, T-2089. Add a board here only with a cell figure from its
// vendor's own specification, not from another board's profile and not from the
// gauge's own guess.
uint16_t cellMah() {
  // **The figure comes from the board profile, not from a second copy of it.**
  // It was spelled 1500 here and read from `designCapacityMah` in the boot
  // path; they agreed, and nothing held them together. LilyGo's own parameter
  // table ("3.7 V 1500 mAh LiPo") is what the profile carries, through
  // Free-Ink/freeink-sdk#227.
  return BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3
             ? BoardConfig::ACTIVE.batteryGauge.designCapacityMah
             : 0;
}

struct Result {
  bool blockOk = false;  // the CEDV block read back with a good checksum
  bool echoOk = false;
  bool sumOk = false;
  uint8_t sec = 0;              // security level as the gauge was found
  bool unsealedToRead = false;  // the seal was broken to get at the block
  uint16_t dcNow = 0;
  uint16_t fccNow = 0;
  unsigned writes = 0;     // how many of the two words disagree
  bool wrote = false;      // a write was attempted
  bool ok = false;         // the whole sequence completed
  const char* stage = "";  // where it stopped, when !ok
  uint16_t dcAfter = 0;
  uint16_t fccAfter = 0;
  bool afterReadable = false;  // dcAfter/fccAfter mean nothing when this is false
  bool verified = false;
  uint8_t secAfter = 0;
};

// Reads the two capacities, and writes them when `doWrite` and they disagree.
// Blocks for several seconds when it writes: ENTER_CFG_UPDATE's own note says
// the host must wait at least 2 s (SLUUBD4A 2.2.21) and the exit re-initialises
// the gauge. Callers that are not a console command must pick their moment.
Result run(const uint16_t cellMah, const bool doWrite) {
  const uint8_t addr = BoardConfig::ACTIVE.batteryGauge.gaugeAddr;
  Result r;
  powerbus::begin();
  // **The read has to succeed before its answer may be trusted.** Dropping this
  // return left `r.sec` at 0 on an I2C failure, which every branch below reads
  // as "unsealed, go ahead" -- and as "no seal to restore" afterwards. The
  // pre-2026-11-26 code carried this flag for exactly that reason.
  const bool secOk = gaugedm::security(addr, r.sec);
  if (!secOk) {
    r.stage = "security";
    gaugedm::security(addr, r.secAfter);
    return r;  // blockOk stays false: the caller reports a refusal, not a write
  }

  // **A sealed gauge is unsealed to read, not refused.** Until 2026-11-26 this
  // read the block first and gave up on the bad checksum a sealed part answers
  // with -- which is how the SDK loader, whose last act is to seal, locked this
  // command out of the one board that needed it. The seal is restored below
  // whenever it was found set, so the gauge is left as it was found.
  if (r.sec == 3) r.unsealedToRead = gaugedm::unseal(addr);

  uint8_t block[32] = {0};
  uint8_t dataLen = 0;
  const bool read = gaugedm::readBlock(addr, kCedvProfile1Base, block, dataLen, r.echoOk, r.sumOk);
  // A sealed or unresponsive gauge answers with bytes that look exactly like a
  // real block, so a bad checksum is a refusal to act, not a warning to print
  // beside a write.
  r.blockOk = read && r.sumOk;
  if (!r.blockOk) {
    if (r.unsealedToRead) gaugedm::seal(addr);
    gaugedm::security(addr, r.secAfter);
    return r;
  }

  r.fccNow = static_cast<uint16_t>((block[kFccOffset] << 8) | block[kFccOffset + 1]);
  r.dcNow = static_cast<uint16_t>((block[kDesignOffset] << 8) | block[kDesignOffset + 1]);
  r.writes = (r.dcNow != cellMah ? 1u : 0u) + (r.fccNow != cellMah ? 1u : 0u);
  if (r.writes == 0 || !doWrite) {
    if (r.unsealedToRead) gaugedm::seal(addr);
    gaugedm::security(addr, r.secAfter);
    r.ok = true;
    return r;
  }

  r.wrote = true;
  r.ok = r.unsealedToRead || r.sec != 3;
  if (!r.ok) r.stage = "unseal";
  if (r.ok) {
    r.ok = gaugedm::enterCfgUpdate(addr);
    if (!r.ok) r.stage = "cfgupdate";
  }
  if (r.ok && r.dcNow != cellMah) {
    r.ok = gaugedm::writeWord(addr, kCedvProfile1Base + kDesignOffset, cellMah);
    if (!r.ok) r.stage = "write_dc";
    delay(10);
  }
  if (r.ok && r.fccNow != cellMah) {
    r.ok = gaugedm::writeWord(addr, kCedvProfile1Base + kFccOffset, cellMah);
    if (!r.ok) r.stage = "write_fcc";
    delay(10);
  }
  // Leaving the gauge in CONFIG UPDATE suspends gauging, so the exit is
  // attempted even when a write failed.
  const bool exited = gaugedm::exitCfgUpdate(addr);
  if (r.ok && !exited) {
    r.ok = false;
    r.stage = "exit";
  }
  // **Poll the verify instead of reading it once.** The first version read both
  // registers the moment EXIT_CFG_UPDATE's own status bit cleared and reported
  // `dc=1500 fcc=3000 verify=bad` on a write that had fully succeeded: the data
  // memory held 1500 at both addresses and FullChargeCapacity() caught up a
  // moment later. FCC is loaded from data memory "on initialization"
  // (SLUUBD4A 1.1.2) and the re-initialisation outlasts the bit, so a single
  // read here is a false negative on the one path whose whole job is to be
  // believed.
  // powerbus::read16 leaves its out-parameter untouched when the transaction
  // fails, so a failing last iteration would otherwise print whatever the
  // previous one left -- or 0 -- beside `verify=bad`, which is the same
  // false-evidence shape this poll exists to avoid.
  for (int i = 0; i < 50 && r.ok; ++i) {
    uint16_t dc = 0;
    uint16_t fcc = 0;
    r.afterReadable = powerbus::read16(addr, 0x3C, dc) && powerbus::read16(addr, 0x12, fcc);
    if (r.afterReadable) {
      r.dcAfter = dc;
      r.fccAfter = fcc;
      if (dc == cellMah && fcc == cellMah) {
        r.verified = true;
        break;
      }
    }
    delay(100);
  }
  // Restore the seal only if the gauge was found sealed. The seal is a state
  // the board arrived in and is not ours to change as a side effect.
  if (r.sec == 3) gaugedm::seal(addr);
  gaugedm::security(addr, r.secAfter);
  return r;
}

}  // namespace gaugeprov
#endif  // ENABLE_GAUGE_CMD

// **The device teaches its own gauge what cell it is attached to.** T-2076: a
// BQ27220 nobody has programmed carries TI's factory `Design Capacity` and
// `Learned Full Charge Capacity` of 3000 mAh, and `StateOfCharge()` is
// `RemainingCapacity()` over `FullChargeCapacity()` (SLUUBD4A 2.21) -- so the
// T5 S3 Pro's full 1500 mAh pack reported 58 %. Mechanism, registers and the
// charge-termination gap behind it: parent `docs/t5s3-power-path.md`, "A full
// cell reads half".
//
// **Not a factory step, which is why it is in the loop.** Both boards were
// provisioned by hand with `CMD:BATT PROVISION WRITE` on 2026-11-23/24, and
// both read 3000 at both data-memory addresses again three days later: the
// gauge returns to TI's defaults whenever it loses power. A board back from a
// flat cell needs it again, and a rider cannot run a bench command.
//
// **The write itself is the SDK's**, `BatteryMonitor::loadDesignCapacity()` --
// a step machine that takes about 8 s, writes nothing on a gauge that already
// matches, and never blocks the loop. Reachable since the pin bump (T-2087),
// and called by nothing until this: not by the SDK, not by us.
//
// **Why the second line, two minutes later.** `FullChargeCapacity()` is loaded
// from data memory "on initialization" (SLUUBD4A 1.1.2), and on this board that
// reload outlasts the write by *minutes*, not milliseconds. Measured 2026-11-26:
// the register still read 3000 a minute after a successful write and across a
// reboot, and 1500 some time inside the next 24. That lag read as a failed
// write for most of an afternoon and sent this task down a wrong path, so the
// log now states both moments rather than the first one.
namespace gaugeload {

// Past the first renders, so a boot-time I2C sweep is not competing with them.
constexpr unsigned long kStartMs = 10000;
// The normal run is about 8 s. Far enough past it that a healthy board never
// trips it, near enough to land in a boot log somebody is reading.
constexpr unsigned long kStuckMs = 30000;
// How long to give FullChargeCapacity() to follow the data memory before
// printing what it settled on.
constexpr unsigned long kSettleMs = 120000;

// A capacity no cell in this product line has. The gauge answers with bus idle
// bytes while it re-initialises after a write -- `0xFF00` printed as
// `dc=65280 mAh` on board A, 2026-11-26, in the one log line whose job is to be
// believed. That reads as a destroyed gauge and is only an impatient read.
bool plausibleMah(const uint16_t mah) { return mah > 0 && mah < 20000; }

// `DesignCapacity()` and `FullChargeCapacity()`, the two registers the
// percentage is computed from. Read here rather than through BatteryMonitor
// because its public Status carries a percentage and not a capacity -- and a
// percentage is the wrong instrument: it falls back to voltage when the gauge
// read fails, so the first version of this log said 100 % while the gauge
// itself said 63 %.
//
// Up to two seconds, because the read immediately after EXIT_CFG_UPDATE is the
// one that lies. Still far short of what FullChargeCapacity() needs to follow
// the data memory -- that is minutes, and is what the second log line is for.
bool readCapacities(uint16_t& dc, uint16_t& fcc) {
  const uint8_t addr = BoardConfig::ACTIVE.batteryGauge.gaugeAddr;
  powerbus::begin();
  for (int i = 0; i < 20; ++i) {
    if (powerbus::read16(addr, 0x3C, dc) && powerbus::read16(addr, 0x12, fcc) && plausibleMah(dc) &&
        plausibleMah(fcc)) {
      return true;
    }
    delay(100);
  }
  return false;
}

enum Phase : uint8_t { Loading, Settling, Done };
Phase phase = Loading;

// **True while the SDK's sequence is in flight, so sleep can wait for it.**
// `tick()` runs after loop()'s auto-sleep check, and deep sleep is a chip
// reset: cut between ENTER_CFG_UPDATE and EXIT_CFG_UPDATE, the gauge is left
// with gauging suspended until something boots and finishes the job. The window
// is about 8 s, once per boot, on one board -- and bounded by kStuckMs, which
// retires the phase rather than holding sleep off forever.
bool busy() { return phase == Loading; }

void tick() {
  static unsigned long startedMs = 0;
  static unsigned long doneMs = 0;
  static uint16_t dcAtDone = 0;
  static uint16_t fccAtDone = 0;

  if (phase == Done) return;

  // **One board, not whatever the profile says.** The SDK reads
  // `batteryGauge.designCapacityMah != 0` as consent, and both X3 profiles set
  // 650 -- the **X4's** spec-sheet figure, with no Xteink source behind it for
  // the X3, shipping in the same `env:default` binary the X3 runs. A real X3 was
  // read on 2026-11-26 and holds TI's 3000 with its gauge unsealed, so the write
  // would go straight through; it is persistent, and the gauge learns
  // FullChargeCapacity back down at most 256 mAh per cycle (SLUUBD4A 1.1.3).
  // Widening this needs an Xteink figure for that cell first -- parent
  // `docs/TODO.md`, T-2089. Same gate, same reason, as CMD:BATT PROVISION.
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::LilyGoT5S3) {
    phase = Done;
    return;
  }
  if (millis() < kStartMs) return;

  if (phase == Loading) {
    if (startedMs == 0) startedMs = millis();
    if (BatteryMonitor::loadDesignCapacity()) {
      if (millis() - startedMs > kStuckMs) {
        // **It gives up rather than polling for the life of the session.** The
        // first version only logged and kept calling, which is a timeout that
        // turns nothing off. The gauge retries from scratch on the next boot.
        phase = Done;
        LOG_ERR("GAUGE", "Design capacity load gave up after %lu ms", millis() - startedMs);
      }
      return;
    }
    doneMs = millis();
    const bool readable = readCapacities(dcAtDone, fccAtDone);
    const uint16_t want = BoardConfig::ACTIVE.batteryGauge.designCapacityMah;
    if (readable) {
      // **An ERR when the gauge did not end up where it was sent.** The SDK's
      // step 0 returns without writing on any Design Capacity that is neither
      // TI's 3000 nor the target, so a gauge sitting at some third value logs a
      // perfectly clean "settled" line and stays wrong. Only Design Capacity is
      // judged here: FullChargeCapacity follows it minutes later, which is what
      // the second line below is for.
      if (dcAtDone != want) {
        LOG_ERR("GAUGE", "Design capacity is %u mAh, not the %u this board's cell needs (fcc=%u)",
                static_cast<unsigned>(dcAtDone), static_cast<unsigned>(want), static_cast<unsigned>(fccAtDone));
      }
      LOG_INF("GAUGE", "Design capacity load settled in %lu ms: dc=%u fcc=%u mAh (cell is %u)", doneMs - startedMs,
              static_cast<unsigned>(dcAtDone), static_cast<unsigned>(fccAtDone), static_cast<unsigned>(want));
    } else {
      dcAtDone = fccAtDone = 0;
      LOG_INF("GAUGE", "Design capacity load settled in %lu ms, capacities not readable yet", doneMs - startedMs);
    }
    phase = Settling;
    return;
  }

  if (millis() - doneMs < kSettleMs) return;
  phase = Done;
  uint16_t dc = 0;
  uint16_t fcc = 0;
  if (!readCapacities(dc, fcc)) {
    LOG_ERR("GAUGE", "Capacity re-read failed");
    return;
  }
  // dcAtDone == 0 means the first line could not read them, so this one is the
  // only statement about where they landed and is printed even if nothing moved.
  if (dcAtDone != 0 && dc == dcAtDone && fcc == fccAtDone) return;
  LOG_INF("GAUGE", "Capacity after %lu s: dc=%u fcc=%u mAh (was %u/%u)", kSettleMs / 1000, static_cast<unsigned>(dc),
          static_cast<unsigned>(fcc), static_cast<unsigned>(dcAtDone), static_cast<unsigned>(fccAtDone));
}

}  // namespace gaugeload
#endif  // !SIMULATOR

#ifndef SIMULATOR
// BQ25896 register writes, for the bench and for the low-voltage cut, and the
// rules they obey.
//
// Compiled on every device build, not only behind ENABLE_CHARGE_CMD: the
// low-voltage cut opens the battery FET through the same read-modify-write
// (lowVoltShipModeCut() below), and that cut is product behaviour, not a bench
// command. The CMD:CHARGE handler itself stays behind its flag.
//
// **Every write here is a read-modify-write of named bits, and there is no
// generic write command at all.** That is deliberate: the parent repo's
// docs/t5s3-power-path.md carries a "Never write these" table, and a `CMD:CHARGE
// REG 0x14 0x80` would put every one of them one typo away. REG14 bit 7
// (REG_RST) resets every register including BATFET_DIS; REG03 bit 5
// (OTG_CONFIG) drives 5 V back onto VBUS; REG00 bit 7 (EN_HIZ) drops the board
// onto the cell and makes a meter read nothing. None of them is reachable
// through this command, because no path here writes a byte a host chose.
//
// Registers and bit meanings are quoted from SLUSC76C (BQ25896, rev. C, May
// 2018), tables 9, 13, 15 and 20-24, via the parent repo's power-path doc.
namespace bq25896 {

constexpr uint8_t kRegAdcCtrl = 0x02;     // CONV_START bit 7, CONV_RATE bit 6
constexpr uint8_t kRegChargeCtrl = 0x03;  // CHG_CONFIG bit 4 (bit 5 is OTG -- never touched)
constexpr uint8_t kRegWatchdog = 0x07;    // WATCHDOG[1:0] in bits 5:4
constexpr uint8_t kRegBatfet = 0x09;      // BATFET_DIS bit 5
constexpr uint8_t kRegStatus = 0x0B;      // VBUS_STAT 7:5, CHRG_STAT 4:3, PG_STAT 2
constexpr uint8_t kRegFault = 0x0C;       // WATCHDOG_FAULT bit 7
constexpr uint8_t kRegBatV = 0x0E;        // BATV[6:0], 20 mV/LSB, offset 2.304 V
constexpr uint8_t kRegSysV = 0x0F;        // SYSV[6:0], 20 mV/LSB, offset 2.304 V
constexpr uint8_t kRegVbusV = 0x11;       // VBUSV[6:0], 100 mV/LSB, offset 2.6 V
constexpr uint8_t kRegIchg = 0x12;        // ICHGR[6:0], 50 mA/LSB, charge current only
constexpr uint8_t kRegPart = 0x14;        // PN[5:3] = 000 for bq25896; bit 7 is REG_RST, never written

uint8_t address() { return BoardConfig::ACTIVE.batteryGauge.chargerAddr; }

// Set the bits in `mask` to `value` (masked), leaving every other bit as read.
// Returns false if either half of the transaction failed, so a caller never
// reports a write that did not land.
bool updateBits(uint8_t reg, uint8_t mask, uint8_t value) {
  uint8_t current = 0;
  if (!powerbus::read8(address(), reg, current)) return false;
  const uint8_t next = static_cast<uint8_t>((current & ~mask) | (value & mask));
  if (!powerbus::write8(address(), reg, next)) return false;
  // Read back rather than trust the ACK: the watchdog bits and CHG_CONFIG are
  // exactly the bits the chip is allowed to change under us, and a bench number
  // taken against a state nobody confirmed is the failure this task exists to
  // stop repeating.
  uint8_t verify = 0;
  if (!powerbus::read8(address(), reg, verify)) return false;
  return (verify & mask) == (value & mask);
}

// The watchdog's own encoding, both ways. 00 disable, 01 40 s (reset default),
// 10 80 s, 11 160 s (Table 13, p.39).
uint16_t watchdogSeconds(uint8_t reg07) {
  switch ((reg07 >> 4) & 0x03) {
    case 0:
      return 0;
    case 1:
      return 40;
    case 2:
      return 80;
    default:
      return 160;
  }
}

bool watchdogBitsFromSeconds(long seconds, uint8_t& bits) {
  switch (seconds) {
    case 0:
      bits = 0;
      return true;
    case 40:
      bits = 1;
      return true;
    case 80:
      bits = 2;
      return true;
    case 160:
      bits = 3;
      return true;
    default:
      return false;
  }
}

// True when an input source is attached. VBUS_STAT (REG0B bits 7:5) is 000 only
// when there is no input. This gates the BATFET experiment: BATFET_DIS with no
// VBUS *is* ship mode -- SYS drops, the ESP32 stops, and only the S4 button or
// an adapter brings the board back (SLUSC76C p.26). A bench command that can
// park the board in that state is a command that will, eventually.
bool vbusPresent(uint8_t reg0b) { return ((reg0b >> 5) & 0x07) != 0; }

}  // namespace bq25896
#endif  // !SIMULATOR
FontCacheManager fontCacheManager(renderer.getFontMap(), renderer.getSdCardFonts());
static unsigned long allowSleepAt = 0;

// Fonts
EpdFont notoserif14RegularFont(&notoserif_14_regular);
EpdFont notoserif14BoldFont(&notoserif_14_bold);
EpdFont notoserif14ItalicFont(&notoserif_14_italic);
EpdFont notoserif14BoldItalicFont(&notoserif_14_bolditalic);
EpdFontFamily notoserif14FontFamily(&notoserif14RegularFont, &notoserif14BoldFont, &notoserif14ItalicFont,
                                    &notoserif14BoldItalicFont);
#ifndef OMIT_FONTS
EpdFont notoserif12RegularFont(&notoserif_12_regular);
EpdFont notoserif12BoldFont(&notoserif_12_bold);
EpdFont notoserif12ItalicFont(&notoserif_12_italic);
EpdFont notoserif12BoldItalicFont(&notoserif_12_bolditalic);
EpdFontFamily notoserif12FontFamily(&notoserif12RegularFont, &notoserif12BoldFont, &notoserif12ItalicFont,
                                    &notoserif12BoldItalicFont);
EpdFont notoserif16RegularFont(&notoserif_16_regular);
EpdFont notoserif16BoldFont(&notoserif_16_bold);
EpdFont notoserif16ItalicFont(&notoserif_16_italic);
EpdFont notoserif16BoldItalicFont(&notoserif_16_bolditalic);
EpdFontFamily notoserif16FontFamily(&notoserif16RegularFont, &notoserif16BoldFont, &notoserif16ItalicFont,
                                    &notoserif16BoldItalicFont);
EpdFont notoserif18RegularFont(&notoserif_18_regular);
EpdFont notoserif18BoldFont(&notoserif_18_bold);
EpdFont notoserif18ItalicFont(&notoserif_18_italic);
EpdFont notoserif18BoldItalicFont(&notoserif_18_bolditalic);
EpdFontFamily notoserif18FontFamily(&notoserif18RegularFont, &notoserif18BoldFont, &notoserif18ItalicFont,
                                    &notoserif18BoldItalicFont);

EpdFont notosans12RegularFont(&notosans_12_regular);
EpdFont notosans12BoldFont(&notosans_12_bold);
EpdFont notosans12ItalicFont(&notosans_12_italic);
EpdFont notosans12BoldItalicFont(&notosans_12_bolditalic);
EpdFontFamily notosans12FontFamily(&notosans12RegularFont, &notosans12BoldFont, &notosans12ItalicFont,
                                   &notosans12BoldItalicFont);
EpdFont notosans14RegularFont(&notosans_14_regular);
EpdFont notosans14BoldFont(&notosans_14_bold);
EpdFont notosans14ItalicFont(&notosans_14_italic);
EpdFont notosans14BoldItalicFont(&notosans_14_bolditalic);
EpdFontFamily notosans14FontFamily(&notosans14RegularFont, &notosans14BoldFont, &notosans14ItalicFont,
                                   &notosans14BoldItalicFont);
EpdFont notosans16RegularFont(&notosans_16_regular);
EpdFont notosans16BoldFont(&notosans_16_bold);
EpdFont notosans16ItalicFont(&notosans_16_italic);
EpdFont notosans16BoldItalicFont(&notosans_16_bolditalic);
EpdFontFamily notosans16FontFamily(&notosans16RegularFont, &notosans16BoldFont, &notosans16ItalicFont,
                                   &notosans16BoldItalicFont);
EpdFont notosans18RegularFont(&notosans_18_regular);
EpdFont notosans18BoldFont(&notosans_18_bold);
EpdFont notosans18ItalicFont(&notosans_18_italic);
EpdFont notosans18BoldItalicFont(&notosans_18_bolditalic);
EpdFontFamily notosans18FontFamily(&notosans18RegularFont, &notosans18BoldFont, &notosans18ItalicFont,
                                   &notosans18BoldItalicFont);

#endif  // OMIT_FONTS

EpdFont smallFont(&notosans_8_regular);
EpdFontFamily smallFontFamily(&smallFont);

// The map's own small face: a 12 px line, where the smallest face before it was
// 23 px. It exists for the contour height numbers, which have to be readable
// without becoming the loudest thing on a terrain frame. Regular only -- a
// number has no second tier (docs/place-labels.md, "The font").
EpdFont mapSmallFont(&ubuntu_5_regular);
EpdFontFamily mapSmallFontFamily(&mapSmallFont);

EpdFont ui10RegularFont(&ubuntu_10_regular);
EpdFont ui10BoldFont(&ubuntu_10_bold);
EpdFontFamily ui10FontFamily(&ui10RegularFont, &ui10BoldFont);

EpdFont ui12RegularFont(&ubuntu_12_regular);
EpdFont ui12BoldFont(&ubuntu_12_bold);
EpdFontFamily ui12FontFamily(&ui12RegularFont, &ui12BoldFont);

// measurement of power button press duration calibration value
unsigned long t1 = 0;
unsigned long t2 = 0;

// Definitions for SilentRestart.h. RTC_NOINIT survives ESP.restart() but not power loss.
RTC_NOINIT_ATTR uint32_t silentRebootMagic;
RTC_NOINIT_ATTR uint32_t silentRebootTarget;
constexpr uint32_t SILENT_REBOOT_MAGIC = 0xC1EAB007;
constexpr uint32_t SILENT_REBOOT_TARGET_HOME = 0;
constexpr uint32_t SILENT_REBOOT_TARGET_READER = 1;

// How the device is coming back to life, resolved once at boot. Both resume
// flows suppress the splash and leave the panel holding its pre-boot frame; a
// plain boot shows the splash. See setup() for the resolution.
enum class BootResume : uint8_t {
  Splash,       // cold boot, flash, panic, or plain reboot
  Silent,       // heap-defrag ESP.restart() (RTC flag; lost on power loss)
  QuickResume,  // wake from a quick-resume deep sleep (SD flag; survives power loss)
};

// Latched true once enterDeepSleep() commits to sleeping, before it tears down
// the current activity. WiFi activities call silentRestart() in onExit() to
// clear heap fragmentation on the way out, but deep sleep is a full chip reset
// on wake and already clears the heap, so rebooting here would just power the
// device back up against the user's sleep gesture. Never cleared:
// startDeepSleep() does not return, so a set latch only ends at the wakeup reset.
static bool deepSleepInProgress = false;

void silentRestart() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  silentRebootTarget = SILENT_REBOOT_TARGET_HOME;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=home)");
  // E-ink retains the previous frame until Home's first paint lands (~2-3s).
  // Without an overlay, users don't see the reboot and fire input through to
  // Home. Select on the default selectorIndex=0 then opens the most-recent
  // book, looking like a trampoline back to the reader they just exited.
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
#ifdef FREEINK_CAP_LORA
  // A restart clears the SoC, not the I2C expander that holds the radio's rail,
  // and it leaves LORA_RST undriven -- same hazard as deep sleep.
  loraStop();
#endif
  ESP.restart();
}

void silentRestartToReader() {
  if (deepSleepInProgress) return;  // sleeping supersedes the heap-defrag reboot
  silentRebootTarget = SILENT_REBOOT_TARGET_READER;
  silentRebootMagic = SILENT_REBOOT_MAGIC;
  LOG_DBG("MAIN", "Silent restart (target=reader)");
  GUI.drawPopup(renderer, tr(STR_LOADING_POPUP));
  delay(50);
#ifdef FREEINK_CAP_LORA
  // A restart clears the SoC, not the I2C expander that holds the radio's rail,
  // and it leaves LORA_RST undriven -- same hazard as deep sleep.
  loraStop();
#endif
  ESP.restart();
}

// Chunked, retrying write for a bulk buffer over logSerial. A single
// logSerial.write() call gives up as soon as HWCDC's TX ring buffer (256
// bytes by default) fills and the host doesn't drain it inside the ~1ms
// window set by setTxTimeoutMs(1) in setup() -- confirmed on real hardware
// (docs/debug-screenshot-channel-plan.md): a 48,000-byte write() returned
// anywhere from ~300 bytes to the full count, unpredictably. That per-call
// timeout is load-bearing elsewhere and stays as-is; this loop just retries
// the remainder across many short calls instead of trusting one to finish,
// bounded by a total timeout so a genuinely dead link still returns.
size_t writeAllChunked(uint8_t* data, size_t len, uint32_t totalTimeoutMs) {
  size_t sent = 0;
  const unsigned long deadline = millis() + totalTimeoutMs;
  while (sent < len) {
    const int avail = logSerial.availableForWrite();
    if (avail <= 0) {
      if (static_cast<long>(millis() - deadline) >= 0) break;
      delay(2);
      continue;
    }
    const size_t want = static_cast<size_t>(avail) < (len - sent) ? static_cast<size_t>(avail) : (len - sent);
    const size_t written = logSerial.write(data + sent, want);
    sent += written;
    if (written == 0) {
      if (static_cast<long>(millis() - deadline) >= 0) break;
      delay(2);
    }
  }
  return sent;
}

// Plane bands from GrayscaleFrame::replayPlanes, straight onto the wire in the
// order they arrive (LSB plane first, then MSB, each band in y order). Counts
// what actually went out so the handler can report a truncated dump.
static size_t screenshotPlaneBytes = 0;
static void screenshotPlaneSink(void*, bool, const uint8_t* rows, int, int numRows) {
  const size_t len = static_cast<size_t>(display.getDisplayWidthBytes()) * static_cast<size_t>(numRows);
  screenshotPlaneBytes += writeAllChunked(const_cast<uint8_t*>(rows), len, /*totalTimeoutMs=*/3000);
}

void waitForPowerRelease() {
  sampleInput();
  while (gpio.isPressed(HalGPIO::BTN_POWER)) {
    delay(50);
    sampleInput();
  }
}

constexpr char SLEEP_FRAME_FILE[] = "/.crosspoint/sleep_frame.bin";

static void saveSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForWrite("SLP", SLEEP_FRAME_FILE, file)) return;
  file.write(renderer.getFrameBuffer(), renderer.getBufferSize());
  file.close();
}

static bool loadSleepFrameBuffer() {
  HalFile file;
  if (!Storage.openFileForRead("SLP", SLEEP_FRAME_FILE, file)) return false;
  const size_t bufferSize = display.getBufferSize();
  const size_t bytesRead = file.read(display.getFrameBuffer(), bufferSize);
  file.close();
  if (bytesRead != bufferSize) {
    Storage.remove(SLEEP_FRAME_FILE);
    return false;
  }
  Storage.remove(SLEEP_FRAME_FILE);
  return true;
}

#ifndef SIMULATOR
// The low-voltage cut's stronger half on the T5 S3 Pro: open the battery FET
// (BQ25896 BATFET_DIS, ship mode) instead of only sleeping the ESP32. Called
// from enterDeepSleep() after the message is on the panel and every peripheral
// is parked, so the board goes dark holding "Battery empty". Does not return on
// success: SYS falls to zero and the ESP32 loses its supply with the write.
// Returns false, with the bit cleared again, whenever it did not or could not
// cut, and the caller then deep-sleeps as before.
//
// Why ship mode: deep sleep leaves the board's floor draining the cell, and on
// board A that drain ran on until the charger's own depletion cut, after which
// only USB brought the board back (parent docs/BUGS.md, BUG-040). Ship mode
// leaves only the charger's and the gauge's quiescent draw, and the power
// button wakes it: S4 sits on the charger's QON pin, and a QON high-to-low
// held tSHIPMODE (0.9-1.3 s) exits ship mode (SLUSC76C 9.2.10.2). The vendor's
// own power-off is the same write (LilyGo factory firmware ui_port.cpp,
// PPM.shutdown(), which is REG09 |= 0x20 and nothing else -- parent
// docs/t5s3-power-path.md), and so is Meshtastic's on this board
// (src/sleep.cpp doDeepSleep(), PPM->shutdown() under HAS_PPM, which
// variants/esp32s3/t5s3_epaper/variant.h sets; commit 48167136). Meshtastic
// uses it only for "sleep forever", because a timed wake needs the RTC, and
// the cut is exactly that case: nothing on this board wakes on a timer.
//
// The wake is a power-on reset, not a deep-sleep wake: RTC memory is lost, so
// CMD:LOWVOLT SIM does not survive it, and the boot guard reads the real cell.
static bool lowVoltShipModeCut() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  const bool hasCharger = BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3 && g.chargerAddr != 0 &&
                          g.chargerType == BoardConfig::ChargerType::Bq25896;
  if (!hasCharger) return false;

  powerbus::begin();  // a no-op when the bus is already up (Wire.cpp)
  uint8_t reg0b = 0;
  uint8_t reg11 = 0;
  const bool readsOk = powerbus::read8(g.chargerAddr, bq25896::kRegStatus, reg0b) &&
                       powerbus::read8(g.chargerAddr, bq25896::kRegVbusV, reg11);
  if (lowvolt::cutAction(hasCharger, readsOk, reg0b, reg11) != lowvolt::CutAction::ShipMode) {
    LOG_INF("LOWV", "cut: deep sleep, not ship mode (reads_ok=%d reg0b=0x%02X reg11=0x%02X)", static_cast<int>(readsOk),
            static_cast<unsigned>(reg0b), static_cast<unsigned>(reg11));
    return false;
  }

  uint8_t reg09 = 0;
  if (!powerbus::read8(g.chargerAddr, bq25896::kRegBatfet, reg09)) {
    LOG_ERR("LOWV", "cut: REG09 read failed, deep sleep instead");
    return false;
  }
  LOG_INF("LOWV", "cut: ship mode, BATFET_DIS (reg0b=0x%02X reg11=0x%02X reg09=0x%02X)", static_cast<unsigned>(reg0b),
          static_cast<unsigned>(reg11), static_cast<unsigned>(reg09));
  delay(20);  // let the log line leave before the rail does

  // BATFET_DIS (bit 5) set and BATFET_DLY (bit 3) cleared in one write. DLY's
  // reset value is already 0; it is written anyway because "off now" is the
  // whole point here, and a delayed turn-off (tSM_DLY, 10-15 s) would outlast
  // the fallback check below and make it clear the bit again. Every other bit
  // stays as read: no byte a host chose, same rule as CMD:CHARGE. Not
  // bq25896::updateBits(), whose read-back cannot succeed once SYS is gone.
  const uint8_t next = static_cast<uint8_t>((reg09 & ~0x28) | 0x20);
  powerbus::write8(g.chargerAddr, bq25896::kRegBatfet, next);

  // Still running two seconds on means the cut did not happen: the write
  // failed, or an input arrived between the check and the write. Either way
  // undo the bit, because left set with an input present it keeps the cell
  // off the charger (it is honoured with VBUS present, and charges nothing).
  delay(2000);
  const bool cleared = bq25896::updateBits(bq25896::kRegBatfet, 0x20, 0x00);
  uint8_t reg0bAfter = 0;
  powerbus::read8(g.chargerAddr, bq25896::kRegStatus, reg0bAfter);
  LOG_ERR("LOWV", "cut: still powered after BATFET_DIS (reg0b=0x%02X, bit cleared %d), deep sleep instead",
          static_cast<unsigned>(reg0bAfter), static_cast<int>(cleared));
  return false;
}
#endif  // !SIMULATOR

#if defined(FREEINK_CAP_GNSS) || defined(FREEINK_CAP_LORA)
// Cut the shared GNSS/LoRa rail for deep sleep, whoever holds it. The last step
// of the vendor's sequence (LilyGo T5S3-4.7-e-paper-PRO,
// examples/factory/main/ui_port.cpp: sleep the radio, drive NRESET low, hold
// the pad, then cut the rail), and the step this firmware was missing.
//
// **Why it exists: board A lost about 1 Ah asleep in one night.** Measured
// 2026-12-09/10 on the BQ27220 gauge (CMD:BATT GAUGE): put to sleep from the
// map with GNSS on at rm_mah 1127, woken 13.5 h later (reset=8, a deep-sleep
// wake) at rm_mah 95 -- about 76 mA average, against the vendor's ~0.87 mA
// for the whole board asleep. The map's exit hands the rail to the linger
// timer (gnssPowerEnable()), deep sleep stops the timer, and the PCA9535
// keeps its output register, so the rail stayed up all night with the
// receiver running on it.
//
// Forced, not through t5s3RailHold(): that one skips the expander whenever the
// mask already reads empty, and the mask is RAM -- a soft reset (panic,
// ESP.restart()) zeroes it while the expander still holds the rail up. Here
// the pin is written low whatever the mask says. A CMD:GNSS ON session ends
// first so its UART is closed before the receiver loses power.
static void t5s3RailCutForSleep() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::LilyGoT5S3) return;
#ifdef FREEINK_CAP_GNSS
  if (gnss.running()) gnss.end();  // sets the linger user again; cleared below
#endif
  if (!BoardT5S3::pca9535Present()) BoardT5S3::beginI2C();
  // Level before direction, same order as t5s3RailHold(): output first would
  // drive whatever the output register holds.
  const bool level = BoardT5S3::writePca9535Pin(PCA9535_IO00_LORA_GPS_EN, false);
  const bool dir = BoardT5S3::setPca9535PinMode(PCA9535_IO00_LORA_GPS_EN, OUTPUT);
  const uint8_t usersBefore = t5s3RailUsers;
  t5s3RailUsers = 0;
  // A failed write is logged, never retried into a loop: the board is going to
  // sleep either way, and the line says which sleep will drain the cell.
  LOG_INF("MAIN", "sleep: GNSS/LoRa rail cut (users were 0x%02X, write %s)", static_cast<unsigned>(usersBefore),
          (level && dir) ? "ok" : "FAILED -- rail may stay up asleep");
}
#endif

#if FREEINK_DEVICE_LILYGO
// Park the GT911 touch controller for deep sleep (T5 S3 Pro, T-2146).
//
// Why: nothing else stops it. The GT911 sits on the always-on 3V3 with no
// switched rail on this board (BoardConfig LILYGO_T5_PRO_GT911: powerEnable
// unassigned), so the SDK's powerDownRailsForSleep() has nothing to cut and the
// controller keeps scanning the glass all night. With the GNSS/LoRa rail cut
// (T-2145), board A still drew 34.3 mA at VBUS in deep sleep, 2026-12-10, USB
// meter, charging off. Every other firmware for this board parks it first:
// LilyGo's factory ui_sleep(), OpenTrailPaper's shutdownDevice() and
// T5-Offline-GPS's powerOff() all send the GT911 sleep command (SensorLib
// TouchDrvGT911::sleep(): INT driven low, then 0x05 to command register 0x8040),
// and the first two also hold TOUCH_RST low through the sleep. This copies the
// vendor's sequence.
//
// The reset hold has a boot half: a held pad ignores digitalWrite(), so the
// GT911's reset-and-address dance in beginGt911() would be a no-op and touch
// would never come back. setup() releases this pad before gpio.begin() for that
// reason, the same pairing LORA_RST has.
static void t5s3TouchSleepForSleep() {
  if (BoardConfig::ACTIVE.board != BoardConfig::Board::LilyGoT5S3) return;
  const auto& t = BoardConfig::ACTIVE.touch;
  if (t.reset < 0) return;

  uint8_t addr = 0;
  for (const uint8_t a : {t.i2cAddress, t.i2cAddressAlt}) {
    if (a == 0) continue;
    Wire.beginTransmission(a);
    if (Wire.endTransmission() == 0) {
      addr = a;
      break;
    }
  }
  bool cmdOk = false;
  if (addr != 0) {
    if (t.irq >= 0) {
      pinMode(t.irq, OUTPUT);
      digitalWrite(t.irq, LOW);
    }
    Wire.beginTransmission(addr);
    Wire.write(0x80);  // command register 0x8040, high byte first
    Wire.write(0x40);
    Wire.write(0x05);  // enter sleep
    cmdOk = (Wire.endTransmission() == 0);
  }

  // Reset held low whatever the command did: a GT911 that missed the sleep
  // command is still stopped by its reset, which is the stronger of the two.
  gpio_hold_dis(static_cast<gpio_num_t>(t.reset));
  pinMode(t.reset, OUTPUT);
  digitalWrite(t.reset, LOW);
  gpio_hold_en(static_cast<gpio_num_t>(t.reset));
  gpio_deep_sleep_hold_en();
  LOG_INF("MAIN", "sleep: GT911 parked (addr 0x%02X, sleep cmd %s, RST%d held low)", static_cast<unsigned>(addr),
          addr == 0 ? "skipped, no ACK" : (cmdOk ? "ok" : "FAILED"), static_cast<int>(t.reset));
}
#endif

// Enter deep sleep mode.
//
// `message`, when given, replaces the sleep screen with a full-screen line of
// text and turns quick resume off for this one sleep. It exists for the
// low-voltage floor (T-2142): a device that went dark because its cell was
// empty must say so, or the next power press that does nothing reads as a dead
// board -- which is exactly the field report BUG-040 came from. Quick resume is
// off because its frame would be the message, restored over a boot the rider
// expected to land somewhere useful.
//
// `batteryCut` is the low-voltage cut and the boot guard's refusal: on a board
// that can disconnect its cell (the T5 S3 Pro's charger) the last step is ship
// mode instead of deep sleep, see lowVoltShipModeCut().
void enterDeepSleep(bool fromTimeout = false, const char* message = nullptr, bool batteryCut = false) {
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // The wallet key goes first, before anything here can fail or take a lock. Deep
  // sleep is a chip reset on wake, so RAM does not survive it -- but "the RAM is
  // gone anyway" is an argument about what usually happens, and a key is wiped
  // because it is asked to be, not because something else probably did it
  // (docs/wallet-crypto.md, "The key's lifetime").
  wallet::Session::instance().clear("sleep");
#endif

  HalPowerManager::Lock powerLock;  // Ensure we are at normal CPU frequency for sleep preparation
  if (!gLowVoltBootRefused) {
    APP_STATE.lastSleepFromReader = activityManager.isReaderActivity();
    // Read from the live activity, before goToSleep() tears it down, for the same
    // reason lastSleepFromReader is: afterwards there is nothing left to ask.
    APP_STATE.lastSleepActivity =
        activityManager.isMapActivity() ? CrossPointState::SLEEP_ACTIVITY_MAP : CrossPointState::SLEEP_ACTIVITY_OTHER;
  }

  const bool isQuickResumeSleep =
      message == nullptr &&
      (SETTINGS.sleepScreen == CrossPointSettings::SLEEP_SCREEN_MODE::QUICK_RESUME ||
       (fromTimeout &&
        SETTINGS.quickResumeSleepScreen == CrossPointSettings::QUICK_RESUME_SLEEP_SCREEN::QUICK_RESUME_AFTER_TIMEOUT));
  APP_STATE.showBootScreen = !isQuickResumeSleep;

  APP_STATE.saveToFile();

  // Commit to sleeping before goToSleep() runs the outgoing activity's onExit():
  // a WiFi activity would otherwise silentRestart() here and reboot instead.
  deepSleepInProgress = true;
  if (message != nullptr) {
    // HALF, not the message activity's default FAST: this frame is what the
    // panel holds for the whole sleep, and a fast waveform over the map leaves
    // the map ghosting through it.
    activityManager.goToFullScreenMessage(message, EpdFontFamily::BOLD, HalDisplay::HALF_REFRESH);
    activityManager.loop();  // render now -- same reason goToSleep() does
  } else {
    activityManager.goToSleep(fromTimeout);
  }

  if (isQuickResumeSleep) {
    saveSleepFrameBuffer();
  }

  // Tear down WiFi so the modem power domain isn't held alive across deep sleep.
  // Wake from deep sleep is effectively a chip reset, so no state needs to survive.
  if (WiFi.getMode() != WIFI_MODE_NULL) {
    WiFi.disconnect(true);
    WiFi.mode(WIFI_OFF);
  }

#ifdef FREEINK_CAP_LORA
  // The radio does not survive this on its own, and "not surviving" is the
  // dangerous direction here. The PCA9535 keeps the shared GNSS/LoRa rail
  // powered across deep sleep -- it is an external chip with its own output
  // register -- while LORA_RST reverts to an undriven input at reset, so a
  // radio left listening would wake up powered, out of reset and selected on
  // the SD card's bus. Park it while the rail is still ours, the same reason
  // the frontlight is turned off below.
  loraStop();

  // **loraStop() is not enough on its own, found in review 2026-09-16.** It
  // releases only the LoRa user of the shared rail: with the GNSS receiver
  // holding the other one, the rail stays up through deep sleep, GPIO1 goes
  // hi-Z as the SoC sleeps, and the SX1262's own reset pull-up then takes the
  // radio out of reset -- powered and on the card's bus, which is the exact
  // state this block exists to prevent.
  //
  // The latch is half the vendor's own sequence
  // (LilyGo T5S3-4.7-e-paper-PRO, examples/factory/main/ui_port.cpp: sleep the
  // radio, drive NRESET low, hold the pad, then cut the rail). The matching
  // release lives in setup() -- a held pad ignores digitalWrite(), so without
  // it the next boot could not reset the radio at all.
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3) {
    pinMode(T5S3_LORA_RST, OUTPUT);
    digitalWrite(T5S3_LORA_RST, LOW);
    gpio_hold_en(static_cast<gpio_num_t>(T5S3_LORA_RST));
    gpio_deep_sleep_hold_en();
  }
#endif
#if defined(FREEINK_CAP_GNSS) || defined(FREEINK_CAP_LORA)
  // The other half, and the step that was missing until 2026-12-10: cut the
  // rail after the radio is parked and its reset is held. Without it the GNSS
  // linger kept the rail up through a whole night's sleep
  // (t5s3RailCutForSleep() has the measurement). The NRESET hold above stays:
  // it is what keeps the radio off the card's bus if this write ever fails.
  t5s3RailCutForSleep();
#endif
#if FREEINK_DEVICE_LILYGO
  // After the rail cut: both run on the same I2C bus, and the expander write
  // matters more if the bus is going to misbehave. t5s3TouchSleepForSleep()
  // has the measurement.
  t5s3TouchSleepForSleep();
#endif

  halTiltSensor.deepSleep();
  // Inert on a board without one. The light is a hold away from being left on
  // in a bag, and deep sleep stops the LEDC peripheral without defining what
  // the pin does afterwards, so drive it off while the rail is still ours.
  frontlight.off();
  display.deepSleep();
#ifndef SIMULATOR
  // After the panel has its last frame and every peripheral is parked: the
  // panel holds "Battery empty" with no power at all, and nothing is left
  // mid-transaction when SYS goes.
  if (batteryCut) lowVoltShipModeCut();  // returns only when it did not cut
#else
  (void)batteryCut;
#endif
  LOG_DBG("MAIN", "Entering deep sleep");

  powerManager.startDeepSleep(gpio);
}

// ---- The low-voltage floor (T-2142) ----------------------------------------
//
// The decisions are in LowVoltageLadder.h, host-tested; this is the I/O around
// them. Parent docs/BUGS.md BUG-040 has why it exists: three discharges on one
// board ran to 2.5 to 2.6 V with nothing in this firmware reacting.
//
// What each rung does, and why that much and no more:
//  - Warn: one popup. The rider may be minutes from a charger, and the battery
//    icon reading 0 % already says the same thing to anyone who looks at it.
//  - Shed: LoRa off and held off. It is the only radio here that serves
//    nobody's position: BLE is the position source on a phone-fed board, the
//    receiver on a T5 S3 Pro, and dropping either would turn the device into a
//    paper map with no dot -- the one thing it exists to show. Wi-Fi is not
//    touched: it only runs inside a screen the rider opened on purpose, and the
//    cut tears it down anyway.
//  - Cut: sleep with a message, before the hardware ends the discharge for us.
//    On the T5 S3 Pro the cut opens the battery FET (BQ25896 ship mode,
//    lowVoltShipModeCut()) when the charger reports no input, and deep-sleeps
//    when it reports one. On the X4 deep sleep is a real battery disconnect
//    already (HalPowerManager::startDeepSleep, the GPIO13 latch). Every other
//    board deep-sleeps. The X3 has no battery cut in this tree: upstream left
//    it out of the GPIO13 latch (HalPowerManager::startDeepSleep(), 9b388513),
//    and whether its board has one is unread. See firmware
//    docs/power-management.md, "The low-voltage floor".
static lowvolt::Ladder gLowVoltLadder;
static uint16_t gLowVoltLastMv = 0;
static bool gLowVoltLastExt = false;
// When the warning popup is due to be painted over. 0 = none showing.
static uint32_t gLowVoltPopupClearAt = 0;

#ifdef ENABLE_LOWVOLT_CMD
// CMD:LOWVOLT SIM <mv>: a cell voltage the ladder reads instead of the real one,
// with external power forced absent, because the host that sends the command is
// on USB and the ladder ignores every sample taken with an input present.
//
// RTC_DATA_ATTR so it survives the cut's deep sleep and the boot guard can be
// tested too -- and consumed by the first boot that reads it, so a simulated
// empty cell can refuse exactly one boot and never lock a board out. A board
// that cannot be woken is a board that has to be opened, and no board here is
// ever opened (parent docs/hardware-policy.md).
RTC_DATA_ATTR static uint16_t gLowVoltSimMv = 0;
#endif

// Returns true when the reading is the simulated one.
static bool lowVoltReadCell(uint16_t& mv, bool& externalPower, bool consumeSim) {
#ifdef ENABLE_LOWVOLT_CMD
  if (gLowVoltSimMv != 0) {
    mv = gLowVoltSimMv;
    externalPower = false;
    if (consumeSim) gLowVoltSimMv = 0;
    return true;
  }
#else
  (void)consumeSim;
#endif
  mv = powerManager.getBatteryMillivolts();
  // isUsbConnected() falls back to "charging" on boards with no USB-detect
  // line (X4 Pro, T5 S3 Pro). That misses one case: an input present while the
  // charger declines to charge, which a cold cell under JEITA does. Then the
  // ladder may cut a device that USB is actually running. Accepted: that is a
  // nuisance on a flat cell, and the opposite mistake -- trusting an input that
  // is not there -- is the one that runs a cell into the floor.
  externalPower = gpio.isUsbConnected();
  return false;
}

// The boot guard. Called once from setup(), after the display is up so the
// refusal can be seen. On a refusal it does not return: the device goes back
// to sleep showing why.
static void lowVoltBootGuard() {
  // The highest of five reads over about a second, not one read. One sample is
  // what LowVoltageLadder.h argues against for the running ladder, and here it
  // lands right after the splash refresh and SD mount; the highest is the read
  // least depressed by load, which is the one a refusal should rest on. Review
  // 2026-12-08.
  uint16_t mv = 0;
  bool ext = false;
  // A simulated cell is one value; more reads would only fetch the real cell.
  const bool simulated = lowVoltReadCell(mv, ext, /*consumeSim=*/true);
  for (int i = 1; i < 5 && !ext && !simulated; ++i) {
    delay(200);
    uint16_t again = 0;
    bool extAgain = false;
    lowVoltReadCell(again, extAgain, /*consumeSim=*/false);
    if (extAgain) ext = true;
    if (lowvolt::plausible(again) && (!lowvolt::plausible(mv) || again > mv)) mv = again;
  }
  LOG_INF("LOWV", "boot: cell %u mV (highest of the boot reads), external power %d, clear above %u mV",
          static_cast<unsigned>(mv), static_cast<int>(ext), static_cast<unsigned>(lowvolt::kBootClearMv));
  if (!lowvolt::bootRefused(mv, ext)) return;
  LOG_INF("LOWV", "boot refused: cell below the clear threshold, back to sleep");
  gLowVoltBootRefused = true;
  PowerLog::tick(/*force=*/true);  // the refusal is on the card, as rung 3
  enterDeepSleep(false, tr(STR_BATTERY_EMPTY), /*batteryCut=*/true);
}

static void lowVoltTick() {
  static uint32_t nextDueMs = 0;
  const uint32_t now = millis();

  if (gLowVoltPopupClearAt != 0 && static_cast<int32_t>(now - gLowVoltPopupClearAt) >= 0) {
    gLowVoltPopupClearAt = 0;
    activityManager.repaintAfterOverlay();
  }

  if (nextDueMs != 0 && static_cast<int32_t>(now - nextDueMs) < 0) return;
  nextDueMs = now + lowvolt::kSampleMs;

  uint16_t mv = 0;
  bool ext = false;
  lowVoltReadCell(mv, ext, /*consumeSim=*/false);
  gLowVoltLastMv = mv;
  gLowVoltLastExt = ext;

  const lowvolt::Rung before = gLowVoltLadder.rung();
  const lowvolt::Rung after = gLowVoltLadder.feed(mv, ext);
  if (after == before) {
    // A cut that a gauge write deferred (below) is retried on every sample.
    if (after != lowvolt::Rung::Cut) return;
  } else {
    LOG_INF("LOWV", "rung %u -> %u at %u mV (external power %d)", static_cast<unsigned>(before),
            static_cast<unsigned>(after), static_cast<unsigned>(mv), static_cast<int>(ext));
  }

  if (after == lowvolt::Rung::Ok) {
    // Only external power releases a rung (LowVoltageLadder.h). The shed
    // cleared every hold on the radio (meshStop()), and the map and the group
    // screen ask for it only in onEnter(), so the screen that is up asks again
    // -- otherwise a power bank plugged in mid-ride left the group radio down
    // until the rider happened to leave and re-enter the map. Review 2026-12-08.
    const bool wasShed = gLowVoltShed;
    gLowVoltShed = false;
    if (wasShed) activityManager.onLowVoltageReleased();
    return;
  }

  if (after >= lowvolt::Rung::Shed && !gLowVoltShed) {
    gLowVoltShed = true;
#ifdef FREEINK_CAP_LORA
    loraStop();
#endif
  }

  if (after == lowvolt::Rung::Cut) {
#ifndef SIMULATOR
    // A gauge data-memory write in flight outranks the cut, as it outranks the
    // sleep timer: a sequence cut off half-way leaves the gauge unsealed or
    // half-configured (gaugeload::busy()). It finishes in seconds; the next
    // sample retries.
    if (gaugeload::busy()) {
      LOG_INF("LOWV", "cut deferred: gauge write in flight");
      return;
    }
#endif
    // The next due row would never come: one now, so the card says rung 3.
    PowerLog::tick(/*force=*/true);
    enterDeepSleep(false, tr(STR_BATTERY_EMPTY), /*batteryCut=*/true);
    return;  // not reached
  }

  // Warn or Shed, reached on this sample. Painted over after a few seconds:
  // a popup left on the map would hide the map until the next redraw, which on
  // a stopped rider may be never.
  {
    RenderLock lock;
    GUI.drawPopup(renderer, tr(STR_BATTERY_LOW));
  }
  gLowVoltPopupClearAt = millis() + 5000;
  if (gLowVoltPopupClearAt == 0) gLowVoltPopupClearAt = 1;
}

uint8_t lowvolt::currentRungForLog() {
  if (gLowVoltBootRefused) return static_cast<uint8_t>(lowvolt::Rung::Cut);
  return static_cast<uint8_t>(gLowVoltLadder.rung());
}

void setupDisplayAndFonts(bool seamless = false) {
  display.begin(seamless);
  renderer.begin();
  activityManager.begin();
  LOG_DBG("MAIN", "Display initialized");

  // Initialize font decompressor for compressed reader fonts
  if (!fontDecompressor.init()) {
    LOG_ERR("MAIN", "Font decompressor init failed");
  }
  fontCacheManager.setFontDecompressor(&fontDecompressor);
  renderer.setFontCacheManager(&fontCacheManager);
  renderer.insertFont(NOTOSERIF_14_FONT_ID, notoserif14FontFamily);
#ifndef OMIT_FONTS
  renderer.insertFont(NOTOSERIF_12_FONT_ID, notoserif12FontFamily);
  renderer.insertFont(NOTOSERIF_16_FONT_ID, notoserif16FontFamily);
  renderer.insertFont(NOTOSERIF_18_FONT_ID, notoserif18FontFamily);

  renderer.insertFont(NOTOSANS_12_FONT_ID, notosans12FontFamily);
  renderer.insertFont(NOTOSANS_14_FONT_ID, notosans14FontFamily);
  renderer.insertFont(NOTOSANS_16_FONT_ID, notosans16FontFamily);
  renderer.insertFont(NOTOSANS_18_FONT_ID, notosans18FontFamily);
#endif  // OMIT_FONTS
  renderer.insertFont(UI_10_FONT_ID, ui10FontFamily);
  renderer.insertFont(UI_12_FONT_ID, ui12FontFamily);
  renderer.insertFont(SMALL_FONT_ID, smallFontFamily);
  renderer.insertFont(MAP_SMALL_FONT_ID, mapSmallFontFamily);

  // Discover and load SD card fonts
  sdFontSystem.begin(renderer);

  LOG_DBG("MAIN", "Fonts setup");
}

void setup() {
  BoardConfig::holdPowerRails();
#ifndef SIMULATOR
  // setup() runs in loopTask, so this is the loop's own priority from here on
  // (kLoopTaskPriority has why).
  vTaskPrioritySet(nullptr, kLoopTaskPriority);
#endif

  t1 = millis();

#ifdef ENABLE_SERIAL_LOG
  // Earliest possible Serial setup. The 250 ms stall before begin() lets the
  // USB Serial/JTAG peripheral finish power-on and lets the host complete USB
  // enumeration before we touch the CDC state — otherwise cold boot races
  // and the host has to be physically replugged for logs to flow. Warm reboot
  // worked without the delay because USB was already enumerated.
  delay(250);
  Serial.begin(115200);
#if LOG_SERIAL_HAS_TX_TIMEOUT
  logSerial.setTxTimeoutMs(1);  // This is a load-bearing 1. Do not modify.
  // Default TX ring buffer is 256 bytes (HWCDC::begin()). CMD:SCREENSHOT
  // dumps the 48,000-byte framebuffer through writeAllChunked(), which
  // retries around the 1ms timeout above rather than needing a bigger
  // buffer to work at all -- but 256 bytes means ~190 chunks minimum even
  // when the host keeps up. 4096 cuts that to ~12 and costs 3,840 bytes of
  // heap, negligible next to the ~118KB free heap this build reports.
  logSerial.setTxBufferSize(4096);
  // The mirror of the above, for CMD:SHOWIMAGE reading a 48,000-byte
  // framebuffer *in*. The read loop drains whatever `available()` reports, so a
  // 256-byte ring works but has to be serviced ~190 times with no slack; a host
  // burst that outruns one pass is dropped by the USB stack, not queued. Same
  // 3,840 bytes of heap for the same reason.
  logSerial.setRxBufferSize(4096);
#endif
#endif

  HalSystem::begin();

  // Read-and-clear so a panic later in setup() doesn't loop into silent reboot.
  // Bound the target range too — RTC_NOINIT memory is uninitialized on cold boot.
  const bool isSilentReboot = (silentRebootMagic == SILENT_REBOOT_MAGIC);
  const uint32_t snapshotTarget =
      (isSilentReboot && silentRebootTarget <= SILENT_REBOOT_TARGET_READER) ? silentRebootTarget : 0;
  silentRebootMagic = 0;
  silentRebootTarget = 0;

#ifdef FREEINK_CAP_LORA
  // Before anything can reach the radio: the mesh (the Group screen, the map
  // menu) or, on a devel build, CMD:LORA. The task idles on a semaphore until
  // one of them turns the radio on, so creating it costs 4 kB of stack and
  // nothing else on a board whose rider never does.
  loraServiceBegin();
#endif

#if FREEINK_DEVICE_LILYGO
  // Before gpio.begin(), which runs the GT911's reset-and-address dance:
  // enterDeepSleep() holds TOUCH_RST low (t5s3TouchSleepForSleep()), a held pad
  // ignores digitalWrite(), and without this release touch would never come back
  // after a sleep. The hold outlives the wake, which is why it is released here
  // and not left to the deep-sleep hold switch further down.
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3 && BoardConfig::ACTIVE.touch.reset >= 0) {
    gpio_hold_dis(static_cast<gpio_num_t>(BoardConfig::ACTIVE.touch.reset));
  }
#endif
  gpio.begin();
  powerManager.begin();
  frontlight.begin();
#if FREEINK_CAP_FRONTLIGHT && defined(ARDUINO) && ESP_ARDUINO_VERSION_MAJOR >= 3
  // LilyGo's own answer, 2026-08-25: the PT4103B23F behind BL_EN wants a PWM
  // frequency "not above approximately 1 kHz". The SDK board profile asks for
  // 5 kHz (BoardConfig.h, LILYGO_T5S3), which is above the vendor's ceiling —
  // freeink-sdk was upstream-only when this was written, so the correction had
  // to live here. It is forked as of 2026-09-03 (docs/freeink-sdk-fork.md), so
  // this belongs upstream now and the workaround should go. T-247.
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3 && frontlight.present()) {
    ledcChangeFrequency(BoardConfig::ACTIVE.frontlight.gpio, 1000, BoardConfig::ACTIVE.frontlight.pwmResolutionBits);
  }
#endif
#if FREEINK_DEVICE_LILYGO
  // After frontlight.begin() on purpose: the hook can toggle the light, so it
  // must not be reachable before the LEDC channel exists.
  //
  // BoardT5S3::begin() -- which would configure IO12 and install the SDK's own
  // hook, the one that reports the button as Down -- is never called in this
  // firmware (see gnssPowerEnable() above). So this is the whole wiring of the
  // button, and setting the direction is not redundant: the expander comes out
  // of power-on reset with every pin an input, but a soft reset leaves it
  // holding whatever the previous session wrote.
  if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3) {
    if (!BoardT5S3::pca9535Present()) BoardT5S3::beginI2C();
    if (BoardT5S3::pca9535Present()) {
      BoardT5S3::setPca9535PinMode(PCA9535_IO12_BUTTON, INPUT);
      InputManager::setButtonHook(boardButtonHook);
      LOG_INF("BTN", "User button: tap = Confirm, hold %lu ms = frontlight rung; BOOT: tap = Back, hold %u ms = sleep",
              USER_BUTTON_HOLD_MS, static_cast<unsigned>(powerHoldDurationMs()));
    } else {
      LOG_ERR("BTN", "PCA9535 not answering: user button stays dead");
    }
  }
#endif
  halTiltSensor.begin();
  halClock.begin();

  // The X3/X4 GPIO probe only distinguishes those two; every other board is a
  // single-device binary whose profile is fixed at compile time. Report the
  // active profile so a non-Xteink build does not log itself as an X4.
  LOG_INF("MAIN", "Hardware detect: %s (%ux%u)",
          (BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX4 ||
           BoardConfig::ACTIVE.board == BoardConfig::Board::XteinkX3)
              ? (gpio.deviceIsX3() ? "X3" : "X4")
              : BoardConfig::ACTIVE.name,
          BoardConfig::ACTIVE.displayWidth, BoardConfig::ACTIVE.displayHeight);

#if FREEINK_DEVICE_LILYGO
  // Release the deep-sleep latch on the radio's reset line first. enterDeepSleep()
  // holds that pad low so a rail left up by the GNSS receiver cannot let the
  // radio out of reset while the SoC sleeps -- and a held pad ignores every
  // later digitalWrite(), so without this line the radio could never be reset
  // again and begin() would fail with CHIP_NOT_FOUND until the battery was
  // pulled. The SD power enable is released the same way in the SDK
  // (SDCardManager.cpp, gpio_hold_dis before the rail is driven).
  gpio_deep_sleep_hold_dis();
  gpio_hold_dis(static_cast<gpio_num_t>(T5S3_LORA_RST));

  // Before Storage.begin() on purpose, and this is the window the SDK fix does
  // not reach: prepareEpdPower() runs at display init, which is later.
  t5s3DeselectLoraRadio();
#endif

  // SD Card Initialization
  // We need 6 open files concurrently when parsing a new chapter
  if (!Storage.begin()) {
    LOG_ERR("MAIN", "SD card initialization failed");
    setupDisplayAndFonts(isSilentReboot);
    activityManager.goToFullScreenMessage("SD card error", EpdFontFamily::BOLD);
    return;
  }

  // Before anything else touches the card: the on-card root was "/trailink"
  // (the old brand) and is now "/explorink" (CardRootMigration.h). Must run
  // before any subsystem's lazy init can create something under the new
  // root, or a partial write there could later look like a half-finished
  // migration.
  migrateCardRootDir();

  HalSystem::checkPanic();

  SETTINGS.loadFromFile();

#ifdef ENABLE_LORA_MESH
  // **Nothing starts the radio here any more.** It used to come up at boot
  // from `loraMeshOn`, which the screen gate of 2026-10-21 replaced: the radio
  // runs while the map or the LoRa list is open and at no other time, so boot
  // -- which lands on Home -- is one of the times it must stay down. The
  // setting still decides whether it may be used at all;
  // loraPresenceHoldRadio() decides when.
#endif
  // Restore the light the rider left on. Deliberately after loadFromFile() and
  // not next to frontlight.begin(): the settings file is not read until here.
  // setBrightness() first in both branches, because that is what seeds the
  // manager's "last brightness" -- off() alone would leave a later toggle
  // restoring the SDK's 50 % default instead of the level actually saved.
  if (frontlight.present()) {
    frontlight.setBrightness(SETTINGS.frontlightBrightness);
    if (!SETTINGS.frontlightOn) frontlight.off();
    // No-op on a single-channel board (FrontlightManager.h) -- calling it
    // unconditionally still requires present() so it never runs on a board with
    // no light at all.
    if (frontlight.hasColorTemperature()) frontlight.setColorTemperature(SETTINGS.frontlightColorTemperature);
  }
  APP_STATE.loadFromFile();
  RECENT_BOOKS.loadFromFile();
  I18N.setLanguage(static_cast<Language>(SETTINGS.language));
  KOREADER_STORE.loadFromFile();
  OPDS_STORE.loadFromFile();
  // Return value read, unlike the stores above, because this one guards a file the
  // rider's queued squares live in: a first boot has no file (normal) and an
  // unreadable card looks the same from here, so it is said out loud either way.
  // MissingTilesStore::flushIfDirty() is what refuses to overwrite in that state.
  if (!MISSING_TILES.loadFromFile()) {
    LOG_INF("MAIN", "missing tile list not read (no file yet, or unreadable) -- not saving over it this run");
  }
  UITheme::getInstance().reload();
  ButtonNavigator::setMappedInputManager(mappedInputManager);

  const auto wakeupReason = gpio.getWakeupReason();
  switch (wakeupReason) {
    case HalGPIO::WakeupReason::PowerButton:
#if FREEINK_DEVICE_LILYGO
      // **A cold boot on the T5 S3 Pro is never a power-button wake, so there
      // is no hold to verify.** The firmware's power button is BOOT (GPIO0),
      // and it wakes the chip from deep sleep (ESP_RST_DEEPSLEEP). A
      // POWERON reset means the charger has just switched the rail on: the
      // PWR button (S4, on the BQ25896's QON pin, no MCU pin at all) or a USB
      // plug ending ship mode, or a cell being attached. The getWakeupReason()
      // rule that calls POWERON without USB-detect a power-button wake was
      // written for boards whose power button is an MCU pin; this board has
      // no USB-detect line, so a USB plug lands here too. Verifying a BOOT
      // hold here sent every ship-mode wake straight back to deep sleep
      // without a repaint, measured on t5s3pro-b 2026-12-08: S4 held 3 s and
      // a USB plug both left "Battery empty" on the panel, and the plug's log
      // ended at "Verifying power button press duration". Nor could the rider
      // hold BOOT through it: GPIO0 low at a power-on reset is the ROM's
      // download mode.
      if (BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3 && esp_reset_reason() == ESP_RST_POWERON) {
        LOG_INF("MAIN", "Cold boot from the charger (PWR/QON, USB or a cell): no hold to verify");
        break;
      }
#endif
      LOG_DBG("MAIN", "Verifying power button press duration");
      if (!gpio.verifyPowerButtonWakeup(powerHoldDurationMs(),
                                        SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP)) {
        powerManager.startDeepSleep(gpio);
      }
      break;
    case HalGPIO::WakeupReason::AfterUSBPower:
      // If USB power caused a cold boot, go back to sleep
      LOG_DBG("MAIN", "Wakeup reason: After USB Power");
      powerManager.startDeepSleep(gpio);
      break;
    case HalGPIO::WakeupReason::AfterFlash:
      // After flashing, just proceed to boot
    case HalGPIO::WakeupReason::Other:
    default:
      break;
  }

  // Recovery firmware mode: hold left side button (BTN_UP) together with the power button at
  // boot to skip directly to the SD-card firmware update screen. Useful on devices where USB
  // flashing has been locked down (e.g. recent X3 firmware).
  bool recoveryFirmwareMode = false;
  if (wakeupReason == HalGPIO::WakeupReason::PowerButton) {
    // Refresh the cached button state a few times — isPressed() needs ~half a second to settle
    // after boot per the HalGPIO contract. Use a millis-based deadline so we always wait the full
    // settle window even if the loop body takes longer than expected on slow boots.
    const unsigned long settleStart = millis();
    while (millis() - settleStart < 500) {
      sampleInput();
      delay(10);
    }
    if (gpio.isPressed(HalGPIO::BTN_UP)) {
      recoveryFirmwareMode = true;
      LOG_INF("MAIN", "Recovery firmware mode (UP + POWER held at boot)");
    }
  }

  // First serial output only here to avoid timing inconsistencies for power button press duration verification
  LOG_DBG("MAIN", "Starting TrailInk version " TRAILINK_VERSION);

  // Resolve the single boot-presentation decision. Skipping the splash also
  // skips the panel-clearing pass and the X3 initial-full-sync arming (see
  // HalDisplay::begin), so the first paint is FAST_REFRESH (~500ms) over the
  // retained frame and input dispatches against a visible UI.
  const BootResume resume = isSilentReboot              ? BootResume::Silent
                            : !APP_STATE.showBootScreen ? BootResume::QuickResume
                                                        : BootResume::Splash;
  bool allowFastInitialReaderRefresh = false;

  // Resume straight back into the map when that is where the sleep came from. Held
  // off by a held Back button (the same escape hatch the reader resume has) and by
  // the load-count guard, so firmware that cannot get through MapActivity::onEnter
  // cannot trap the device in a wake-crash-wake loop.
  const bool resumeIntoMap =
      resume == BootResume::QuickResume && APP_STATE.lastSleepActivity == CrossPointState::SLEEP_ACTIVITY_MAP &&
      APP_STATE.mapActivityLoadCount == 0 && !mappedInputManager.isPressed(MappedInputManager::Button::Back);
  if (resume == BootResume::QuickResume && !resumeIntoMap &&
      APP_STATE.lastSleepActivity == CrossPointState::SLEEP_ACTIVITY_MAP) {
    LOG_INF("MAIN", "wake into map declined (loadCount=%u, back=%d)",
            static_cast<unsigned>(APP_STATE.mapActivityLoadCount),
            static_cast<int>(mappedInputManager.isPressed(MappedInputManager::Button::Back)));
  }

  setupDisplayAndFonts(resume != BootResume::Splash);

  switch (resume) {
    case BootResume::Silent:
      // Splash skipped: the routing block below picks the target activity; the
      // panel keeps showing the pre-reboot popup until that first paint lands.
      break;
    case BootResume::QuickResume:
      // One-shot flag: re-arm the splash for the next non-quick-resume boot. Save
      // before any painting so a hang in the blocking paint path can't strand
      // us in a quick-resume-with-no-frame loop on the next boot.
      APP_STATE.showBootScreen = true;
      APP_STATE.saveToFile();
      if (resumeIntoMap) {
        // No paint here. MapActivity's entry frame is a whole-panel HALF
        // (pendingEntryCleanRefresh_) that rewrites every pixel this would have
        // drawn, so painting first would spend 1,684 ms on a frame with a lifetime
        // of a few seconds -- and the panel is not blank meanwhile: e-ink holds the
        // sleep screen, i.e. the map with its moon, until the live map lands on it.
        // loadSleepFrameBuffer() still runs, for its other job: it removes
        // sleep_frame.bin, and a file left behind would be restored by some later,
        // unrelated quick resume.
        (void)loadSleepFrameBuffer();
      } else if (loadSleepFrameBuffer()) {
        const bool useDifferentialRefresh = gpio.deviceIsX3();
        if (useDifferentialRefresh) {
          // begin() clears the X3 controller RAM, so restore the saved frame as
          // the baseline before replacing the moon with the loading icon.
          renderer.cleanupGrayscaleWithFrameBuffer();
        }

        const auto pageHeight = renderer.getScreenHeight();
        renderer.drawImage(LoadingIcon, 0, pageHeight - LOADINGICON_HEIGHT, LOADINGICON_WIDTH, LOADINGICON_HEIGHT);
        if (useDifferentialRefresh) {
          renderer.displayGrayscaleBase(HalDisplay::FAST_REFRESH);
          allowFastInitialReaderRefresh = true;
        } else {
          renderer.displayBuffer(HalDisplay::HALF_REFRESH);
        }
      } else {
        activityManager.goToBoot();  // frame file missing, fall back to the splash
      }
      break;
    case BootResume::Splash:
      activityManager.goToBoot();
      break;
  }

  // After the display is up, so a refusal can be read, and before any activity
  // is entered, so nothing has started that the refusal would interrupt.
  // Recovery mode is exempt: it exists for a device that cannot otherwise be
  // reflashed, and it runs on whatever power the rider can give it. A silent
  // reboot is exempt too: the device was running a moment ago under the running
  // ladder, which needs a sustained minute below the cut, and leaving the Wi-Fi
  // screen (silentRestart()) must not turn one loaded read into "Battery empty".
  // Review 2026-12-08.
  if (!recoveryFirmwareMode && !isSilentReboot) {
    lowVoltBootGuard();
  }

  if (recoveryFirmwareMode) {
    // Skip normal home/reader routing: jump straight into the SD firmware picker.
    activityManager.replaceActivity(
        std::make_unique<SdFirmwareUpdateActivity>(renderer, mappedInputManager, /*recoveryMode=*/true));
  } else if (HalSystem::isRebootFromPanic()) {
    // If we rebooted from a panic, go to crash report screen to show the panic info
    activityManager.goToCrashReport();
  } else if (resume == BootResume::Silent && snapshotTarget == SILENT_REBOOT_TARGET_READER &&
             !APP_STATE.openEpubPath.empty()) {
    activityManager.goToReader(APP_STATE.openEpubPath);
  } else if (resume == BootResume::Silent) {
    // target == home (or reader with no open book): land on home — don't fall
    // through to the sleep-wake "resume reader" logic, which fires on stale
    // openEpubPath + lastSleepFromReader from a prior session.
    activityManager.goHome();
  } else if (resumeIntoMap) {
    // Counted up before entering, cleared by MapActivity's first loop() tick. A
    // wake that never reaches that tick leaves the count standing, and the next
    // wake declines and lands on Home -- the same contract readerActivityLoadCount
    // has below.
    APP_STATE.mapActivityLoadCount++;
    APP_STATE.saveToFile();
    const auto& routePath = APP_STATE.lastSleepRoutePath;
    LOG_INF("MAIN", "wake into map, route \"%s\"", routePath.c_str());
    activityManager.goToMap(routePath.empty() ? nullptr : routePath.c_str(),
                            /*resumedFromSleep=*/true);
  } else if (APP_STATE.openEpubPath.empty() || !APP_STATE.lastSleepFromReader ||
             mappedInputManager.isPressed(MappedInputManager::Button::Back) || APP_STATE.readerActivityLoadCount > 0) {
    // Boot to home screen if no book is open, last sleep was not from reader, back button is held, or reader activity
    // crashed (indicated by readerActivityLoadCount > 0)
    activityManager.goHome();
  } else {
    // Clear app state to avoid getting into a boot loop if the epub doesn't load
    const auto path = APP_STATE.openEpubPath;
    APP_STATE.openEpubPath = "";
    APP_STATE.readerActivityLoadCount++;
    APP_STATE.saveToFile();
    activityManager.goToReader(path, allowFastInitialReaderRefresh);
  }

  if (resume == BootResume::Silent) {
    // Block until the first paint physically completes. refreshDisplay()
    // waits on the panel BUSY pin so when this returns the user can see the
    // new activity. Without the wait, an edge captured by gpio.update()
    // during boot dispatches against an invisible Home and the default
    // selectorIndex=0 opens the most-recent book.
    activityManager.requestUpdateAndWait();
    // Absorb any button held at this point into currentState as a non-edge:
    // two gpio.update() calls separated by > InputManager's 5ms debounce
    // transition the held bit through lastDebounceTime into currentState
    // without setting pressedEvents, so the first loop()'s own gpio.update()
    // sees state == currentState and emits nothing.
    sampleInput();
    delay(10);
    sampleInput();
  }

  // Ensure we're not still holding the power button before leaving setup
  waitForPowerRelease();
  allowSleepAt = millis() + 2000;
}

namespace {

#if defined(ENABLE_WALLET_TEST_CMDS) && ENABLE_WALLET_TEST_CMDS
// Compiled only where CMD:WALLETBENCH itself is, which is also the only caller.
// It reads wallet asset headers, so a build without the wallet (env:simulator)
// cannot compile it either.
// --- CMD:WALLETBENCH -------------------------------------------------------
//
// Measures what a design-B wallet window actually costs off the card. Design B
// stores one whole-page image per zoom level in panel-native order and blits an
// arbitrary window out of it, which turns one 48,000-byte sequential read into
// 480 strided reads of one panel row each. Whether that is affordable is the
// only thing standing between B and pre-cut overlapping tiles
// (docs/wallet-viewer.md, "Whole-screen paging was rejected").
//
// Three modes, same file, same window:
//
//   windowed    480 reads of rowBytes at `stride`, straight into the framebuffer.
//               Design B's real per-frame cost.
//   sequential  one read of the whole framebuffer from the payload start. The
//               baseline the ratio is against -- what tiles cost today.
//   oversized   the same 480 rows, but pulling 512 bytes per row and keeping the
//               rowBytes that matter. Asked whether the card's block size
//               dominates; answered something else and more useful -- measured at
//               613 ms against 283, because a 512-byte read over a 322-byte stride
//               overshoots the row and every read is followed by a *backward*
//               seek. Seek direction costs, block size did not enter into it
//               (docs/wallet-viewer.md, "Two beliefs the numbers corrected").
//   stream      the window's whole row range read sequentially, no seeks at all:
//               rows * stride bytes through a small chunk buffer, lifting rowBytes
//               out of each row on the way past. 480 x 322 = 154,560 bytes instead
//               of 48,000, but at the sequential rate rather than the strided one.
//               Estimated ~211 ms against the measured 283. A candidate, not the
//               shipped path -- the shipped path is `windowed` until this is
//               measured to beat it.
//
// What it does NOT measure, and must not be read as measuring: any decrypt (P1
// has none), any panel refresh (deliberately outside the timed section -- a FAST
// waveform is 500 ms and would swamp the card entirely), the cost of opening the
// file (opened once, outside the timing, which is what design B would do too),
// more than one file, or more than one card.
//
// Usage: CMD:WALLETBENCH <path-under-/explorink> <stride> <x> <y> <iters>
//   stride  bytes per row of the source image (not the panel's rowBytes)
//   x, y    window origin in native pixels; x must be a multiple of 8, because
//           an 8-aligned window is the whole reason B needs no bit rotation
//   iters   1..kWalletBenchMaxIters

constexpr int kWalletBenchMaxIters = 32;
constexpr size_t kWalletBenchOversizedRead = 512;
constexpr int kWalletBenchModes = 4;

// Both static, not stack. The 512-byte buffer is over the 256-byte guidance for a
// stack buffer in this tree, and the sample array wants to outlive the RenderLock
// scope so the summary can be printed with the lock released. 512 + 4 * 32 * 4 =
// 1,024 bytes of .bss, and no heap at all -- the point of the exercise is the
// card, not the allocator. Modes 3 and 4 share the one buffer; they never run at
// the same time.
uint8_t walletBenchScratch[kWalletBenchOversizedRead];
uint32_t walletBenchSamples[kWalletBenchModes][kWalletBenchMaxIters];

uint32_t walletBenchMedian(uint32_t* samples, const int count) {
  // Insertion sort in place: count is at most 32 and this runs once, after the
  // timed section.
  for (int i = 1; i < count; ++i) {
    const uint32_t key = samples[i];
    int j = i - 1;
    while (j >= 0 && samples[j] > key) {
      samples[j + 1] = samples[j];
      --j;
    }
    samples[j + 1] = key;
  }
  return count % 2 == 1 ? samples[count / 2] : (samples[count / 2 - 1] + samples[count / 2]) / 2;
}

void walletBenchReport(const char* mode, uint32_t* samples, const int count, const size_t payloadBytes,
                       const size_t readBytes) {
  uint32_t total = 0;
  for (int i = 0; i < count; ++i) total += samples[i];
  const uint32_t lo = *std::min_element(samples, samples + count);
  const uint32_t hi = *std::max_element(samples, samples + count);
  const uint32_t med = walletBenchMedian(samples, count);  // sorts in place; do this last
  const double kbps = med > 0 ? (static_cast<double>(payloadBytes) * 1000.0) / static_cast<double>(med) : 0.0;
  logSerial.printf(
      "WALLETBENCH mode=%s total_ms=%.2f min_ms=%.2f med_ms=%.2f max_ms=%.2f payload_kbps=%.1f read_bytes=%u\n", mode,
      total / 1000.0, lo / 1000.0, med / 1000.0, hi / 1000.0, kbps, static_cast<unsigned>(readBytes));
}

void walletBenchRun(const char* relPath, const uint32_t stride, const uint32_t originX, const uint32_t originY,
                    int iters) {
  if (iters < 1) iters = 1;
  if (iters > kWalletBenchMaxIters) iters = kWalletBenchMaxIters;

  if (!renderer.hasFrameBuffer()) {
    logSerial.printf("WALLETBENCH_ERR no framebuffer\n");
    return;
  }
  const uint32_t rowBytes = display.getDisplayWidthBytes();
  const uint32_t rows = display.getDisplayHeight();
  const size_t bufferBytes = display.getBufferSize();
  uint8_t* const fb = renderer.getFrameBuffer();

  if ((originX % 8) != 0) {
    // Not a limitation of the card: a window that does not start on a byte
    // needs every row bit-rotated, which is the cost design B exists to avoid.
    logSerial.printf("WALLETBENCH_ERR x=%lu is not a multiple of 8\n", static_cast<unsigned long>(originX));
    return;
  }
  const uint32_t xByte = originX / 8;
  if (stride < xByte + rowBytes) {
    logSerial.printf("WALLETBENCH_ERR stride=%lu too small for x=%lu + %lu row bytes\n",
                     static_cast<unsigned long>(stride), static_cast<unsigned long>(originX),
                     static_cast<unsigned long>(rowBytes));
    return;
  }

  // The same rule the BLE receiver applies to a sender's path, not a second copy
  // of it: `..` is how a relative path walks out of the card root, and this
  // command opens whatever it is handed. A benchmark is still a file-read
  // primitive on a device somebody else may be holding
  // (parent repo CLAUDE.md, "Security: think about a stolen or physically-accessed
  // device").
  if (!MapTransferReceiver::relPathIsSafe(relPath, strlen(relPath))) {
    logSerial.printf("WALLETBENCH_ERR path must be relative, with no .. component\n");
    return;
  }

  char path[128];
  if (snprintf(path, sizeof(path), "/explorink/%s", relPath) >= static_cast<int>(sizeof(path))) {
    logSerial.printf("WALLETBENCH_ERR path too long\n");
    return;
  }

  HalFile file;
  if (!Storage.openFileForRead("WBENCH", path, file)) {
    logSerial.printf("WALLETBENCH_ERR cannot open %s\n", path);
    return;
  }
  const size_t fileBytes = file.size();

  // Skip a wallet asset header if there is one. Reuses the reader's own parse
  // (src/activities/wallet/WalletAsset.h) rather than assuming an offset: a
  // whole-page image for design B is not a panel-sized asset, so the panel gate
  // would refuse it, but its header is the same one -- 32 bytes, or 48 for an
  // asset this device sealed (WalletAsset.h, kAssetMagicSealed).
  uint32_t base = 0;
  uint8_t head[wallet::kAssetHeaderMaxBytes];
  size_t headLen = 0;
  wallet::AssetHeader header;
  if (wallet::readAssetHeaderBytes(file, head, headLen) && wallet::parseAssetHeader(head, headLen, header)) {
    base = static_cast<uint32_t>(header.payloadOffset());
  }

  const uint64_t lastRowEnd =
      static_cast<uint64_t>(base) + static_cast<uint64_t>(originY + rows - 1) * stride + xByte + rowBytes;
  if (lastRowEnd > fileBytes) {
    logSerial.printf("WALLETBENCH_ERR window runs past EOF: needs %llu bytes, file is %u\n",
                     static_cast<unsigned long long>(lastRowEnd), static_cast<unsigned>(fileBytes));
    file.close();
    return;
  }
  if (base + bufferBytes > fileBytes) {
    logSerial.printf("WALLETBENCH_ERR file too small for the sequential baseline\n");
    file.close();
    return;
  }

  // A legend, so the three lines below need no doc to read: the min/med/max are
  // per frame, one frame being one whole window.
  logSerial.printf("WALLETBENCH fields=total_ms,min|med|max_ms_per_frame,payload_kbps,read_bytes\n");
  logSerial.printf("WALLETBENCH file=%s bytes=%u base=%lu stride=%lu win=%lu,%lu rows=%lu rowbytes=%lu iters=%d\n",
                   path, static_cast<unsigned>(fileBytes), static_cast<unsigned long>(base),
                   static_cast<unsigned long>(stride), static_cast<unsigned long>(originX),
                   static_cast<unsigned long>(originY), static_cast<unsigned long>(rows),
                   static_cast<unsigned long>(rowBytes), iters);

  size_t oversizedRead = 0;
  size_t streamRead = 0;
  bool shortRead = false;

  {
    // The framebuffer is the destination and the render task owns it too. Held
    // across every iteration of every mode: nothing may repaint in the middle of
    // a measurement, and the summary is printed after the lock goes away so CDC
    // writes are outside both the lock and the timing.
    RenderLock lock;

    for (int i = 0; i < iters; ++i) {
      // 1. windowed
      const uint32_t t0 = micros();
      for (uint32_t r = 0; r < rows; ++r) {
        const uint32_t off = base + (originY + r) * stride + xByte;
        if (!file.seekSet(off) || file.read(fb + r * rowBytes, rowBytes) != static_cast<int>(rowBytes)) {
          shortRead = true;
          break;
        }
      }
      walletBenchSamples[0][i] = micros() - t0;

      // 2. sequential baseline, from the payload start
      const uint32_t t1 = micros();
      if (!file.seekSet(base) || file.read(fb, bufferBytes) != static_cast<int>(bufferBytes)) shortRead = true;
      walletBenchSamples[1][i] = micros() - t1;

      // 3. oversized row reads
      size_t pulled = 0;
      const uint32_t t2 = micros();
      for (uint32_t r = 0; r < rows; ++r) {
        const uint32_t off = base + (originY + r) * stride + xByte;
        size_t want = kWalletBenchOversizedRead;
        if (off + want > fileBytes) want = fileBytes - off;
        if (!file.seekSet(off)) {
          shortRead = true;
          break;
        }
        const int got = file.read(walletBenchScratch, want);
        if (got < static_cast<int>(rowBytes)) {
          shortRead = true;
          break;
        }
        pulled += static_cast<size_t>(got);
        memcpy(fb + r * rowBytes, walletBenchScratch, rowBytes);
      }
      walletBenchSamples[2][i] = micros() - t2;
      oversizedRead = pulled;

      // 4. sequential stream over the window's row range, no seeks after the first
      size_t streamed = 0;
      const uint32_t t3 = micros();
      {
        uint32_t pos = base + originY * stride + xByte;
        if (!file.seekSet(pos)) shortRead = true;
        for (uint32_t r = 0; r < rows && !shortRead; ++r) {
          const uint32_t rowWant = base + (originY + r) * stride + xByte;
          // Walk forward to this row's window by reading, never by seeking. That
          // is the whole idea: the card is fast in a straight line.
          while (pos < rowWant) {
            size_t skip = rowWant - pos;
            if (skip > sizeof(walletBenchScratch)) skip = sizeof(walletBenchScratch);
            const int got = file.read(walletBenchScratch, skip);
            if (got <= 0) {
              shortRead = true;
              break;
            }
            pos += static_cast<uint32_t>(got);
            streamed += static_cast<size_t>(got);
          }
          if (shortRead) break;
          if (file.read(fb + r * rowBytes, rowBytes) != static_cast<int>(rowBytes)) {
            shortRead = true;
            break;
          }
          pos += rowBytes;
          streamed += rowBytes;
        }
      }
      walletBenchSamples[3][i] = micros() - t3;
      streamRead = streamed;
    }
  }

  file.close();

  walletBenchReport("windowed", walletBenchSamples[0], iters, bufferBytes, bufferBytes);
  walletBenchReport("sequential", walletBenchSamples[1], iters, bufferBytes, bufferBytes);
  walletBenchReport("oversized", walletBenchSamples[2], iters, bufferBytes, oversizedRead);
  walletBenchReport("stream", walletBenchSamples[3], iters, bufferBytes, streamRead);
  logSerial.printf("WALLETBENCH note=no-decrypt,no-refresh,file-kept-open,one-file,one-card,fixed-mode-order\n");
  if (shortRead) {
    logSerial.printf("WALLETBENCH_ERR a read came up short -- the numbers above are not trustworthy\n");
    return;
  }
  // The framebuffer now holds whatever the last read left in it and the panel
  // still shows the previous frame. Nothing refreshes here on purpose; the next
  // activity repaint fixes it.
  logSerial.printf("WALLETBENCH_OK\n");
}
#endif  // ENABLE_WALLET_TEST_CMDS

}  // namespace

void loop() {
  static unsigned long maxLoopDuration = 0;
  const unsigned long loopStartTime = millis();
  static unsigned long lastMemPrint = 0;

  gpio.setSharedConfirmPowerShortPressEmitsPower(SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::SLEEP);
  sampleInput();
  // One step of any injected button press, in the same frame the real buttons
  // were read (DebugInput.h). Before the CMD: parser below, so a press queued
  // this iteration starts on the next one and never lands mid-frame with the
  // activity having already read its edges.
  DebugInput::pump(gpio.updateSequence(), millis());
  // The second way to the light: a hold on the capacitive home key below the
  // panel, on any board that has one. Handled here rather than in an activity so
  // every screen has it, and before activityManager.loop() so the screen on top
  // cannot consume it first. The SDK suppresses the key's tap once the hold
  // fires (InputManager::serviceTouch), so a hold never also selects.
  // Through MappedInputManager, not gpio: the SDK's hold fires from a latched
  // down-state that survives a missed release edge, so the raw event can arrive
  // from a press already spent as a tap. That is how one double tap on Home
  // locked the panel, opened the map, and lit the frontlight when the map
  // finished rendering (measured 2026-09-05).
  while (mappedInputManager.takeHomeKeyLongPress()) {
    toggleFrontlight("Home key hold");
  }
  // The third gesture on the same key: a double tap locks or unlocks the panel.
  // Resolved in MappedInputManager (HomeKeyRecogniser), which holds the first
  // tap for the double-tap window and decides between Confirm and this -- a tap
  // that had already selected could not be taken back once the second tap
  // arrived. A while, not an if: double taps made inside a blocking sub-loop
  // wait in a count, and each one is a toggle the rider asked for.
  //
  // No board condition here: takeHomeKeyDoubleTap() is false on a board that
  // has no home key or no digitizer, because the recogniser never produces one
  // there.
  bool touchLockToggled = false;
  while (mappedInputManager.takeHomeKeyDoubleTap()) {
    toggleTouchLock();
    touchLockToggled = true;
  }
  // A finger on the glass in the same frame as the toggle must not act through
  // it. Locking is already covered -- every glass query asks
  // TouchPolicy::touchAnywhere() after this point -- but an unlock would let a
  // thumb resting on the panel edge beside the key land as a tap: the 2026-12-14
  // thumb runs logged `touch tap at (0.99, ...)` beside the key on an X4 Pro.
  // The rest of that contact is dropped; the next one is delivered normally.
  // Covers only a contact down or releasing in the toggle's own frame: whether
  // the GT911 reports the key and the glass in one frame is open
  // (docs/input-gestures.md, "One recogniser, 2026-12-14").
  if (touchLockToggled) gpio.suppressTouchContact();
  // The Settings row writes the level straight into SETTINGS, so the light has
  // to be told. Only while it is on: changing the level must not turn it on.
  static uint8_t appliedFrontlightBrightness = SETTINGS.frontlightBrightness;
  if (SETTINGS.frontlightBrightness != appliedFrontlightBrightness) {
    appliedFrontlightBrightness = SETTINGS.frontlightBrightness;
    if (frontlight.present() && frontlight.brightness() > 0) {
      frontlight.setBrightness(appliedFrontlightBrightness);
    }
  }
  // Same reasoning as frontlightBrightness above: the color-temperature picker
  // (SettingsActivity::openFrontlightColorTemperaturePicker()) writes straight
  // into SETTINGS on Confirm, so the light has to be told here too. Applied
  // regardless of on/off state -- unlike brightness, changing the warm/cool mix
  // while the light is off is harmless and should still take effect once it's
  // switched back on.
  static uint8_t appliedFrontlightColorTemperature = SETTINGS.frontlightColorTemperature;
  if (SETTINGS.frontlightColorTemperature != appliedFrontlightColorTemperature) {
    appliedFrontlightColorTemperature = SETTINGS.frontlightColorTemperature;
    if (frontlight.hasColorTemperature()) {
      frontlight.setColorTemperature(appliedFrontlightColorTemperature);
    }
  }
  if (frontlightStateChanged && !frontlightHoldActive) {
    frontlightStateChanged = false;
    SETTINGS.frontlightOn = frontlight.brightness() > 0 ? 1 : 0;
    if (frontlight.brightness() > 0) SETTINGS.frontlightBrightness = frontlight.brightness();
    // One SD write per deliberate hold, never per poll. Same rule the map's
    // ladder state follows (CrossPointSettings.h): a rider toggles the light a
    // handful of times a ride, so this is not an every-interaction write.
    SETTINGS.saveToFile();
  }
  halTiltSensor.update(SETTINGS.tiltPageTurn, SETTINGS.orientation, activityManager.isReaderActivity());

  renderer.setFadingFix(SETTINGS.fadingFix);

  if (Serial && millis() - lastMemPrint >= 10000) {
    LOG_INF("MEM", "Free: %d bytes, Total: %d bytes, Min Free: %d bytes, MaxAlloc: %d bytes", ESP.getFreeHeap(),
            ESP.getHeapSize(), ESP.getMinFreeHeap(), ESP.getMaxAllocHeap());
    lastMemPrint = millis();
  }

#ifdef FREEINK_CAP_LORA
  // Printing only. The radio itself is serviced by its own task, because this
  // line can be 3.9 s away while a map renders and an SX126x holds one packet
  // (T-2023, and the section above LoraLock).
  loraDrain();
#endif

#ifdef FREEINK_CAP_GNSS
  // Drain the receiver's UART every iteration. The parser does no work beyond
  // what the port already buffered, and at 9600 baud a full NMEA cycle is well
  // under 1 kB per second -- but the driver's own RX buffer is 256 bytes, so
  // skipping iterations is how sentences get lost.
  gnss.poll();
#endif

  // Handle incoming serial commands,
  // nb: we use logSerial from logging to avoid deprecation warnings
  //
  // Peek before consuming: this used to read a whole line unconditionally
  // and discard it whenever it wasn't "CMD:...", which silently ate the
  // first line of anything else sharing the UART -- found the hard way by
  // MapSerialConsole (src/activities/map/MapSerialConsole.cpp), whose
  // MapActivity::loop() call runs after this one and never saw a command's
  // first line. "CMD:" is a deliberate namespace prefix for exactly this
  // reason (compare MapSerialConsole's '<' reply prefix); peeking the first
  // byte is what actually respects it instead of just picking the name.
  // Whitespace at the head of the buffer would sit there forever: nothing below
  // consumes a byte unless it is a 'C', and MapSerialConsole (the other reader on
  // this port) only ever gets a look once this branch declines. So one stray
  // newline from a host script blocks every command behind it until reboot.
  // Read off the code, NOT measured -- a suspected case on 2026-08-05 turned out
  // to be a different firmware on the device. Blank bytes mean nothing to either
  // consumer, so they can be dropped; anything else is still left strictly
  // alone.
  while (logSerial.available() > 0) {
    const int head = logSerial.peek();
    if (head != '\n' && head != '\r' && head != ' ' && head != '\t') break;
    logSerial.read();
  }

  // Say what is blocking the command queue, once per boot. Everything above this
  // point consumes only whitespace, so a single non-'C' byte at the head wedges
  // every command for the rest of the session -- and on 2026-08-31 a whole
  // bring-up run had every command silently dropped, with no way to tell this
  // apart from a broken USB link. ModemManager probing a freshly enumerated ACM
  // device with "AT" would produce exactly that, and so would a torn first write.
  //
  // Five seconds of the SAME unconsumed byte, not merely a non-'C' byte: the map
  // screen's own console reads this port too (MapSerialConsole), so a non-'C'
  // head is perfectly normal while that is running and warning on it would cry
  // wolf on every map session.
  //
  // And then DRAIN it, which is the difference between a diagnosis and a fix.
  // Measured twice on 2026-08-31: after a cold power-on the head byte was 0x5B
  // ('['), the first character of this firmware's own log lines, and every CMD:
  // for the next eight minutes was silently ignored. Two whole bring-up runs were
  // lost to it before the log line above existed.
  //
  // Five seconds of the SAME byte is the trigger, not merely a non-'C' byte,
  // because the other reader on this port (MapSerialConsole) legitimately leaves
  // its own input at the head -- and it consumes within milliseconds when it is
  // running, so it never reaches this timeout. Draining one byte per pass rather
  // than the whole buffer keeps that true even if something arrives mid-line.
  {
    static bool reportedStuckHead = false;
    static int lastHead = -1;
    static unsigned long headSince = 0;
    const int pending = logSerial.available();
    const int head = pending > 0 ? logSerial.peek() : -1;
    if (head < 0 || head == 'C') {
      lastHead = -1;
      headSince = 0;
    } else if (head != lastHead) {
      lastHead = head;
      headSince = millis();
    } else if (headSince != 0 && millis() - headSince > 5000) {
      if (!reportedStuckHead) {
        reportedStuckHead = true;
        LOG_ERR("MAIN",
                "serial head byte 0x%02X (%c), %d pending, unconsumed for 5 s -- draining it; every "
                "CMD: was being ignored",
                head, (head >= 32 && head < 127) ? static_cast<char>(head) : '?', pending);
      }
      logSerial.read();
      lastHead = -1;
      headSince = 0;
    }
  }

  if (logSerial.available() > 0 && logSerial.peek() == 'C') {
    String line = logSerial.readStringUntil('\n');
    if (line.startsWith("CMD:")) {
      String cmd = line.substring(4);
      cmd.trim();
      // A host command means a host is waiting on the other end of the wire, so
      // come out of low-power mode first. Serial traffic is not "user activity"
      // (see the gpio/touch/tilt check below), so after IDLE_POWER_SAVING_MS the
      // CPU sits at LOW_POWER_FREQ -- 10 MHz on X4 -- and a 48,000-byte CDC dump
      // starves there: writeAllChunked() spends its whole 3-second budget on the
      // first ~4 KB and reports a truncated screenshot. Measured 2026-08-05 on
      // hardware, on both screenshot commands. Same reason CMD:GOTO_MAP does
      // this before touching NimBLE.
      powerManager.setPowerSaving(false);
      if (cmd == "SCREENSHOT_GRAY") {
        // Grey is not in any buffer to dump: the planes are streamed to the
        // controller band by band and the scratch is freed, and in the
        // framebuffer a grey pixel is *black*. So the planes are produced again
        // here from whatever put grey on the panel -- the last grey frame's own
        // draw callback, or, for a page whose planes were baked by the generator
        // and never drawn (the wallet), a producer that re-reads them off the
        // card. Both are bit-identical to what the panel got, both cost the same
        // 8 KB band, and neither keeps a 96 KB shadow.
        //
        // Wire format:
        //   SCREENSHOT_GRAY_START:<totalBytes>:<planeBytes>:<exact 0|1>\n
        //   <BW frame><LSB plane><MSB plane>      (planes omitted when planeBytes == 0)
        //   SCREENSHOT_GRAY_END\n
        // Each blob is bufferSize bytes in physical row order, same layout as
        // CMD:SCREENSHOT. exact=0 means a region nudge has run since the last
        // full frame, so the panel carries grey the replay cannot reproduce.
        const uint32_t bufferSize = display.getBufferSize();
        // The replay drives the renderer's strip target, which the render task
        // also uses -- hold the lock for the whole dump so the BW frame and the
        // planes come from the same picture.
        RenderLock lock;
        // Nothing else may write to this wire until the last plane byte is out:
        // one log line in the middle of the payload corrupts it (see
        // SerialLogMute). Errors still reach the RTC ring buffer and the next
        // unmuted line.
        SerialLogMute quiet;
        const bool withPlanes = GrayscaleFrame::supported(renderer) && GrayscaleFrame::hasSource();
        const uint32_t total = withPlanes ? bufferSize * 3 : bufferSize;
        logSerial.printf("SCREENSHOT_GRAY_START:%u:%u:%d\n", (unsigned)total, (unsigned)(withPlanes ? bufferSize : 0),
                         GrayscaleFrame::sourceIsExact() ? 1 : 0);

        screenshotPlaneBytes = 0;
        const size_t bwWritten = writeAllChunked(display.getFrameBuffer(), bufferSize, /*totalTimeoutMs=*/3000);
        if (bwWritten != bufferSize) {
          LOG_ERR("SCR", "grey screenshot BW write incomplete: %u of %u bytes", (unsigned)bwWritten,
                  (unsigned)bufferSize);
        }
        if (withPlanes) {
          const GrayPlaneSink sink{nullptr, &screenshotPlaneSink};
          if (!GrayscaleFrame::replayPlanes(renderer, sink)) {
            LOG_ERR("SCR", "grey screenshot plane replay failed");
          } else if (screenshotPlaneBytes != bufferSize * 2) {
            LOG_ERR("SCR", "grey screenshot plane write incomplete: %u of %u bytes", (unsigned)screenshotPlaneBytes,
                    (unsigned)(bufferSize * 2));
          }
        }
        logSerial.printf("SCREENSHOT_GRAY_END\n");
      } else if (cmd == "SCREENSHOT") {
        const uint32_t bufferSize = display.getBufferSize();
        SerialLogMute quiet;  // same reason as CMD:SCREENSHOT_GRAY above
        logSerial.printf("SCREENSHOT_START:%d\n", bufferSize);
        uint8_t* buf = display.getFrameBuffer();
        const size_t written = writeAllChunked(buf, bufferSize, /*totalTimeoutMs=*/3000);
        if (written != bufferSize) {
          LOG_ERR("SCR", "screenshot write incomplete: %u of %u bytes", (unsigned)written, (unsigned)bufferSize);
        }
        logSerial.printf("SCREENSHOT_END\n");
      } else if (cmd == "SHOWIMAGE") {
        // CMD:SCREENSHOT backwards: the host pushes a whole framebuffer and the
        // panel shows it. There is no other way to judge a dither on this
        // device. A hatch or a tone looks like separate dots on a laptop LCD and
        // like flat grey on the panel, so every tone decision made against a PNG
        // preview is unverified until it has been through here
        // (docs/map-legibility.md, "judged on the wrong medium").
        //
        // Wire format, host side:
        //   CMD:SHOWIMAGE\n  ->  SHOWIMAGE_READY:<bufferSize>\n
        //   <bufferSize raw bytes>  ->  SHOWIMAGE_OK:<bytes>\n or SHOWIMAGE_ERR:<bytes>\n
        // The payload is the framebuffer exactly as CMD:SCREENSHOT dumps it:
        // 800x480 landscape, 1bpp MSB-first, physical row order, bit 1 = white.
        // tools/show_on_device.py in the parent repo builds it from a 480x800
        // portrait PNG.
        //
        // No allocation: the bytes go straight into the framebuffer the panel
        // already owns. Whatever was on screen is destroyed, which is the point.
        const uint32_t bufferSize = display.getBufferSize();
        uint8_t* buf = display.getFrameBuffer();
        if (buf == nullptr) {
          logSerial.printf("SHOWIMAGE_ERR:0\n");
        } else {
          // Held for the read *and* the refresh: the render task writes this
          // same buffer, and a repaint landing mid-transfer would leave half the
          // host's image on the panel and half of whatever it drew.
          RenderLock lock;
          SerialLogMute quiet;  // a log line mid-payload is indistinguishable from image data
          logSerial.printf("SHOWIMAGE_READY:%u\n", (unsigned)bufferSize);

          // Read the remainder against whatever has arrived, same shape as
          // writeAllChunked and for the same reason: one readBytes() call cannot
          // be trusted to drain a 48 KB transfer through HWCDC's ring buffer.
          // 10 seconds total -- the host has to push 48,000 bytes, which is
          // slower than the device sending them.
          size_t got = 0;
          const unsigned long deadline = millis() + 10000;
          while (got < bufferSize) {
            const int avail = logSerial.available();
            if (avail <= 0) {
              if (static_cast<long>(millis() - deadline) >= 0) break;
              delay(2);
              continue;
            }
            const size_t want =
                static_cast<size_t>(avail) < (bufferSize - got) ? static_cast<size_t>(avail) : (bufferSize - got);
            got += logSerial.readBytes(buf + got, want);
          }

          if (got != bufferSize) {
            // The framebuffer now holds a partial image. Say so rather than
            // refreshing: a half-written panel read as a rendering result would
            // be a lie, and the next activity repaint cleans it up anyway.
            logSerial.printf("SHOWIMAGE_ERR:%u\n", (unsigned)got);
          } else {
            // FULL_REFRESH, not FAST: the fast LUT leaves ghosting, and ghosting
            // on top of a dither is exactly the thing being judged.
            display.displayBuffer(HalDisplay::RefreshMode::FULL_REFRESH);
            logSerial.printf("SHOWIMAGE_OK:%u\n", (unsigned)got);
          }
        }
#ifdef ENABLE_SETTING_CMD
      } else if (cmd.startsWith("SETTING ")) {
        // Flip one of the map's opt-in toggles from the host: bench tests cannot
        // press buttons, and the two features worth testing unattended -- tile
        // autosync and the freshness check -- are both off by default because
        // they spend the rider's mobile data. Without this, testing them means a
        // human walking the Settings menu before every run.
        //
        // Deliberately a short allow-list rather than a generic settings poke:
        // this is a serial backdoor into persisted state, so it can reach exactly
        // the toggles a test needs and nothing else.
        //
        // Gated on ENABLE_SETTING_CMD, its own bench-only flag, NOT on
        // ENABLE_SERIAL_LOG: that one is set in gh_release and gh_release_rc too
        // (only slim clears it), so until 2026-09-02 this backdoor shipped in
        // both release builds while the comment here claimed it did not. Anyone
        // who picks up a lost device and plugs in USB can reach it: the reply
        // costs the rider mobile data (mapAutoSyncTiles, mapTileFreshnessMode)
        // or paints their exact position on the panel (mapDebugInfo), and the
        // write persists to the card. Do not re-tie it to a logging flag.
        //
        //   CMD:SETTING mapAutoSyncTiles 1   ->  SETTING_OK:mapAutoSyncTiles=1
        //   CMD:SETTING <unknown> 1          ->  SETTING_ERR:unknown
        const int space = cmd.indexOf(' ', 8);
        String key = space < 0 ? cmd.substring(8) : cmd.substring(8, space);
        String value = space < 0 ? String("") : cmd.substring(space + 1);
        key.trim();
        value.trim();
        uint8_t* target = nullptr;
        if (key == "mapAutoSyncTiles")
          target = &SETTINGS.mapAutoSyncTiles;
        else if (key == "mapTileFreshnessMode")
          target = &SETTINGS.mapTileFreshnessMode;
        else if (key == "mapDebugInfo")
          target = &SETTINGS.mapDebugInfo;
        else if (key == "mapPinsOffscreen")
          target = &SETTINGS.mapPinsOffscreen;
#ifdef FREEINK_CAP_GNSS
        // Only on a build that has a receiver: elsewhere the field exists but
        // nothing reads it, and answering SETTING_OK for a toggle that cannot
        // do anything is worse than answering SETTING_ERR:unknown.
        else if (key == "mapGnssPosition")
          target = &SETTINGS.mapGnssPosition;
        else if (key == "mapGnssLog")
          target = &SETTINGS.mapGnssLog;
#endif
        if (target == nullptr) {
          logSerial.printf("SETTING_ERR:unknown\n");
        } else if (value.length() == 0) {
          logSerial.printf("SETTING_OK:%s=%u\n", key.c_str(), static_cast<unsigned>(*target));
        } else {
          *target = static_cast<uint8_t>(value.toInt());
          SETTINGS.saveToFile();
          logSerial.printf("SETTING_OK:%s=%u\n", key.c_str(), static_cast<unsigned>(*target));
        }
      } else if (cmd == "BLEMTU" || cmd.startsWith("BLEMTU ")) {
        // Bench only, under the same flag as SETTING: the ATT MTU the next
        // BlePositionServer::begin() offers, so one build is measured at two
        // MTUs (T-2116). Not persisted; a reboot returns the build's own value.
        // It changes nothing a rider could notice but the transfer rate, and
        // still stays out of release builds with the flag that gates it.
        //   CMD:BLEMTU 256  ->  BLEMTU_OK:256    CMD:BLEMTU 0  ->  build default
        //   CMD:BLEMTU      ->  BLEMTU_OK:<current>   anything else -> BLEMTU_ERR
        String value = cmd.length() > 6 ? cmd.substring(7) : String("");
        value.trim();
        bool valid = true;
        long v = 0;
        if (value.length() > 0) {
          // Digits only: toInt() reads garbage as 0, which would silently put
          // the build default back.
          for (unsigned i = 0; i < value.length(); ++i) {
            if (value[i] < '0' || value[i] > '9') valid = false;
          }
          v = valid && value.length() <= 3 ? value.toInt() : -1;
          valid = v == 0 || (v >= 23 && v <= 517);
        }
        if (!valid) {
          logSerial.printf("BLEMTU_ERR:want 0 or 23-517\n");
        } else {
          if (value.length() > 0) freeink::BlePositionServer::setBenchPreferredMtu(static_cast<uint16_t>(v));
          logSerial.printf("BLEMTU_OK:%u\n", static_cast<unsigned>(freeink::BlePositionServer::benchPreferredMtu()));
        }
#endif  // ENABLE_SETTING_CMD
#ifdef ENABLE_PATTERNLOCK_CMD
      } else if (cmd.startsWith("PATTERNLOCK ")) {
        // The bench harness for the pattern gate (PatternLockActivity). The screen
        // owns no secret by design, so there is nothing on the device to unlock
        // against until a caller (the wallet, a device lock) brings its own
        // verifier -- and until then the only way to put the screen on a panel is
        // to hand it an expected pattern from the host.
        //
        //   CMD:PATTERNLOCK 56789        -> PATTERNLOCK_OK, screen pushed
        //   CMD:PATTERNLOCK 5678 auto    -> same, with auto-submit on
        //   CMD:PATTERNLOCK 0145         -> PATTERNLOCK_ERR:malformed (a diagonal)
        //
        // It reads nothing and writes nothing, which is why the refusal below is
        // about the pattern's shape and not about ownership. Devel envs only all
        // the same: a harness has no business in a release image (platformio.ini,
        // "What a stranger gets").
        String rest = cmd.substring(12);
        rest.trim();
        const int space = rest.indexOf(' ');
        String expected = space < 0 ? rest : rest.substring(0, space);
        String mode = space < 0 ? String("") : rest.substring(space + 1);
        expected.trim();
        mode.trim();
        if (!patternlock::isWellFormed(expected.c_str(), patternlock::startCellOf(expected.c_str()))) {
          // Refusing here rather than on the panel: a pattern the screen cannot
          // produce would be a gate nobody can pass, and that reads on hardware as
          // a broken screen rather than as a typo in the command.
          logSerial.printf("PATTERNLOCK_ERR:malformed\n");
        } else {
          const std::string want = expected.c_str();
          PatternLockActivity::Config config;
          config.autoSubmit = mode == "auto";
          // The gate must start where the stored pattern starts, or nothing a
          // rider enters can match it (patternlock::startCellOf).
          config.startCell = patternlock::startCellOf(want.c_str());
          // The harness has no rate limiter, so it only reports the walk the way
          // a real caller would have to count it.
          config.onEntryEnded = [] { logSerial.printf("PATTERNLOCK_ENTRY_ENDED\n"); };
          activityManager.pushActivity(std::make_unique<PatternLockActivity>(
              renderer, mappedInputManager, config, [want](const char* path, bool speculative) {
                // A literal compare, which is exactly what a bench harness should
                // be: no key derivation, no failure counter, nothing persisted. A
                // real caller's verifier is where those live.
                const bool ok = want == path;
                logSerial.printf("PATTERNLOCK_TRY:%s:%s\n", speculative ? "auto" : "confirm", ok ? "ok" : "wrong");
                return ok ? PatternLockActivity::Verdict::Ok : PatternLockActivity::Verdict::Wrong;
              }));
          logSerial.printf("PATTERNLOCK_OK:%u points, start %u, auto %d\n", (unsigned)want.size(),
                           (unsigned)config.startCell, config.autoSubmit ? 1 : 0);
        }
#endif  // ENABLE_PATTERNLOCK_CMD
#ifdef ENABLE_BUTTON_CMD
      } else if (cmd == "BUTTON" || cmd.startsWith("BUTTON ")) {
        // Press a hardware button from the host. Every screen that is not the
        // map or the sync screen is reachable only by a thumb, so without this
        // a laptop can put two activities on the panel and read the panel back
        // but cannot walk from one screen to the next -- see DebugInput.h for
        // why that keeps costing us reviews of screens nobody can reach.
        //
        //   CMD:BUTTON down          ->  BUTTON_OK:down:0
        //   CMD:BUTTON back 1500     ->  BUTTON_OK:back:1500     (long press)
        //   CMD:BUTTON middle        ->  BUTTON_ERR:unknown:back,confirm,...
        //
        // Devel builds only, and deliberately: a shipped injector is a thumb
        // for whoever finds a lost device. Same gate shape as CMD:SETTING
        // above, its own flag rather than a logging one.
        String rest = cmd.length() > 6 ? cmd.substring(7) : String("");
        rest.trim();
        const int space = rest.indexOf(' ');
        String name = space < 0 ? rest : rest.substring(0, space);
        String holdArg = space < 0 ? String("") : rest.substring(space + 1);
        name.trim();
        holdArg.trim();
        const uint8_t button = DebugInput::buttonFromName(name.c_str());
        // A hold long enough to matter is a second or two. The cap is there so
        // a typo (`1500000`) cannot park the queue for half an hour with the
        // host waiting on presses that never run.
        constexpr long kMaxHoldMs = 10000;
        const long holdMs = holdArg.length() == 0 ? 0 : holdArg.toInt();
        if (button == DebugInput::kNoButton) {
          logSerial.printf("BUTTON_ERR:unknown:back,confirm,left,right,up,down,power\n");
        } else if (holdMs < 0 || holdMs > kMaxHoldMs) {
          logSerial.printf("BUTTON_ERR:hold:0-%ld\n", kMaxHoldMs);
        } else if (!DebugInput::queue(button, static_cast<uint32_t>(holdMs))) {
          logSerial.printf("BUTTON_ERR:busy\n");
        } else {
          logSerial.printf("BUTTON_OK:%s:%ld\n", DebugInput::kButtonNames[button], holdMs);
        }
#endif  // ENABLE_BUTTON_CMD
#ifdef ENABLE_EPDLUT_CMD
      } else if (cmd == "EPDLUT" || cmd.startsWith("EPDLUT ")) {
        // Pick the waveform table the non-clean refresh path uses, so the two
        // can be compared on the glass without a reflash.
        //
        //   CMD:EPDLUT        ->  EPDLUT_OK:0        (report)
        //   CMD:EPDLUT 1      ->  EPDLUT_OK:1        (the library's 8-pass table)
        //   CMD:EPDLUT 2      ->  EPDLUT_ERR:range:0,1
        //
        // Slot 0 is kFastLut, 11 passes with two opposite pre-drive passes.
        // Slot 1 is LovyanGFX's lut_fastest, 8 passes with one. It carried a
        // 7-pass table with no pre-drive until 2026-09-09, when the panel
        // showed residue tracks pre-drive count and the default went back to
        // slot 0.
        //
        // Why it exists: T-269 measured a pass at 34 ms and the marker-move
        // table at 11 passes, and Panel_EPD's fast branch thresholds every
        // pixel to pure black or white, so the table can be written for 1 bit
        // and made shorter. What that costs is dose -- whether four drive
        // passes still land a solid black without residue -- and dose does not
        // show up in CMD:SCREENSHOT, which reads the framebuffer rather than
        // the glass. It needs an eye on the device, so it needs a switch.
        //
        // Devel builds only. It is a bench instrument and it degrades the image
        // by design; same gate shape as CMD:BUTTON above.
        //
        // Note: switching re-arms every pixel (Panel_EPD stores the LUT offset
        // per pixel), so the frame straight after a switch flashes and is not a
        // valid timing sample. Move the marker twice before believing a number.
        String rest = cmd.length() > 6 ? cmd.substring(7) : String("");
        rest.trim();
        if (rest.isEmpty()) {
          logSerial.printf("EPDLUT_OK:%d\n", freeink::getLgfxFastLut());
        } else if (freeink::setLgfxFastLut(rest.toInt())) {
          logSerial.printf("EPDLUT_OK:%d\n", freeink::getLgfxFastLut());
        } else {
          logSerial.println("EPDLUT_ERR:range:0,1");
        }
      } else if (cmd == "EPDWIN" || cmd.startsWith("EPDWIN ")) {
        // Window-refresh mode, the scan-pass floor, and the timing of the last
        // two refreshes, so a partial refresh is measured on the board against
        // the whole-panel path it replaces, on one binary.
        //
        //   CMD:EPDWIN           ->  EPDWIN_OK:<mode> minpass=<ms> full:<...> win:<...>
        //   CMD:EPDWIN 0         ->  window = whole panel (the pre-2026-12-14 path)
        //   CMD:EPDWIN 1         ->  band prep, whole-panel blit in the scan
        //   CMD:EPDWIN 2         ->  band prep, scoped blit and row skipping (default)
        //   CMD:EPDWIN 2 34      ->  same, and no scan pass shorter than 34 ms
        //
        // The floor exists because a pass's length is the dose a waveform step
        // delivers (t5s3-partial-refresh.md, section 9), so a short scoped pass
        // has to be judged on the glass against a long one.
        //
        // Each record: prep and scan in ms as the driver saw them, the rect,
        // and from the patched panel task its passes, rows blitted summed over
        // those passes, and its own scan ms. Devel builds only, same gate as
        // EPDLUT: a bench instrument, and mode 0 makes the map slower on purpose.
        String rest = cmd.length() > 6 ? cmd.substring(7) : String("");
        rest.trim();
        bool ok = true;
        if (!rest.isEmpty()) {
          const int sp = rest.indexOf(' ');
          String modeArg = sp < 0 ? rest : rest.substring(0, sp);
          String passArg = sp < 0 ? String("") : rest.substring(sp + 1);
          passArg.trim();
          auto digits = [](const String& s) {
            if (s.isEmpty()) return false;
            for (unsigned i = 0; i < s.length(); ++i) {
              if (s[i] < '0' || s[i] > '9') return false;
            }
            return true;
          };
          ok = digits(modeArg) && (passArg.isEmpty() || digits(passArg)) &&
               freeink::setLgfxWindowMode(modeArg.toInt()) &&
               (passArg.isEmpty() || freeink::setLgfxMinPassUs(static_cast<uint32_t>(passArg.toInt()) * 1000u));
        }
        if (!ok) {
          logSerial.println("EPDWIN_ERR:usage:<0-2> [minpass_ms 0-100]");
        } else {
          freeink::LgfxRefreshTiming f, w;
          freeink::getLgfxRefreshTiming(f, w);
          logSerial.printf(
              "EPDWIN_OK:%d minpass=%lu full:prep=%lu scan=%lu rect=%u,%u,%ux%u passes=%lu blit=%lu task=%lu "
              "win:prep=%lu scan=%lu rect=%u,%u,%ux%u passes=%lu blit=%lu task=%lu\n",
              freeink::getLgfxWindowMode(), (unsigned long)(freeink::getLgfxMinPassUs() / 1000),
              (unsigned long)(f.prepUs / 1000), (unsigned long)(f.scanUs / 1000), f.x, f.y, f.w, f.h,
              (unsigned long)f.passes, (unsigned long)f.blitRows, (unsigned long)(f.taskScanUs / 1000),
              (unsigned long)(w.prepUs / 1000), (unsigned long)(w.scanUs / 1000), w.x, w.y, w.w, w.h,
              (unsigned long)w.passes, (unsigned long)w.blitRows, (unsigned long)(w.taskScanUs / 1000));
        }
#ifdef ENABLE_EPDSKIP_CMD
      } else if (cmd == "EPDSKIP" || cmd.startsWith("EPDSKIP ")) {
        // The skipped-row pulse and the last-pass floor, switchable on one
        // binary. The first skip pulse was blamed for grey text on board B and
        // differs from the shipped one three ways; put back with these knobs
        // and a clean frame first it drew black, so the short pass was the
        // cause (t5s3-partial-refresh.md, 9c). Kept for the next glass check.
        //
        //   CMD:EPDSKIP                 ->  EPDSKIP_OK:ckv=4 le=0 zero=2 lastfloor=0
        //   CMD:EPDSKIP <ckv_us 1-9> <le 0|1> <zero 1-2> <lastfloor 0|1>
        //
        // Defaults are what ships. Not persisted: a reboot restores them.
        String rest = cmd.length() > 7 ? cmd.substring(8) : String("");
        rest.trim();
        bool ok = true;
        if (!rest.isEmpty()) {
          int v[4] = {-1, -1, -1, -1};
          int n = sscanf(rest.c_str(), "%d %d %d %d", &v[0], &v[1], &v[2], &v[3]);
          ok = n == 4 && v[0] >= 1 && v[0] <= 9 && (v[1] == 0 || v[1] == 1) && (v[2] == 1 || v[2] == 2) &&
               (v[3] == 0 || v[3] == 1);
          if (ok) {
            lgfx::epd_skip_ckv_us = static_cast<uint32_t>(v[0]);
            lgfx::epd_skip_le_raise = v[1] == 1;
            lgfx::epd_skip_zero_rows = static_cast<uint32_t>(v[2]);
            lgfx::epd_floor_last_pass = v[3] == 1;
          }
        }
        if (!ok) {
          logSerial.println("EPDSKIP_ERR:usage:<ckv_us 1-9> <le 0|1> <zero 1-2> <lastfloor 0|1>");
        } else {
          // winmode is echoed because ckv/le/zero act only in EPDWIN mode 2,
          // where the scan is scoped; in 0 and 1 only lastfloor does anything.
          logSerial.printf("EPDSKIP_OK:ckv=%lu le=%d zero=%lu lastfloor=%d winmode=%d\n",
                           (unsigned long)lgfx::epd_skip_ckv_us, lgfx::epd_skip_le_raise ? 1 : 0,
                           (unsigned long)lgfx::epd_skip_zero_rows, lgfx::epd_floor_last_pass ? 1 : 0,
                           freeink::getLgfxWindowMode());
        }
#endif  // ENABLE_EPDSKIP_CMD
      } else if (cmd == "EPDIDLE" || cmd.startsWith("EPDIDLE ")) {
        // Set how many idle passes trail the clean frame's drive rows, 0-19.
        //
        //   CMD:EPDIDLE 8   ->  EPDIDLE_OK:8
        //   CMD:EPDIDLE     ->  EPDIDLE_ERR:need a number 0-19
        //
        // An idle pass drives no pixel -- it is settle time -- but costs a full
        // 34 ms here (measured), so LovyanGFX's 19 is ~646 ms of the 1,249 ms
        // clean frame. Whether the glass needs all of it is a question only an
        // eye answers, and a rebuild per trial costs five minutes, so this
        // makes it a serial command.
        //
        // Two results worth knowing before turning it: 4 fails outright (Home
        // carries the map through a clean) and 6 fails on Home into tilesync.
        // The number that has passed every path so far is the stock 19.
        String rest = cmd.length() > 7 ? cmd.substring(8) : String("");
        rest.trim();
        if (explorink_set_text_idle == nullptr) {
          logSerial.println("EPDIDLE_ERR:no instrument in this build");
        } else if (rest.isEmpty()) {
          logSerial.println("EPDIDLE_ERR:need a number 0-19");
        } else {
          const int applied = explorink_set_text_idle(rest.toInt());
          logSerial.printf(applied < 0 ? "EPDIDLE_ERR:range\n" : "EPDIDLE_OK:%d\n", applied);
        }
#endif  // ENABLE_EPDLUT_CMD
#ifdef ENABLE_TOUCHLOG_CMD
      } else if (cmd == "TOUCHLOG" || cmd.startsWith("TOUCHLOG ")) {
        // Raw GT911 status register, timestamped, with the loop deliberately
        // blocked for the whole capture. The five open questions in
        // firmware/explorink docs/input-gestures.md are all questions about when
        // a byte changes, and nothing else in this firmware can see that --
        // src/DebugTouchLog.h has the reasoning and the two modes.
        //
        //   CMD:TOUCHLOG                      ->  3000 ms at 5 ms, clearing
        //   CMD:TOUCHLOG 6000 5000 noclear    ->  6 s at 5 ms, never clearing
        //   CMD:TOUCHLOG 8000 5000 delay2000  ->  hold the frame 2 s, ack once, watch
        long durationMs = 3000;
        long intervalUs = 5000;
        bool clearAfterRead = true;
        long clearDelayMs = 0;
        String rest = cmd.length() > 8 ? cmd.substring(9) : String("");
        rest.trim();
        if (rest.length() > 0) {
          const int firstGap = rest.indexOf(' ');
          durationMs = (firstGap < 0 ? rest : rest.substring(0, firstGap)).toInt();
          if (firstGap >= 0) {
            String tail = rest.substring(firstGap + 1);
            tail.trim();
            const int secondGap = tail.indexOf(' ');
            const String intervalToken = secondGap < 0 ? tail : tail.substring(0, secondGap);
            // A mode token may sit in either slot, so the interval is optional.
            // `delay<N>` is the third mode: hold the frame N ms, acknowledge it
            // once, then watch (src/DebugTouchLog.h, open question 5).
            auto applyMode = [&](const String& mode) {
              if (mode.startsWith("delay")) {
                clearDelayMs = mode.substring(5).toInt();
                clearAfterRead = false;
              } else {
                clearAfterRead = mode != "noclear";
              }
            };
            if (intervalToken == "clear" || intervalToken == "noclear" || intervalToken.startsWith("delay")) {
              applyMode(intervalToken);
            } else {
              intervalUs = intervalToken.toInt();
              if (secondGap >= 0) {
                String mode = tail.substring(secondGap + 1);
                mode.trim();
                applyMode(mode);
              }
            }
          }
        }
        if (durationMs <= 0 || intervalUs <= 0) {
          logSerial.printf("TOUCHLOG_ERR:args:<ms> <us> clear|noclear\n");
        } else {
          DebugTouchLog::capture(logSerial, static_cast<uint32_t>(durationMs), static_cast<uint32_t>(intervalUs),
                                 clearAfterRead, static_cast<uint32_t>(clearDelayMs < 0 ? 0 : clearDelayMs));
        }
      } else if (cmd.startsWith("LOOPGAP_ARM ")) {
        // Devel only, like the rest of this block: a reset on demand is not a
        // command for a shipped build.
        const long ms = cmd.substring(12).toInt();
        DebugTouchLog::armHangAbort(ms > 0 ? static_cast<uint32_t>(ms) : 0);
        logSerial.printf("LOOPGAP_ARM_OK:%ld\n", ms > 0 ? ms : 0L);
      } else if (cmd == "LOOPGAP") {
        // How long the input sampler goes unread. Read it, do the thing being
        // measured, read it again -- the report resets on read, so the second
        // answer covers only the interval between them.
        DebugTouchLog::reportGaps(logSerial);
#endif  // ENABLE_TOUCHLOG_CMD
      } else if (cmd == "GOTO_MAP" || cmd.startsWith("GOTO_MAP ")) {
        // Power saving is already off for every CMD: above -- load-bearing here
        // in particular: NimBLEDevice::init() (MapActivity::onEnter() ->
        // BlePositionServer::begin()) hangs solid if entered while still in
        // power-saving mode after idle -- confirmed on real hardware, see
        // docs/power-management.md.
        // Same call HomeActivity::onMapOpen() makes on manual selection --
        // arms replaceActivity(), resolved by activityManager.loop() later
        // in this same iteration.
        // An optional route path after the command, so a host can put the map on
        // screen *with a route loaded* -- docs/route-layer.md's open "no console
        // command" item. Without it the only way to a loaded route is the
        // picker's buttons, which means the whole route frame path cannot be
        // exercised or regression-tested from the laptop at all.
        //
        // MapActivity's constructor copies the path into its own fixed buffer
        // (MapActivity.cpp, `routePath_`), and runs synchronously inside
        // goToMap(), so handing it this local String's storage is safe.
        String routePath = cmd.substring(8);
        routePath.trim();
        if (routePath.isEmpty()) {
          LOG_DBG("MAIN", "CMD:GOTO_MAP received, calling goToMap()");
          activityManager.goToMap();
        } else {
          LOG_DBG("MAIN", "CMD:GOTO_MAP received with route %s", routePath.c_str());
          activityManager.goToMap(routePath.c_str());
        }
        LOG_DBG("MAIN", "goToMap() returned");
        logSerial.printf("GOTO_MAP_OK\n");
#if defined(ENABLE_WALLET_TEST_CMDS) && ENABLE_WALLET_TEST_CMDS
        // Both of these are bench instruments and neither is read-only in the sense
        // the security rule means. WALLETBENCH opens any file under the card root and
        // reports its read timings; GOTO_WALLET puts the wallet on the panel, and
        // CMD:SCREENSHOT is ungated -- so on a release build a cable would read an
        // unlocked rider's documents off the glass. Devel-only is the default a new
        // command gets until widening it is a deliberate decision (parent repo
        // CLAUDE.md, "Security: think about a stolen or physically-accessed device";
        // docs/security-model.md).
      } else if (cmd.startsWith("WALLETBENCH ")) {
        // Card-read benchmark for the wallet's pan design. powerManager
        // .setPowerSaving(false) already ran for every CMD above -- at 10 MHz
        // every one of these numbers would be a lie.
        char relPath[96] = {0};
        unsigned long strideArg = 0;
        unsigned long xArg = 0;
        unsigned long yArg = 0;
        int itersArg = 0;
        if (sscanf(cmd.c_str(), "WALLETBENCH %95s %lu %lu %lu %d", relPath, &strideArg, &xArg, &yArg, &itersArg) != 5) {
          logSerial.printf("WALLETBENCH_ERR usage: CMD:WALLETBENCH <path-under-/explorink> <stride> <x> <y> <iters>\n");
        } else {
          walletBenchRun(relPath, static_cast<uint32_t>(strideArg), static_cast<uint32_t>(xArg),
                         static_cast<uint32_t>(yArg), itersArg);
        }
      } else if (cmd == "GOTO_WALLET" || cmd.startsWith("GOTO_WALLET ")) {
        // The wallet was three button presses deep: Down, Down, Select, and then a
        // walk back into it after every asset push. That made every verification
        // round cost a person standing at the device, which is how a screen ends up
        // checked once and never again -- the same reason GOTO_TILESYNC below
        // exists.
        //
        // With an item and a code index a host script can land directly on one code
        // and screenshot it, which is what the P2 code screen needs and cannot get
        // any other way (docs/wallet-viewer.md, "CMD:GOTO_WALLET").
        //
        // Power saving is already off for every CMD: above. The wallet opens no
        // radio at all, so the NimBLE hang GOTO_MAP guards against cannot apply
        // here -- it inherits the same call for consistency, not necessity.
        int itemArg = -1;
        int codeArg = -1;
        String args = cmd.substring(11);
        args.trim();
        if (!wallet::parseGotoWalletArgs(args.c_str(), itemArg, codeArg)) {
          // Refused, not coerced: a mistyped index must not silently show document 0.
          logSerial.printf("GOTO_WALLET_ERR usage: CMD:GOTO_WALLET [<item> [<code>]]\n");
        } else {
          LOG_DBG("MAIN", "CMD:GOTO_WALLET received, item %d code %d", itemArg, codeArg);
          activityManager.goToWallet(itemArg, codeArg);
          LOG_DBG("MAIN", "goToWallet() returned");
          // OK means the request was well formed and the screen is armed. Whether the
          // index exists is only knowable once WalletActivity has read the manifest,
          // which happens after this returns -- it logs GOTO_WALLET: no item N and
          // says so on the panel. Same shape as GOTO_MAP, which does not check that
          // its route path exists either.
          logSerial.printf("GOTO_WALLET_OK item=%d code=%d\n", itemArg, codeArg);
        }
      } else if (cmd == "SYNCSELFTEST") {
        // The sync channel's mbedtls binding against the published Noise_IK
        // vector, responder side, on this chip (T-2098). The host suite checks
        // the same vector through OpenSSL and cannot reach mbedtls; this is the
        // other half, plus the two numbers the host cannot give: the handshake
        // time and the heap low-water during it (docs/sync-channel.md, "What the
        // host cannot reach"). Read-only, but it is a bench instrument, so it
        // stays with the other wallet test commands, out of every release env.
        uint32_t micros = 0;
        uint32_t heapBefore = 0;
        uint32_t heapMin = 0;
        const bool ok = syncdevice::selfTest(micros, heapBefore, heapMin);
        logSerial.printf("SYNCSELFTEST_%s handshake_us=%lu heap_free=%lu heap_min=%lu\n", ok ? "OK" : "FAIL",
                         static_cast<unsigned long>(micros), static_cast<unsigned long>(heapBefore),
                         static_cast<unsigned long>(heapMin));
      } else if (cmd.startsWith("WALLETPROVISION ")) {
        // ## TEST PATH. Not how a device gets provisioned in the end.
        //
        // The wallet key and the pattern are supposed to arrive from the phone over BLE
        // (P4/P6). That app does not exist, so the laptop writes provision.json and
        // this command pushes it in -- which means the key crosses a USB cable in the
        // clear and is visible in any serial log of this session. It is a test seam
        // and the log says so every time it runs.
        //
        // Replaced by BLE provisioning; when that lands, this goes.
        char keyHex[80] = {0};
        char patternText[16] = {0};
        char saltHex[48] = {0};
        unsigned long itersArg = 0;
        char forceArg[16] = {0};
        const int fields = sscanf(cmd.c_str(), "WALLETPROVISION %79s %15s %47s %lu %15s", keyHex, patternText, saltHex,
                                  &itersArg, forceArg);
        if (fields < 4) {
          logSerial.printf(
              "WALLETPROVISION_ERR usage: CMD:WALLETPROVISION <keyhex64> <pattern> <salthex32> <iters> [force]\n");
        } else {
          const bool force = fields >= 5 && strcmp(forceArg, "force") == 0;
          LOG_ERR("MAIN", "*** TEST PATH: CMD:WALLETPROVISION carries the wallet key in the clear over USB. ***");
          LOG_ERR("MAIN",
                  "*** Replaced by BLE provisioning (P4/P6). Never use it on a device holding real papers. ***");
          uint8_t key[wallet::kWalletKeyLen];
          uint8_t salt[wallet::kPbkdf2SaltLen];
          char pattern[wallet::kPatternBufBytes];
          size_t patternLen = 0;
          const bool keyOk = wallet::hexToBytes(keyHex, key, sizeof(key));
          const bool saltOk = wallet::hexToBytes(saltHex, salt, sizeof(salt));
          const bool patternOk = wallet::normalisePattern(patternText, pattern, sizeof(pattern), patternLen);
          // Geometry is checked separately from the alphabet so the two refusals
          // read differently: "not hex of the right length" is a typo, "not a path
          // this grid can walk" is a diagonal or a jump, and a host script fixing
          // one is not fixing the other.
          const bool walkableOk =
              patternOk && patternlock::isWellFormed(pattern, patternlock::startCellOf(pattern),
                                                     wallet::kPatternMinPoints, wallet::kPatternMaxPoints);
          if (!keyOk) {
            logSerial.printf("WALLETPROVISION_ERR key must be %u hex characters\n",
                             static_cast<unsigned>(wallet::kWalletKeyLen * 2));
          } else if (!saltOk) {
            logSerial.printf("WALLETPROVISION_ERR salt must be %u hex characters\n",
                             static_cast<unsigned>(wallet::kPbkdf2SaltLen * 2));
          } else if (!patternOk) {
            logSerial.printf("WALLETPROVISION_ERR pattern must be %u-%u cells of 0-9a-f\n",
                             static_cast<unsigned>(wallet::kPatternMinPoints),
                             static_cast<unsigned>(wallet::kPatternMaxPoints));
          } else if (!walkableOk) {
            logSerial.printf("WALLETPROVISION_ERR pattern is not a walk on the 4x4 grid (no diagonals, no jumps)\n");
          } else if (itersArg == 0 || itersArg > wallet::kMaxProvisionIterations) {
            logSerial.printf("WALLETPROVISION_ERR iterations must be 1..%lu\n",
                             static_cast<unsigned long>(wallet::kMaxProvisionIterations));
          } else {
            // Timed around the provisioning itself rather than with a second PBKDF2 run:
            // the derivation inside it is the same work an unlock pays, and running it
            // twice would double a wait that already blocks the main loop.
            const uint32_t startedUs = micros();
            const bool ok = wallet::KeyStore::provision(key, pattern, patternLen, salt, sizeof(salt),
                                                        static_cast<uint32_t>(itersArg), force);
            const uint32_t micros1 = micros() - startedUs;
            wallet::secureWipe(key, sizeof(key));
            wallet::secureWipe(pattern, sizeof(pattern));
            if (ok) {
              // Provisioning invalidates any session key: it may be a different wallet.
              wallet::Session::instance().clear("provisioned");
              // provision_us is PBKDF2 plus the wrap plus the NVS writes -- an upper bound
              // on what an unlock costs, not the clean PBKDF2 figure. For that, use
              // CMD:WALLETPBKDF2.
              logSerial.printf("WALLETPROVISION_OK iters=%lu provision_us=%lu\n", itersArg,
                               static_cast<unsigned long>(micros1));
            } else {
              logSerial.printf("WALLETPROVISION_ERR refused (already provisioned? pass 'force')\n");
            }
          }
        }
      } else if (cmd.startsWith("WALLETPBKDF2 ")) {
        // The measurement the format doc is waiting for. Its 50,000 iterations came
        // off a laptop rate and is explicitly unverified; this times the real thing on
        // the chip, at full clock (power saving is already off for every CMD: above --
        // at 10 MHz the number would be a lie, docs/power-management.md).
        //
        // Capped: this runs to completion inside the main loop and the task watchdog
        // panics after 5 s (sdkconfig.defaults, CONFIG_ESP_TASK_WDT_TIMEOUT_S=5). The
        // answer being looked for is the largest count under 1 s, so the cap is never in
        // the way -- and if a run does trip the watchdog, the reboot IS the answer that
        // the count is too large.
        unsigned long itersArg = 0;
        if (sscanf(cmd.c_str(), "WALLETPBKDF2 %lu", &itersArg) != 1 || itersArg == 0 ||
            itersArg > wallet::kMaxProvisionIterations) {
          logSerial.printf("WALLETPBKDF2_ERR usage: CMD:WALLETPBKDF2 <iterations up to %lu>\n",
                           static_cast<unsigned long>(wallet::kMaxProvisionIterations));
        } else {
          const uint32_t elapsed = wallet::timePbkdf2Micros(static_cast<uint32_t>(itersArg));
          const unsigned long perSecond =
              elapsed > 0 ? static_cast<unsigned long>((itersArg * 1000000ULL) / elapsed) : 0;
          logSerial.printf("WALLETPBKDF2_OK iters=%lu us=%lu ms=%lu iters_per_s=%lu\n", itersArg,
                           static_cast<unsigned long>(elapsed), static_cast<unsigned long>(elapsed / 1000), perSecond);
        }
      } else if (cmd.startsWith("WALLETUNLOCK ")) {
        // ## TEST PATH. The same two warnings as WALLETPROVISION apply.
        //
        // Pattern entry is a walk on a grid driven by four physical buttons, so
        // without this nobody can verify the whole crypto path -- manifest decrypt,
        // asset decrypt, the wrong-key refusal, the code screen on an encrypted tree
        // -- unless a person is standing at the device. That is precisely the list the
        // host tests cannot reach (docs/wallet-crypto.md).
        //
        // It drives the REAL path: KeyStore::tryUnlock(), the same call the gate's
        // verifier makes, with the same unwrap, the same rate limiter and the same
        // session. A command that installed K directly would verify nothing about the
        // thing it is meant to verify.
        //
        // The argument is the gate's own encoding, start cell first:
        // `CMD:WALLETUNLOCK 56789abcd`. `CMD:WALLETSTATUS` prints the start cell this
        // device expects, which is the one character no walk can choose.
        char patternText[16] = {0};
        if (sscanf(cmd.c_str(), "WALLETUNLOCK %15s", patternText) != 1) {
          logSerial.printf("WALLETUNLOCK_ERR usage attempts=%u\n", static_cast<unsigned>(wallet::KeyStore::failures()));
        } else {
          LOG_ERR("MAIN", "*** TEST PATH: CMD:WALLETUNLOCK opened the wallet from the host, not from a person. ***");
          LOG_ERR("MAIN",
                  "*** The pattern crossed a USB cable in the clear. Replaced by nothing -- it is a test seam. ***");
          uint32_t unwrapMicros = 0;
          uint32_t waitMs = 0;
          uint8_t failures = 0;
          const wallet::UnlockResult result = wallet::KeyStore::tryUnlock(patternText, unwrapMicros, failures, waitMs);
          // The typed pattern does not get to stay in the command buffer.
          wallet::secureWipe(patternText, sizeof(patternText));
          if (result == wallet::UnlockResult::Ok) {
            logSerial.printf("WALLETUNLOCK_OK unwrap_us=%lu\n", static_cast<unsigned long>(unwrapMicros));
          } else {
            // attempts is the count AFTER this one, and wait_ms is the delay now being
            // enforced -- so a host can watch the limiter double without guessing.
            logSerial.printf("WALLETUNLOCK_ERR %s attempts=%u of %u wait_ms=%lu\n", wallet::unlockResultName(result),
                             static_cast<unsigned>(failures), static_cast<unsigned>(wallet::kMaxUnlockFailures),
                             static_cast<unsigned long>(waitMs));
            if (result == wallet::UnlockResult::NotProvisioned) {
              logSerial.printf("WALLETUNLOCK_ERR no wrap in NVS: run CMD:WALLETPROVISION first\n");
            }
          }
        }
      } else if (cmd == "WALLETSTATUS") {
        // One line, so a host-driven check reads state instead of inferring it from a
        // screenshot. Every field is cheap: two Storage::exists calls and NVS reads.
        const wallet::Session& session = wallet::Session::instance();
        // "enc" is a v3 wallet (index.enc or its backup); "old" a pre-v3 card no
        // reader opens any more (T-2124).
        const char* manifestKind = wallet::treeIsEncrypted() ? "enc" : (wallet::cardHoldsOldWallet() ? "old" : "none");
        // The item count needs the root and a key. -1 means "not knowable right
        // now" rather than "zero", which are different answers.
        int items = -1;
        if (wallet::treeIsEncrypted() && session.hasKey()) {
          uint16_t stored = 0;
          uint32_t total = 0;
          wallet::DeclaredPanel declared;
          wallet::Error error = wallet::Error::None;
          auto rows = makeUniqueNoThrow<wallet::ItemEntry[]>(4);
          if (rows && wallet::Store::listItems(0, rows.get(), 4, renderer, stored, total, declared, error)) {
            items = static_cast<int>(total);
          }
        }
        // Readable with no key: the phone needs it to compute pending work while
        // the wallet is locked. -1 means the card does not say (cleartext tree, or
        // a v1 envelope written before the field existed).
        long cardVersion = -1;
        uint32_t cv = 0;
        if (wallet::readCardWalletVersion(cv)) cardVersion = static_cast<long>(cv);
        logSerial.printf(
            "WALLETSTATUS provisioned=%d unlocked=%d attempts=%u of %u wait_ms=%lu manifest=%s items=%d "
            "walletVersion=%ld idle_left_ms=%lu iters=%lu pattern_start=%d\n",
            wallet::KeyStore::isProvisioned() ? 1 : 0, session.hasKey() ? 1 : 0,
            static_cast<unsigned>(wallet::KeyStore::failures()), static_cast<unsigned>(wallet::kMaxUnlockFailures),
            static_cast<unsigned long>(session.retryWaitMs()), manifestKind, items, cardVersion,
            static_cast<unsigned long>(session.idleLeftMs()),
            static_cast<unsigned long>(wallet::KeyStore::iterations()),
            // -1 for "this device has no stored start cell". It is the one
            // character of a pattern no walk can choose, so a host driving
            // CMD:WALLETUNLOCK has to be told it rather than guess
            // (WalletKeyStore.h, pstart).
            wallet::KeyStore::patternStart() == wallet::kPatternNoStart
                ? -1
                : static_cast<int>(wallet::KeyStore::patternStart()));
      } else if (cmd == "WALLETGREY" || cmd.startsWith("WALLETGREY ")) {
        // The A/B switch of P2b, from a host, because the question it serves is
        // "does grey read better than dither on this panel" and the answer is a
        // person looking at the glass -- twice, at the same page, minutes apart.
        // Pressing buttons for that means somebody stands at the device for every
        // round; this command plus CMD:SCREENSHOT does not
        // (docs/wallet-grey.md, "Driving the comparison from a host").
        //
        // CMD:WALLETGREY [on|off|toggle|status] [half|fast]
        //
        // The second argument is the BW base frame's refresh mode. HALF is what
        // every working grey path in this firmware uses; FAST is exposed only
        // because whether it is good enough is an open question that needs the
        // panel, not an argument.
        String args = cmd.length() > 10 ? cmd.substring(11) : String();
        args.trim();
        bool ok = true;
        while (!args.isEmpty() && ok) {
          int space = args.indexOf(' ');
          String token = space < 0 ? args : args.substring(0, space);
          args = space < 0 ? String() : args.substring(space + 1);
          args.trim();
          if (token == "on") {
            wallet::grey::setEnabled(true);
          } else if (token == "off") {
            wallet::grey::setEnabled(false);
          } else if (token == "toggle") {
            wallet::grey::toggle();
          } else if (token == "status") {
            // Explicit no-op: the reply below is the status.
          } else if (token == "half") {
            wallet::grey::setBaseMode(HalDisplay::HALF_REFRESH);
          } else if (token == "fast") {
            wallet::grey::setBaseMode(HalDisplay::FAST_REFRESH);
          } else {
            ok = false;
          }
        }
        if (!ok) {
          logSerial.printf("WALLETGREY_ERR usage: CMD:WALLETGREY [on|off|toggle|status] [half|fast]\n");
        } else {
          // Every number the last frame of each kind measured, in microseconds,
          // so the comparison is captured rather than retold.
          //
          // Read these four in this order; each answers a different question and
          // the field that used to answer all of them (`grey_rendered`) answered
          // none (docs/wallet-grey.md, "What a host can see of a grey frame"):
          //
          //   grey_frames=N      grey frames finished since boot. Monotonic, never
          //                      cleared. **This is "did grey render?".** The
          //                      mode=grey line below is frame N's numbers; all
          //                      zeros while N is 0.
          //   grey_on_panel=1    the picture on the glass right now is that frame.
          //                      Cleared by the next BW frame. Cannot survive a
          //                      reboot -- e-ink keeps the picture, the flag does
          //                      not.
          //   last_outcome=X     how the last attempt ended, `none` before any.
          //                      A capability answer (no_grey_support, no_scratch)
          //                      means the 1bpp page was drawn instead.
          //   repaint_pending=1  a flip is queued and the frame it asks for has NOT
          //                      been drawn yet -- so everything above describes the
          //                      frame BEFORE it. `CMD:WALLETGREY on` always
          //                      replies with this set: the repaint happens in the
          //                      next loop() and takes ~2.6 s. Poll until it is 0.
          //
          // capture=1 means CMD:SCREENSHOT_GRAY has a source for this frame and
          // will send both planes.
          const wallet::GreyLedger& status = wallet::grey::status();
          const wallet::GreyTimings& t = status.lastGrey();
          logSerial.printf(
              "WALLETGREY_OK enabled=%d base=%s grey_frames=%lu grey_attempts=%lu grey_on_panel=%d last_outcome=%s "
              "repaint_pending=%d capture=%d\n",
              wallet::grey::enabled() ? 1 : 0, wallet::grey::baseModeName(),
              static_cast<unsigned long>(status.frames()), static_cast<unsigned long>(status.attempts()),
              status.onPanel() ? 1 : 0, status.lastOutcomeName(), status.repaintPending() ? 1 : 0,
              GrayscaleFrame::hasSource() ? 1 : 0);
          logSerial.printf(
              "WALLETGREY mode=grey card_base_us=%lu base_us=%lu card_planes_us=%lu planes_us=%lu nudge_us=%lu "
              "cleanup_us=%lu total_us=%lu card_bytes=%lu\n",
              static_cast<unsigned long>(t.baseCardUs), static_cast<unsigned long>(t.baseDisplayUs),
              static_cast<unsigned long>(t.planeCardUs), static_cast<unsigned long>(t.planeWriteUs),
              static_cast<unsigned long>(t.nudgeUs), static_cast<unsigned long>(t.cleanupUs),
              static_cast<unsigned long>(t.totalUs), static_cast<unsigned long>(t.cardBytes));
          logSerial.printf(
              "WALLETGREY mode=1bpp card_us=%lu refresh_us=%lu total_us=%lu card_bytes=%lu\n",
              static_cast<unsigned long>(wallet::grey::lastOneBppCardUs()),
              static_cast<unsigned long>(wallet::grey::lastOneBppRefreshUs()),
              static_cast<unsigned long>(wallet::grey::lastOneBppCardUs() + wallet::grey::lastOneBppRefreshUs()),
              static_cast<unsigned long>(wallet::grey::lastOneBppCardBytes()));
        }
      } else if (cmd == "WALLETLOCK") {
        // The explicit lock, and the only way to drop the key without sleeping or
        // waiting out the idle timeout. Also how a host script proves the unlock path
        // twice in one session -- which is why the reply distinguishes "locked it" from
        // "it was already locked": a script needs to know whether its lock did
        // anything.
        const bool wasUnlocked = wallet::Session::instance().hasKey();
        wallet::Session::instance().clear("CMD:WALLETLOCK");
        logSerial.printf("WALLETLOCK_OK was_unlocked=%d\n", wasUnlocked ? 1 : 0);
#endif  // ENABLE_WALLET_TEST_CMDS
      } else if (cmd == "GOTO_TILESYNC") {
        // The sync screen was the one screen a host could not reach. Its grid --
        // outlined squares for missing tiles, dots for the freshness check queue
        // -- is a layout decision that has to be judged on the panel, and the
        // only way onto it was pressing buttons. So every look at it cost a
        // person standing at the device, which is how a layout ends up
        // unreviewed (docs/tile-freshness.md, "The check queue is dots").
        //
        // Same power-saving reason as GOTO_MAP above: this screen also calls
        // BlePositionServer::begin(), and NimBLEDevice::init() hangs solid if
        // entered while still in power-saving mode.
        LOG_DBG("MAIN", "CMD:GOTO_TILESYNC received, calling goToTileSync()");
        activityManager.goToTileSync();
        LOG_DBG("MAIN", "goToTileSync() returned");
        logSerial.printf("GOTO_TILESYNC_OK\n");
#if defined(ENABLE_WALLET_TEST_CMDS) && ENABLE_WALLET_TEST_CMDS
      } else if (cmd == "GOTO_WEBSERVER" || cmd.startsWith("GOTO_WEBSERVER ")) {
        // Wi-Fi Fast Sync's throughput has never been measured, and it is the
        // number that decides whether USB is worth building at all
        // (docs/wallet-usb-sync.md). The web server screen was unreachable from a
        // host: entering the activity is not enough, because it opens on the
        // AP/station picker (CrossPointWebServerActivity.cpp, onEnter).
        //
        // Both modes. The brief prefers the device's own hotspot so nobody has
        // to configure a hotel network (brief 35-37), but a laptop measuring
        // throughput cannot join that hotspot without dropping its own network,
        // so station mode -- which auto-connects from stored credentials -- is
        // the one a host can actually measure over.
        String arg = cmd.length() > 14 ? cmd.substring(15) : String();
        arg.trim();
        if (arg.isEmpty()) arg = "ap";
        if (arg == "ap") {
          LOG_DBG("MAIN", "CMD:GOTO_WEBSERVER received, hotspot mode");
          activityManager.goToWebServerHotspot();
          logSerial.printf("GOTO_WEBSERVER_OK mode=ap\n");
        } else if (arg == "sta") {
          // Station mode auto-connects from stored credentials, so this is
          // host-drivable too -- and it is the mode a laptop can measure without
          // leaving its own network to join the device's hotspot.
          LOG_DBG("MAIN", "CMD:GOTO_WEBSERVER received, station mode");
          activityManager.goToWebServerStation();
          logSerial.printf("GOTO_WEBSERVER_OK mode=sta\n");
        } else {
          logSerial.printf("GOTO_WEBSERVER_ERR usage: CMD:GOTO_WEBSERVER [ap|sta]\n");
        }
#endif  // ENABLE_WALLET_TEST_CMDS
#ifdef ENABLE_FRONTLIGHT_CMD
      } else if (cmd == "LIGHT" || cmd.startsWith("LIGHT ")) {
        // Bring-up instrument, not a rider feature: the frontlight has no UI on
        // any screen yet, so this is the only way to find out whether the light
        // is even wired the way the schematic says. Devel-only on purpose
        // (-DENABLE_FRONTLIGHT_CMD lives in env:t5s3pro, not in gh_release):
        // it actuates the device, and CLAUDE.md's security rule defaults a new
        // command to devel until widening it is a deliberate decision.
        //
        //   CMD:LIGHT        ->  LIGHT_OK:<percent>        (query)
        //   CMD:LIGHT 40     ->  LIGHT_OK:40               (0-100, 0 = off)
        if (!frontlight.present()) {
          logSerial.printf("LIGHT_ERR:no frontlight on this board\n");
        } else {
          String value = cmd.substring(5);
          value.trim();
          if (value.length() > 0) {
            long pct = value.toInt();
            if (pct < 0) pct = 0;
            if (pct > 100) pct = 100;
            frontlight.setBrightness(static_cast<uint8_t>(pct));
            // Persist what the console set, so the instrument and the button
            // cannot disagree about what "the light" is after a reboot.
            SETTINGS.frontlightOn = pct > 0 ? 1 : 0;
            if (pct > 0) SETTINGS.frontlightBrightness = static_cast<uint8_t>(pct);
            SETTINGS.saveToFile();
          }
          logSerial.printf("LIGHT_OK:%u\n", static_cast<unsigned>(frontlight.brightness()));
        }
#endif
#ifdef ENABLE_LORA_CMD
      } else if (cmd == "LORA" || cmd.startsWith("LORA ")) {
        // The whole LoRa bring-up console. Devel-only -- see the comment on the
        // LoraRadio instance above for the three reasons.
        //
        //   CMD:LORA              ->  LORA_STATE:...
        //   CMD:LORA ON           ->  LORA_OK:on chip=<version string off silicon>
        //   CMD:LORA OFF          ->  LORA_OK:off
        //   CMD:LORA RX ON|OFF    ->  LORA_OK:rx=1|0   (packets print as LORA_RX:)
        //   CMD:LORA TX <text>    ->  LORA_OK:tx=<bytes> ms=<airtime>
        //   CMD:LORA PING         ->  LORA_OK:ping=<seq>, then LORA_PONG: on reply
        //   CMD:LORA PONG ON|OFF  ->  LORA_OK:pong=1|0  (answer every PING heard)
        //   CMD:LORA POWER <dbm>  ->  LORA_OK:power=<dbm>   (-9..22)
        //   CMD:LORA FREQ <mhz>   ->  LORA_OK:freq=<mhz>
        //   CMD:LORA SF <5-12>    ->  LORA_OK:sf=<n>
        //   CMD:LORA BW <khz>     ->  LORA_OK:bw=<khz>
        //   CMD:LORA TCXO <volts> ->  LORA_OK:tcxo=<v> xosc=ok|FAILED errors=<hex>
        //   CMD:LORA OSC          ->  LORA_OSC:...  (does the oscillator start?)
        //   CMD:LORA CW <1-30>    ->  carrier for N seconds, for a meter reading
        //   CMD:LORA ISR ON|OFF   ->  LORA_OK:isr=1|0 tick=<ms>  (OFF proves the
        //                             100 ms tick alone still delivers packets)
        //
        // The two-board link test is CMD:LORA PONG ON on one device and
        // CMD:LORA PING on the other. One exchange reports both directions:
        // rtt and the local rssi/snr are this end's, and the numbers after
        // "there=" are how the far end heard us.
        // The whole handler runs under the chip mutex, so every `lora.` call
        // below is serialised against the service task -- one lock at the top
        // rather than one per branch, because a branch added later would
        // otherwise be one `lora.` call with no lock and nothing would say so.
        // CMD:LORA CW holds it for its whole carrier, which is correct: there
        // is no reception to service while the PA is keyed.
        // The log line at boot says "radio console disabled" when the mutex,
        // the queue or the task could not be created; this flag is what makes
        // that true. Without it the console would run with no lock and no
        // servicing -- one packet received, ever, and nothing to say why. It
        // is a branch at the head of the chain below rather than an early
        // return, because this whole handler sits inside loop() and a return
        // here would skip the GNSS poll and the activity loop for the
        // iteration.
        const bool serviceUp =
            gLoraMutex != nullptr && gLoraWake != nullptr && gLoraRxQueue != nullptr && gLoraServiceTask != nullptr;

        LoraLock loraLock;

        String argument = cmd.substring(4);
        argument.trim();
        String upper = argument;
        upper.toUpperCase();

        if (!serviceUp) {
          logSerial.printf("LORA_ERR:service not running -- radio console disabled at boot\n");
        } else if (argument.length() == 0) {
          logSerial.printf(
              "LORA_STATE:ready=%d listening=%d pong=%d rail=%d isr=%d want=%d tx_air=%d rearm=%lu "
              "tx_timeout=%lu stack=%u freq=%.3f bw=%.1f sf=%u cr=%u power=%d rx=%lu tx=%lu"
#ifdef ENABLE_LORA_MESH
              // The beacon's own state, because "it never transmits" has
              // several causes that look identical from outside: the mesh is
              // off, no screen is holding the radio up, the cadence is 0, the
              // floor has not expired, or there is nothing new to say. Added
              // 2026-10-20 after the first of those cost an hour of guessing.
              // `sent_ago` is -1 when nothing has ever been sent.
              // `why` is what the last advert was for and `still` how long
              // the fix has sat inside the settle radius -- the two numbers a
              // send-rule test reads, because four rules put the same row on
              // the air and the cadence alone cannot tell them apart.
              // `still` is -1 with no fix.
              // `pool_free` is how many of the 16 packets are available and
              // `pool_out` how many are sitting in the send queue. Added
              // 2026-10-30, after an afternoon spent deciding whether
              // "advert not sent" meant an empty pool or something else, with
              // no way to look. A node that cannot transmit is the group
              // feature failing silently, so the number that decides it has to
              // be readable.
              //
              // **`rx` and `tx` above are blind to the mesh and always read 0
              // while it runs.** Both are incremented in loraServiceStep()'s
              // console half, which returns early as soon as gMeshRunning is
              // set. They say nothing about mesh traffic, and were read as
              // saying plenty on 2026-10-30. `sent_ago` is the beacon's own
              // flag and is the honest one.
              " mesh=%d hold=0x%x beacon=%lus sent_ago=%lds fix=%d why=%s still=%lds pool_free=%d pool_out=%d"
#endif
              "\n",
              lora.ready() ? 1 : 0, lora.listening() ? 1 : 0, gLoraPongMode ? 1 : 0, (t5s3RailUsers != 0) ? 1 : 0,
              gLoraIsrWanted ? 1 : 0, gLoraListenWanted ? 1 : 0, gLoraTxInFlight ? 1 : 0,
              static_cast<unsigned long>(gLoraRearmCount), static_cast<unsigned long>(gLoraTxTimeouts),
              // The hardware pass has to record this: 4 kB was an estimate
              // against RadioLib plus one snprintf, never a measurement.
              static_cast<unsigned>(uxTaskGetStackHighWaterMark(gLoraServiceTask)), gLoraConfig.freqMhz,
              gLoraConfig.bandwidthKhz, static_cast<unsigned>(gLoraConfig.spreadingFactor),
              static_cast<unsigned>(gLoraConfig.codingRate), static_cast<int>(gLoraConfig.txPowerDbm),
              static_cast<unsigned long>(gLoraRxCount), static_cast<unsigned long>(gLoraTxCount)
#ifdef ENABLE_LORA_MESH
                                                            ,
              // The *setting*, not the live cache: the cache is only loaded at
              // meshStart(), so off the two radio screens it reads 0 and says
              // "the beacon is off" about a device whose row says 70 s. Same
              // shape of trap as the one that cost an hour on 2026-10-20.
              gMeshRunning ? 1 : 0, static_cast<unsigned>(gMeshHolders),
              static_cast<unsigned long>(SETTINGS.loraBeaconSec),
              gMeshBeaconEverSent ? static_cast<long>((millis() - gMeshLastSentMs) / 1000) : -1,
              (gnss.fix().valid && gnss.fix().quality != 0) ? 1 : 0, loraTxReasonText(gMeshLastTxReason),
              gMeshSettleValid ? static_cast<long>((millis() - gMeshSettleSinceMs) / 1000) : -1,
              gMeshPackets.getFreeCount(), gMeshPackets.getOutboundTotal()
#endif
          );
        } else if (upper == "ON") {
          if (gLowVoltShed) {
            // Said as itself: loraStart() refuses without touching the chip, so
            // the generic "begin failed" below would send a bench hunting for a
            // hardware fault that is not there (seen 2026-12-08, T-2142 pass).
            logSerial.printf("LORA_ERR:shed by the low-voltage ladder until external power\n");
          } else if (loraStart()) {
            // The version string says a radio is there; it cannot say which
            // model (RadioLib expects "SX1261" from an SX1262 too). The
            // oscillator verdict is the useful half: begin() succeeds even when
            // the TCXO never started, because RadioLib falls back to the
            // crystal without telling anyone.
            uint16_t oscErrors = 0;
            logSerial.printf("LORA_OK:on chip=%s tcxo=%.1fV xosc=%s errors=0x%04X\n", lora.chipVersion(),
                             static_cast<double>(gLoraConfig.tcxoVoltage),
                             loraOscText(lora.oscillatorStarts(&oscErrors)), static_cast<unsigned>(oscErrors));
          } else {
            logSerial.printf("LORA_ERR:begin failed err=%d (rail, reset, tcxo or not an SX1262)\n", lora.lastError());
          }
        } else if (upper == "OFF") {
          loraStop();
          logSerial.printf("LORA_OK:off\n");
        } else if (upper == "RX ON" || upper == "RX") {
          if (!loraStart()) {
            logSerial.printf("LORA_ERR:radio not up err=%d\n", lora.lastError());
          } else if (lora.startListening()) {
            loraWantListening(true);
            logSerial.printf("LORA_OK:rx=1\n");
          } else {
            logSerial.printf("LORA_ERR:rx err=%d\n", lora.lastError());
          }
        } else if (upper == "RX OFF") {
          loraWantListening(false);
          lora.stopListening();
          logSerial.printf("LORA_OK:rx=0\n");
        } else if (upper == "PONG ON" || upper == "PONG") {
          if (!loraStart()) {
            logSerial.printf("LORA_ERR:radio not up err=%d\n", lora.lastError());
          } else if (lora.startListening()) {
            gLoraPongMode = true;
            loraWantListening(true);
            logSerial.printf("LORA_OK:pong=1\n");
          } else {
            logSerial.printf("LORA_ERR:rx err=%d\n", lora.lastError());
          }
        } else if (upper == "PONG OFF") {
          gLoraPongMode = false;
          logSerial.printf("LORA_OK:pong=0\n");
        } else if (upper == "PING" || upper.startsWith("PING ")) {
          if (!loraStart()) {
            logSerial.printf("LORA_ERR:radio not up err=%d\n", lora.lastError());
          } else {
            // Listening before sending, not after: the far end can reply in a
            // few hundred milliseconds and a radio still in standby would miss
            // its own answer.
            // Checked: a ping sent by a radio that is not listening cannot be
            // answered, and the guaranteed LORA_PING_TIMEOUT ten seconds later
            // is indistinguishable on the bench from a real link failure.
            // The intent is recorded either way, so the service task's
            // watchdog keeps retrying the re-arm.
            const bool listening = lora.startListening();
            loraWantListening(true);
            if (!listening) {
              logSerial.printf("LORA_ERR:rx err=%d -- ping would not hear a reply\n", lora.lastError());
            } else {
              char payload[48];
              snprintf(payload, sizeof(payload), "PING %lu", static_cast<unsigned long>(++gLoraPingSeq));
              const unsigned long before = millis();
              // The blocking send, deliberately: this runs on the loop task,
              // which is on core 1, and no watchdog watches that core's idle
              // task. The service task may not use it -- see loraServiceStep().
              if (lora.transmit(payload)) {
                gLoraTxCount++;
                gLoraPingSentMs = before;
                // The reply clock starts here, after the packet is off the
                // antenna, and its length is this exchange's own airtime.
                gLoraPingDoneMs = millis();
                const uint32_t outMs = lora.timeOnAirMs(strlen(payload));
                const uint32_t replyMs = lora.timeOnAirMs(sizeof("PONG 4294967295 -128.0 -99.9") - 1);
                const unsigned long wait = static_cast<unsigned long>(outMs + replyMs) * 4UL;
                gLoraPongWaitMs = wait > kLoraPongWaitFloorMs ? wait : kLoraPongWaitFloorMs;
                gLoraPingWaiting = true;
                logSerial.printf("LORA_OK:ping=%lu air=%lums\n", static_cast<unsigned long>(gLoraPingSeq),
                                 millis() - before);
              } else {
                logSerial.printf("LORA_ERR:tx err=%d\n", lora.lastError());
              }
            }
          }
        } else if (upper.startsWith("TX ")) {
          // Case is preserved here, unlike every branch above: this is the
          // payload, and a link test that silently upper-cases what it sends
          // would be lying about the bytes on the air.
          String payload = argument.substring(3);
          payload.trim();
          if (payload.length() == 0) {
            logSerial.printf("LORA_ERR:tx wants text\n");
          } else if (!loraStart()) {
            logSerial.printf("LORA_ERR:radio not up err=%d\n", lora.lastError());
          } else {
            const unsigned long before = millis();
            if (lora.transmit(payload.c_str())) {
              gLoraTxCount++;
              logSerial.printf("LORA_OK:tx=%u ms=%lu\n", static_cast<unsigned>(payload.length()), millis() - before);
            } else {
              logSerial.printf("LORA_ERR:tx err=%d\n", lora.lastError());
            }
          }
        } else if (upper.startsWith("TCXO ")) {
          // The experiment the review asked for. LilyGo's own examples run this
          // module at 1.6 V (RadioLib's default, applied by their begin()) and
          // then raise it to 2.4 or 3.0; we inherited 1.8 from the MeshCore
          // port. Nobody has asked the chip which of those actually start its
          // oscillator, and begin() cannot answer it -- it falls back silently.
          const float volts = argument.substring(5).toFloat();
          if (volts < 0.0f || volts > 3.3f) {
            logSerial.printf("LORA_ERR:tcxo wants 0..3.3 V (0 = crystal, no TCXO supply)\n");
          } else {
            gLoraConfig.tcxoVoltage = volts;
            if (loraReconfigure()) {
              // **Say which question was answered.** The first version printed
              // xosc=FAILED whenever the radio happened to be off, because
              // loraReconfigure() is a no-op then -- a check that reports a
              // failure it never tested, which is worse than no check. Measured
              // 2026-09-16: five voltages "failed" in a row with errors=0x0000
              // before anyone noticed the radio had never been started.
              if (!lora.ready()) {
                logSerial.printf("LORA_OK:tcxo=%.1f xosc=untested (radio off -- applies at the next ON)\n",
                                 static_cast<double>(volts));
              } else {
                uint16_t oscErrors = 0;
                const char* osc = loraOscText(lora.oscillatorStarts(&oscErrors));
                logSerial.printf("LORA_OK:tcxo=%.1f xosc=%s errors=0x%04X\n", static_cast<double>(volts), osc,
                                 static_cast<unsigned>(oscErrors));
              }
            } else {
              logSerial.printf("LORA_ERR:reconfigure failed err=%d\n", lora.lastError());
            }
          }
        } else if (upper == "OSC") {
          uint16_t oscErrors = 0;
          if (!lora.ready()) {
            logSerial.printf("LORA_ERR:radio not up\n");
          } else {
            const char* osc = loraOscText(lora.oscillatorStarts(&oscErrors));
            logSerial.printf("LORA_OSC:tcxo=%.1fV xosc=%s errors=0x%04X\n",
                             static_cast<double>(gLoraConfig.tcxoVoltage), osc, static_cast<unsigned>(oscErrors));
          }
        } else if (upper.startsWith("SF ")) {
          const long sf = argument.substring(3).toInt();
          if (sf < 5 || sf > 12) {
            logSerial.printf("LORA_ERR:sf wants 5..12\n");
          } else {
            gLoraConfig.spreadingFactor = static_cast<uint8_t>(sf);
            if (loraReconfigure()) {
              logSerial.printf("LORA_OK:sf=%u\n", static_cast<unsigned>(gLoraConfig.spreadingFactor));
            } else {
              logSerial.printf("LORA_ERR:reconfigure failed err=%d\n", lora.lastError());
            }
          }
        } else if (upper.startsWith("BW ")) {
          // The narrow rungs are the point, not a curiosity: at 7.8 kHz a link
          // that still works bounds the two boards' combined frequency error to
          // about 2 kHz, which no unhealthy oscillator passes.
          const float bw = argument.substring(3).toFloat();
          if (bw < 7.0f || bw > 500.0f) {
            logSerial.printf("LORA_ERR:bw wants 7.8..500 kHz\n");
          } else {
            gLoraConfig.bandwidthKhz = bw;
            if (loraReconfigure()) {
              logSerial.printf("LORA_OK:bw=%.1f\n", static_cast<double>(gLoraConfig.bandwidthKhz));
            } else {
              logSerial.printf("LORA_ERR:reconfigure failed err=%d\n", lora.lastError());
            }
          }
        } else if (upper.startsWith("CW ")) {
          // An unmodulated carrier for a USB-meter reading: the PA current tells
          // an SX1261 from an SX1262 where RSSI at desk distance cannot
          // (about 85 mA apart at full power). Bounded here rather than left as
          // a switch -- this occupies the channel for as long as it runs, and
          // 30 s at 22 dBm is already well past any duty cycle.
          const long seconds = argument.substring(3).toInt();
          if (seconds < 1 || seconds > 30) {
            logSerial.printf("LORA_ERR:cw wants 1..30 seconds\n");
          } else if (!loraStart()) {
            logSerial.printf("LORA_ERR:radio not up err=%d\n", lora.lastError());
          } else if (!lora.carrier(true)) {
            logSerial.printf("LORA_ERR:cw err=%d\n", lora.lastError());
          } else {
            logSerial.printf("LORA_CW:on power=%d seconds=%ld\n", static_cast<int>(gLoraConfig.txPowerDbm), seconds);
            // Blocking on purpose: nothing else may drive the radio while a
            // carrier is up, and the meter's reading is the only output that
            // matters for this command.
            const unsigned long until = millis() + static_cast<unsigned long>(seconds) * 1000UL;
            while (static_cast<int32_t>(millis() - until) < 0) {
              delay(50);
            }

            // Checked, because the failure is an unmodulated carrier left in a
            // licensed band at up to 22 dBm while the console prints "off".
            // Only CMD:LORA OFF would then stop it, and nobody would know to
            // type it.
            if (!lora.carrier(false)) {
              logSerial.printf("LORA_CW:STILL ON -- stop failed err=%d, use CMD:LORA OFF\n", lora.lastError());
            } else {
              logSerial.printf("LORA_CW:off\n");
            }

            // carrier() takes the radio out of receive (LoraRadio.cpp), and a
            // responder that came into this command listening has to leave it
            // listening -- a board that goes quiet after a power measurement
            // reads as "out of range" in the range test that follows. The
            // service task's watchdog would do it on the next tick anyway;
            // doing it here means the gap is never even one tick wide.
            if (gLoraListenWanted && !lora.listening() && !lora.startListening()) {
              logSerial.printf("LORA_ERR:rx not restored after cw err=%d\n", lora.lastError());
            }
          }
        } else if (upper.startsWith("POWER ")) {
          const long dbm = argument.substring(6).toInt();
          if (dbm < -9 || dbm > 22) {
            logSerial.printf("LORA_ERR:power wants -9..22 dBm\n");
          } else {
            gLoraConfig.txPowerDbm = static_cast<int8_t>(dbm);
            if (loraReconfigure()) {
              logSerial.printf("LORA_OK:power=%d\n", static_cast<int>(gLoraConfig.txPowerDbm));
            } else {
              logSerial.printf("LORA_ERR:reconfigure failed err=%d\n", lora.lastError());
            }
          }
        } else if (upper.startsWith("FREQ ")) {
          const float mhz = argument.substring(5).toFloat();
          // The SX1262's own range. What is legal is much narrower and is not
          // this firmware's to decide: EU 868 duty cycle and sub-band limits
          // are open questions (parent docs/TODO.md, T-285) and this command
          // exists on a bench build only.
          if (mhz < 150.0f || mhz > 960.0f) {
            logSerial.printf("LORA_ERR:freq wants 150..960 MHz\n");
          } else {
            gLoraConfig.freqMhz = mhz;
            if (loraReconfigure()) {
              logSerial.printf("LORA_OK:freq=%.3f\n", gLoraConfig.freqMhz);
            } else {
              logSerial.printf("LORA_ERR:reconfigure failed err=%d\n", lora.lastError());
            }
          }
        } else if (upper == "ISR ON" || upper == "ISR OFF") {
          // Detaching the interrupt is how the tick gets tested. A missed DIO1
          // edge leaves a listening radio deaf while LORA_STATE still reports
          // listening=1, so the tick is the only thing standing between that
          // and a silent failure -- and a fallback nobody has exercised is a
          // wish, not a guarantee (docs/lora-bringup.md, "What a hardware pass
          // has to check", item 5).
          gLoraIsrWanted = upper.endsWith("ON");
          if (lora.ready()) {
            if (gLoraIsrWanted) {
              lora.setPacketAction(loraDio1Isr);
            } else {
              lora.clearPacketAction();
            }
          }
          logSerial.printf("LORA_OK:isr=%d tick=%lums\n", gLoraIsrWanted ? 1 : 0,
                           static_cast<unsigned long>(kLoraServiceTickMs));
#ifdef ENABLE_LORA_MESH
        } else if (upper == "MESH" || upper == "MESH ON") {
          if (gMeshRunning) {
            logSerial.printf("LORA_OK:mesh=1 already running\n");
          } else {
            // **A bench hold, not the rider's switch.** This forces the radio
            // up on whatever screen is showing and does not write
            // `loraMeshOn`, so a console session cannot silently leave a
            // device enabled for its owner. The screens obey the gate; this
            // deliberately does not (see the holder enum).
            gMeshHolders |= kMeshHolderConsole;
            meshApplyHolders();
            if (!gMeshRunning) {
              logSerial.printf("LORA_ERR:radio not up err=%d\n", lora.lastError());
            } else {
              logSerial.printf("LORA_OK:mesh=1 hold=console name=%s key=%02x%02x%02x%02x stored=%d\n", gMeshNodeName,
                               gMesh.self_id.pub_key[0], gMesh.self_id.pub_key[1], gMesh.self_id.pub_key[2],
                               gMesh.self_id.pub_key[3], gMesh.identityPersisted() ? 1 : 0);
            }
          }
        } else if (upper == "MESH OFF") {
          // Drops the console's hold only. A screen that still wants the radio
          // keeps it, which is the whole reason holders are a mask.
          gMeshHolders &= static_cast<uint8_t>(~kMeshHolderConsole);
          meshApplyHolders();
          logSerial.printf("LORA_OK:mesh=%d hold=0x%x\n", gMeshRunning ? 1 : 0, static_cast<unsigned>(gMeshHolders));
        } else if (upper == "ADVERT") {
          // "started", not "sent", for the same reason PONG says it: this
          // queues a packet and the service task puts it on the air later.
          {
            const LoraAdvertResult r = meshSendAdvert(LoraTxReason::Manual, /*allowNoClock=*/true);
            if (r == LoraAdvertResult::Sent) {
              logSerial.printf("LORA_OK:advert started\n");
            } else {
              // The reason, not a list of candidates. The old line named two
              // causes and the common one was neither
              // (docs/lora-mesh.md, "One cause per refusal").
              logSerial.printf("LORA_ERR:advert not sent -- %s\n", loraAdvertResultText(r));
            }
          }
        } else if (upper.startsWith("BEACON")) {
          const long seconds =
              (upper == "BEACON" || upper == "BEACON OFF") ? 0 : strtol(argument.c_str() + 6, nullptr, 10);
          if (seconds == 0) {
            gMeshBeaconSec = 0;
            SETTINGS.loraBeaconSec = 0;
            SETTINGS.saveToFile();
            logSerial.printf("LORA_OK:beacon=0\n");
          } else if (seconds < static_cast<long>(kMeshBeaconMinSec)) {
            // Refused rather than clamped. A clamp would answer OK to a number
            // the device did not use, and the next person reads the cadence off
            // the command they typed.
            logSerial.printf("LORA_ERR:beacon minimum is %lus -- below it this channel's duty cycle is over 1%%\n",
                             static_cast<unsigned long>(kMeshBeaconMinSec));
          } else {
            gMeshBeaconSec = static_cast<uint32_t>(seconds);
            SETTINGS.loraBeaconSec = static_cast<uint16_t>(seconds);
            SETTINGS.saveToFile();
            logSerial.printf("LORA_OK:beacon=%lus\n", static_cast<unsigned long>(gMeshBeaconSec));
          }
        } else if (upper.startsWith("NAME ")) {
          // `argument`, not `upper`: the name goes out on the air as typed.
          snprintf(gMeshNodeName, sizeof(gMeshNodeName), "%s", argument.c_str() + 5);
          snprintf(SETTINGS.loraNodeName, sizeof(SETTINGS.loraNodeName), "%s", gMeshNodeName);
          SETTINGS.saveToFile();
          logSerial.printf("LORA_OK:name=%s\n", gMeshNodeName);
        } else if (upper == "PEERS") {
          const LoraPeerTable& peers = gMesh.peers();
          logSerial.printf("LORA_PEERS:count=%u rejected=%lu mesh=%d\n", static_cast<unsigned>(peers.count()),
                           static_cast<unsigned long>(gMesh.advertsRejected()), gMeshRunning ? 1 : 0);
          const uint32_t nowMs = millis();
          for (size_t i = 0; i < peers.count(); ++i) {
            const LoraPeer& peer = peers.at(i);
            // The age is ours, from our own uptime. The sender's own timestamp
            // is printed beside it and believed about nothing: a node with no
            // clock stamps a number that means nothing at all.
            logSerial.printf(
                "LORA_PEER:%u key=%02x%02x%02x%02x name=%s rssi=%d snr=%d age=%lus adv=%u", static_cast<unsigned>(i),
                peer.pubKey[0], peer.pubKey[1], peer.pubKey[2], peer.pubKey[3], peer.name[0] != '\0' ? peer.name : "-",
                static_cast<int>(peer.rssiDbm), static_cast<int>(peer.snrDb),
                static_cast<unsigned long>((nowMs - peer.heardUptimeMs) / 1000), static_cast<unsigned>(peer.adverts));
            if (peer.hasLoc) {
              logSerial.printf(" loc=%.6f,%.6f\n", static_cast<double>(peer.latE6) / 1e6,
                               static_cast<double>(peer.lonE6) / 1e6);
            } else {
              // Not 0,0. Nothing printed at all, because the two are different
              // statements and only one of them is true.
              logSerial.printf(" loc=-\n");
            }
          }
#endif  // ENABLE_LORA_MESH
        } else {
          logSerial.printf(
              "LORA_ERR:unknown -- ON OFF RX TX PING PONG POWER FREQ SF BW TCXO OSC CW ISR"
#ifdef ENABLE_LORA_MESH
              " MESH ADVERT BEACON NAME PEERS"
#endif
              "\n");
        }
#endif
#ifdef ENABLE_GNSS_CMD
      } else if (cmd == "GNSS" || cmd.startsWith("GNSS ")) {
        // Bring-up instrument for the on-board GNSS receiver. Devel-only on
        // purpose (-DENABLE_GNSS_CMD lives in env:t5s3pro and in no release
        // env; the receiver itself is FREEINK_CAP_GNSS, GnssAccess.h) for two
        // separate reasons -- it powers a radio rail, and its reply is the
        // rider's exact position.
        //
        //   CMD:GNSS           ->  GNSS_FIX:... | GNSS_NOFIX:... | GNSS_OFF
        //   CMD:GNSS ON        ->  GNSS_OK:on
        //   CMD:GNSS OFF       ->  GNSS_OK:off
        //   CMD:GNSS RAW ON    ->  GNSS_OK:raw=1   (every sentence to the log)
        //   CMD:GNSS RAW OFF   ->  GNSS_OK:raw=0
        //   CMD:GNSS RAW BYTES ON  ->  GNSS_OK:rawbytes=1  (every byte, hex-dumped
        //                          in GNSS_RAWBYTES: lines -- sees a binary CASIC
        //                          reply that RAW ON cannot, because it has no '$'
        //                          and no NMEA checksum)
        //   CMD:GNSS RAW BYTES OFF ->  GNSS_OK:rawbytes=0
        //   CMD:GNSS SEND <hex>    ->  GNSS_OK:sent=<n> bytes  (T-210: write a
        //                          pre-computed frame verbatim, hex with or
        //                          without spaces; RAW BYTES ON first to see
        //                          the reply)
        //   CMD:GNSS EPH       ->  dead on the L76K, LT= is always 0 (use NAV-STATUS)
        //   CMD:GNSS PROBE     ->  GNSS_PROBE:...  (run first, on a cold boot)
        //   CMD:GNSS RELEASE   ->  GNSS_RELEASE:... (writes the rail pin, step 2a)
        //   CMD:GNSS LINGER [s] ->  GNSS_LINGER:<s>s held=<0|1> left=<s>s
        //                      (how long the rail stays up after the receiver
        //                       stops; 0 cuts it at once, as before 2026-12-04)
        //   CMD:GNSS LOG       ->  GNSS_LOG:...    (sizes of the fix log, never its rows)
        //   CMD:GNSS SKY 12    ->  GNSS_OK:sky=12 heard=9 best=45  (a synthetic
        //                          sky for the wait screen -- GnssFakeSky.h)
        //   CMD:GNSS SKY OFF   ->  GNSS_OK:sky=off
        //
        // Reading the reply: `ttff` is NOT an acquisition time on a receiver
        // that was already running -- Gnss::timeToFirstFixMs() spells out why
        // anything under about 1.2 s means only "already tracking".
        //
        // Three counters say whether the rest of the line can be believed, and
        // they are not the same claim. `rxfull` is this firmware's own guess
        // that the ring came close to full, so it fires on a stall that lost
        // nothing. `ovf` is the driver saying the ring actually refused bytes,
        // and `fifoovf` is the driver saying bytes were dropped on the floor.
        // Non-zero `ovf` or `fifoovf` means every other count in the line is an
        // undercount; all three zero across a window whose sentence count also
        // matches the receiver's baseline rate is what "nothing was lost" looks
        // like. `rxbuf` is the ring the driver actually granted, which is not
        // always the size that was asked for.
        String argument = cmd.substring(4);
        argument.trim();
        argument.toUpperCase();

        if (argument.startsWith("SKY")) {
          // A synthetic sky for the wait screen, so the plot can be judged
          // without waiting for weather (GnssFakeSky.h). Feeds the sky and the
          // readout's counts only -- never a position, so the map is unaffected
          // and a screenshot taken with this on says nothing about it.
          String amount = argument.substring(3);
          amount.trim();
          if (amount.length() == 0 || amount == "OFF" || amount == "0") {
            FAKE_SKY.disable();
            logSerial.printf("GNSS_OK:sky=off\n");
          } else {
            const long requested = amount.toInt();
            if (requested <= 0) {
              logSerial.printf("GNSS_ERR:sky wants a count or OFF\n");
            } else {
              FAKE_SKY.enable(static_cast<uint8_t>(requested > 255 ? 255 : requested));
              logSerial.printf("GNSS_OK:sky=%u heard=%u best=%u\n", static_cast<unsigned>(FAKE_SKY.count()),
                               static_cast<unsigned>(FAKE_SKY.satsWithSignal()),
                               static_cast<unsigned>(FAKE_SKY.bestSnr()));
            }
          }
        } else if (argument == "ON") {
          if (gnssStart()) {
            logSerial.printf("GNSS_OK:on\n");
          } else {
            logSerial.printf("GNSS_ERR:power rail or expander unavailable\n");
          }
        } else if (argument == "LINGER" || argument.startsWith("LINGER ")) {
          // How long the rail stays up after the receiver stops, in seconds.
          // 0 restores the pre-2026-12-04 behaviour of cutting it at once.
          //
          //   CMD:GNSS LINGER       ->  GNSS_LINGER:300s held=0 left=0
          //   CMD:GNSS LINGER 60    ->  GNSS_LINGER:60s held=0 left=0
          //
          // A bench instrument: the window's battery cost has never been
          // measured on this board, and changing it without a reflash is what
          // makes measuring it cheap. Not persisted -- a reboot returns to the
          // compiled default, so no experiment can quietly become the product.
          String rest = argument.length() > 6 ? argument.substring(7) : String("");
          rest.trim();
          if (!rest.isEmpty()) {
            const long seconds = rest.toInt();
            if (seconds < 0 || seconds > 3600) {
              logSerial.printf("GNSS_ERR:LINGER wants 0..3600 seconds\n");
              rest = "";
            } else {
              gGnssRailLingerMs = static_cast<uint32_t>(seconds) * 1000UL;
              if (gGnssRailLingerMs == 0) t5s3RailHold(kRailUserGnssLinger, false);
            }
          }
          const bool held = (t5s3RailUsers & kRailUserGnssLinger) != 0;
          const uint32_t elapsed = millis() - gGnssRailLingerSinceMs;
          const uint32_t left = (held && elapsed < gGnssRailLingerMs) ? (gGnssRailLingerMs - elapsed) / 1000UL : 0;
          logSerial.printf("GNSS_LINGER:%lus held=%d left=%lus\n",
                           static_cast<unsigned long>(gGnssRailLingerMs / 1000UL), held ? 1 : 0,
                           static_cast<unsigned long>(left));
        } else if (argument == "LOG") {
          // "Did the ride record?" -- a question with a wrong answer available,
          // which is the point. Sizes only, never rows: the file is the rider's
          // track and printing it would hand a position log to anyone with a
          // cable.
          uint32_t onCard = 0;
          uint32_t buffered = 0;
          bool loggingDisabled = false;
          GnssLog::status(onCard, buffered, loggingDisabled);
          logSerial.printf("GNSS_LOG:setting=%u bytes=%lu buffered=%lu disabled=%d path=%s\n",
                           static_cast<unsigned>(SETTINGS.mapGnssLog), static_cast<unsigned long>(onCard),
                           static_cast<unsigned long>(buffered), loggingDisabled ? 1 : 0, GnssLog::kPath);
        } else if (argument == "OFF") {
          gnss.end();
          logSerial.printf("GNSS_OK:off\n");
        } else if (argument == "PROBE") {
          // Answers one question and must run BEFORE any CMD:GNSS ON in the
          // session, on a boot that is a real power-on rather than a reset:
          // is the receiver's rail held on by the board, or was it left on by an
          // earlier session? The 2026-08-31 bring-up could not tell those apart
          // and wrongly published the first one (docs/gnss.md).
          //
          // Reads the expander's direction, then opens the UART with NO power
          // hook at all, so nothing here can write the rail and spoil the
          // reading. Check the ROM's reset cause in the boot log too: only
          // POWERON makes the answer mean anything.
          uint8_t config0 = 0;
          uint8_t config1 = 0;
          uint8_t output0 = 0;
          uint8_t input0 = 0;
          const bool haveConfig = gnssReadExpanderRegister(0x06, &config0);
          // CONFIG1 is the addressing cross-check, because this firmware really
          // does configure port 1: prepareEpdPower() sets IO10, IO11, IO13, IO14,
          // IO15 as outputs and IO16, IO17 as inputs, and nothing that runs
          // configures IO12 (BoardT5S3::begin(), which would, is never called).
          // So under the datasheet's all-inputs default this must read 0xC4. If
          // it does, register 0x06 is being addressed correctly too and the port 0
          // reading has to be believed.
          const bool haveConfig1 = gnssReadExpanderRegister(0x07, &config1);
          const bool haveOutput = gnssReadExpanderRegister(0x02, &output0);
          const bool haveInput = gnssReadExpanderRegister(0x00, &input0);
          if (!haveConfig || !haveConfig1 || !haveOutput || !haveInput) {
            logSerial.printf("GNSS_PROBE_ERR:expander read failed\n");
          } else {
            const bool isInput = (config0 & 0x01) != 0;
            GnssConfig probe;
            probe.serial = &Serial1;
            probe.rxPin = T5S3_GPS_RXD;
            probe.txPin = T5S3_GPS_TXD;
            probe.baud = 9600;
            probe.powerEnable = nullptr;  // the whole point
            probe.powerSettleMs = 0;
            gnss.begin(probe);
            const unsigned long until = millis() + 2500;
            while (millis() < until) {
              gnss.poll();
            }
            logSerial.printf(
                "GNSS_PROBE:reset=%s cfg0=0x%02X cfg1=0x%02X(want 0xC4) out0=0x%02X in0=0x%02X "
                "io00_dir=%s io00_level=%s bytes=%lu sent=%lu cserr=%lu ferr=%lu\n",
                gnssResetReasonName(), config0, config1, output0, input0, isInput ? "input" : "output",
                (input0 & 0x01) ? "high" : "low", static_cast<unsigned long>(gnss.bytesRead()),
                static_cast<unsigned long>(gnss.sentencesParsed()), static_cast<unsigned long>(gnss.checksumErrors()),
                static_cast<unsigned long>(gnss.framingErrors()));
            gnss.end();  // powerEnable is null, so this touches no rail
          }
        } else if (argument == "RELEASE") {
          // Step 2a of docs/gnss-to-map-plan.md, and it replaces the power-cycle
          // route rather than adding to it. PROBE answers a proxy -- what
          // direction the expander pin has -- and four attempts at reading that
          // proxy on a "cold" boot failed for reasons that had nothing to do with
          // the rail. The real question is whether anything OTHER than the
          // expander holds LORA_GPS_EN high. Stop the expander driving it, and
          // ask the receiver:
          //
          //   NMEA keeps flowing -> something on the board holds the rail, so the
          //                         receiver is powered by design.
          //   NMEA stops         -> the expander's own latched output was holding
          //                         it, and no reset has ever cleared that latch.
          //
          // Its own subcommand because it writes device state, and named so
          // nobody reaches for it while looking for a read.
          //
          // Three windows, not one. The baseline proves the receiver was
          // streaming BEFORE the release, so a silent middle window means the
          // release stopped it rather than that nothing was ever running -- the
          // failure mode that would otherwise read as a clean answer. The restore
          // window proves the test left the board as it found it.
          //
          // Each window reports the CONFIG0 readback beside its byte count,
          // because an I2C write that silently did not take would show "NMEA
          // still flows" and look exactly like the by-design answer.
          uint8_t cfgBase = 0;
          if (!gnssReadExpanderRegister(0x06, &cfgBase)) {
            logSerial.printf("GNSS_RELEASE_ERR:expander read failed\n");
          } else {
            // powerEnable stays null for the same reason PROBE leaves it null:
            // the rail must not be written by the very code that is measuring it.
            // LORA_RST is deliberately left alone too, so this differs from the
            // steady state in exactly one bit -- the one under test.
            GnssConfig probe;
            probe.serial = &Serial1;
            probe.rxPin = T5S3_GPS_RXD;
            probe.txPin = T5S3_GPS_TXD;
            probe.baud = 9600;
            probe.powerEnable = nullptr;
            probe.powerSettleMs = 0;
            gnss.begin(probe);

            unsigned long bytesBefore = 0;
            unsigned long sentBefore = 0;
            const auto sample = [&](unsigned long windowMs, unsigned long* bytesOut, unsigned long* sentOut) {
              const unsigned long until = millis() + windowMs;
              while (millis() < until) {
                gnss.poll();
              }
              const unsigned long bytesNow = static_cast<unsigned long>(gnss.bytesRead());
              const unsigned long sentNow = static_cast<unsigned long>(gnss.sentencesParsed());
              *bytesOut = bytesNow - bytesBefore;
              *sentOut = sentNow - sentBefore;
              bytesBefore = bytesNow;
              sentBefore = sentNow;
            };

            unsigned long baseBytes = 0, baseSent = 0;
            sample(3000, &baseBytes, &baseSent);

            // Direction only. The output register is left holding whatever it
            // held, so the restore below can put the pin back without guessing.
            const bool released = BoardT5S3::setPca9535PinMode(PCA9535_IO00_LORA_GPS_EN, INPUT);
            uint8_t cfgReleased = 0;
            const bool haveReleased = gnssReadExpanderRegister(0x06, &cfgReleased);

            // 5 s, not 3: the receiver's own supply has bulk capacitance, and a
            // rail that is coasting down looks like a working receiver for the
            // first part of the window.
            unsigned long offBytes = 0, offSent = 0;
            sample(5000, &offBytes, &offSent);

            // Level before direction, the same order gnssPowerEnable() uses and
            // for the same reason: switching to output first would drive
            // whatever the output register happens to hold.
            const bool wroteLevel = BoardT5S3::writePca9535Pin(PCA9535_IO00_LORA_GPS_EN, true);
            const bool restored = BoardT5S3::setPca9535PinMode(PCA9535_IO00_LORA_GPS_EN, OUTPUT);
            uint8_t cfgRestored = 0;
            const bool haveRestored = gnssReadExpanderRegister(0x06, &cfgRestored);

            unsigned long backBytes = 0, backSent = 0;
            sample(4000, &backBytes, &backSent);

            logSerial.printf(
                "GNSS_RELEASE:reset=%s cfg0_base=0x%02X cfg0_released=0x%02X cfg0_restored=0x%02X "
                "wrote=%d released=%d restored=%d "
                "base_bytes=%lu base_sent=%lu off_bytes=%lu off_sent=%lu back_bytes=%lu back_sent=%lu\n",
                gnssResetReasonName(), cfgBase, haveReleased ? cfgReleased : 0xEE, haveRestored ? cfgRestored : 0xEE,
                wroteLevel ? 1 : 0, released ? 1 : 0, restored ? 1 : 0, baseBytes, baseSent, offBytes, offSent,
                backBytes, backSent);
            gnss.end();  // powerEnable is null, so this touches no rail
          }
        } else if (argument == "RAW ON" || argument == "RAW") {
          gnss.setRawSink(gnssRawSink);
          logSerial.printf("GNSS_OK:raw=1\n");
        } else if (argument == "RAW OFF") {
          gnss.setRawSink(nullptr);
          logSerial.printf("GNSS_OK:raw=0\n");
        } else if (argument == "RAW BYTES ON") {
          gnss.setRawByteSink(gnssRawByteSink);
          logSerial.printf("GNSS_OK:rawbytes=1\n");
        } else if (argument == "RAW BYTES OFF") {
          gnss.setRawByteSink(nullptr);
          gnssFlushRawBytes();  // the tail of the last reply may still be buffered
          logSerial.printf("GNSS_OK:rawbytes=0\n");
        } else if (argument.startsWith("SEND")) {
          // T-210: write a pre-computed frame verbatim -- T-209's bench sends
          // ready-made CASIC bytes, so this needs no framing and no checksum,
          // only a hex decode. Hex with or without spaces, e.g.
          // "SEND BACE0400060206FF01000003020602" and
          // "SEND BA CE 04 00 06 02 06 FF 01 00 00 03 02 06 02" both work;
          // RAW BYTES ON first, or the reply goes nowhere (same rule as EPH's
          // PCAS06 query above).
          String hexArg = argument.substring(4);
          hexArg.trim();
          String hexClean;
          hexClean.reserve(hexArg.length());
          for (unsigned int i = 0; i < hexArg.length(); ++i) {
            const char ch = hexArg[i];
            if (ch != ' ') hexClean += ch;
          }
          static constexpr size_t kMaxSendBytes = 128;
          const auto hexNibble = [](char ch) -> int {
            if (ch >= '0' && ch <= '9') return ch - '0';
            if (ch >= 'A' && ch <= 'F') return ch - 'A' + 10;
            return -1;
          };
          if (hexClean.length() == 0 || (hexClean.length() % 2) != 0) {
            logSerial.printf("GNSS_ERR:SEND wants an even number of hex digits\n");
          } else if (hexClean.length() / 2 > kMaxSendBytes) {
            logSerial.printf("GNSS_ERR:SEND payload too long, max %u bytes\n", static_cast<unsigned>(kMaxSendBytes));
          } else {
            const size_t byteCount = hexClean.length() / 2;
            uint8_t bytes[kMaxSendBytes];
            bool badHex = false;
            for (size_t i = 0; i < byteCount; ++i) {
              const int hi = hexNibble(hexClean[i * 2]);
              const int lo = hexNibble(hexClean[i * 2 + 1]);
              if (hi < 0 || lo < 0) {
                badHex = true;
                break;
              }
              bytes[i] = static_cast<uint8_t>((hi << 4) | lo);
            }
            if (badHex) {
              logSerial.printf("GNSS_ERR:SEND has non-hex characters\n");
            } else if (gnss.sendRaw(bytes, byteCount)) {
              logSerial.printf("GNSS_OK:sent=%u bytes, RAW BYTES ON to see the reply\n",
                               static_cast<unsigned>(byteCount));
            } else {
              logSerial.printf("GNSS_ERR:send failed, receiver not running\n");
            }
          }
        } else if (argument == "EPH") {
          // Ask a CASIC receiver how many valid ephemerides it is holding. The
          // answer comes back as an ordinary sentence carrying `LT=<n>`, so it
          // reaches the raw sink and nothing else -- CMD:GNSS RAW ON first.
          //
          // **It does not work on the L76K, measured 2026-09-11 (T-209): `LT=`
          // is 0 in every reply, including seconds when NAV-STATUS reported
          // three effective ephemerides.** So this command answers nothing on
          // this board and is kept only because a future receiver may fill the
          // field in.
          //
          // **The working instrument is NAV-STATUS (0x01 0x00)**, enabled with
          // CFG-MSG and read per satellite: it is what answered the question
          // this comment used to claim for LT=, namely whether a rail cycle
          // costs the receiver its ephemeris. It does not below about 3 min and
          // does above about 5. docs/gnss.md, "What the bench actually
          // answered".
          //
          // Reading it rather than injecting it is the whole point. Ephemeris
          // *injection* on this module is a known unsolved problem -- CASIC's
          // own spec lists MSG-GPSEPH as an output, and OpenTrailPaper measured
          // 4 ACKs out of 33 attempts with the count staying at zero
          // (investigations/agnss.md). The module decodes its own ephemeris
          // perfectly given signal, so retention is the lever, not injection.
          if (gnss.sendNmeaSentence("PCAS06,L")) {
            logSerial.printf(
                "GNSS_OK:eph-query sent -- LT= reads 0 on the L76K whatever it holds, "
                "measured 2026-09-11; enable NAV-STATUS instead\n");
          } else {
            logSerial.printf("GNSS_ERR:eph query not sent, receiver not running\n");
          }
        } else if (argument.length() > 0) {
          logSerial.printf(
              "GNSS_ERR:expected ON, OFF, PROBE, RELEASE, EPH, SEND <hex>, RAW ON, RAW OFF, RAW BYTES ON or RAW "
              "BYTES OFF\n");
        } else if (!gnss.running()) {
          logSerial.printf("GNSS_OFF\n");
        } else {
          // One line, fixed key=value shape, so a host script can grep it and a
          // person can read it. used/inview/tracked are three different counts
          // and the difference between them is the whole diagnosis: inview from
          // the almanac, tracked from a non-zero C/N0, used in the solution.
          const GnssFix& fix = gnss.fix();
          if (fix.valid) {
            logSerial.printf(
                "GNSS_FIX:q=%u used=%u inview=%u tracked=%u bestsnr=%u lat=%.6f lon=%.6f alt=%.1f "
                "hdop=%.2f speed=%.1f course=%.1f utc=%lu ttff=%lu age=%lu uptime=%lu sent=%lu cserr=%lu "
                "ferr=%lu rxfull=%lu ovf=%lu fifoovf=%lu rxbuf=%lu bytes=%lu\n",
                static_cast<unsigned>(fix.quality), static_cast<unsigned>(fix.satsUsed),
                static_cast<unsigned>(gnss.satsInView()), static_cast<unsigned>(gnss.satsWithSignal()),
                static_cast<unsigned>(gnss.bestSnr()), fix.latitude, fix.longitude, fix.altitudeMeters, fix.hdop,
                fix.speedKmh, fix.courseDegrees, static_cast<unsigned long>(fix.utc),
                static_cast<unsigned long>(gnss.timeToFirstFixMs()), static_cast<unsigned long>(gnss.fixAgeMs()),
                static_cast<unsigned long>(gnss.uptimeMs()), static_cast<unsigned long>(gnss.sentencesParsed()),
                static_cast<unsigned long>(gnss.checksumErrors()), static_cast<unsigned long>(gnss.framingErrors()),
                static_cast<unsigned long>(gnss.rxNearlyFullEvents()), static_cast<unsigned long>(gnss.ringOverflows()),
                static_cast<unsigned long>(gnss.fifoOverflows()), static_cast<unsigned long>(gnss.rxBufferSize()),
                static_cast<unsigned long>(gnss.bytesRead()));
          } else {
            logSerial.printf(
                "GNSS_NOFIX:q=%u inview=%u tracked=%u bestsnr=%u utc=%lu uptime=%lu sent=%lu cserr=%lu "
                "ferr=%lu rxfull=%lu ovf=%lu fifoovf=%lu rxbuf=%lu bytes=%lu\n",
                static_cast<unsigned>(fix.quality), static_cast<unsigned>(gnss.satsInView()),
                static_cast<unsigned>(gnss.satsWithSignal()), static_cast<unsigned>(gnss.bestSnr()),
                static_cast<unsigned long>(fix.utc), static_cast<unsigned long>(gnss.uptimeMs()),
                static_cast<unsigned long>(gnss.sentencesParsed()), static_cast<unsigned long>(gnss.checksumErrors()),
                static_cast<unsigned long>(gnss.framingErrors()), static_cast<unsigned long>(gnss.rxNearlyFullEvents()),
                static_cast<unsigned long>(gnss.ringOverflows()), static_cast<unsigned long>(gnss.fifoOverflows()),
                static_cast<unsigned long>(gnss.rxBufferSize()), static_cast<unsigned long>(gnss.bytesRead()));
          }
        }
#endif
#ifdef ENABLE_LOWVOLT_CMD
      } else if (cmd == "LOWVOLT" || cmd.startsWith("LOWVOLT ")) {
        // The low-voltage ladder from the bench (T-2142).
        //
        //   CMD:LOWVOLT           ->  LOWVOLT:rung=0 mv=3912 ext=1 sim=0 below=0,0,0 shed=0
        //                                     warn=3450 shed_mv=3350 cut=3200 boot=3300
        //   CMD:LOWVOLT SIM 3150  ->  LOWVOLT_OK:sim=3150
        //   CMD:LOWVOLT SIM 0     ->  LOWVOLT_OK:sim=0
        //
        // `mv` and `ext` are the last *sample*, up to lowvolt::kSampleMs old,
        // not a fresh read: they are what the ladder decided on, which is the
        // question when a rung did or did not fire.
        //
        // **Why SIM exists.** The only other way to walk this sequence is to run
        // a cell into the floor, and running board A into it is what BUG-040
        // was. SIM also forces external power absent, because this command
        // arrives over USB and the ladder ignores every sample taken on an
        // input. It is consumed by the next boot guard, so a simulated cut
        // refuses exactly one boot and the press after that boots normally.
        // Until then the running ladder reads only the simulated value, so a
        // SIM left in force hides the real cell for the whole uptime -- end
        // every walk with `SIM 0`. `sim=` in the report says when one is in force.
        //
        // On a T5 S3 Pro on battery the cut is ship mode, whose wake is a
        // power-on reset: RTC memory is gone and SIM with it, so the boot after
        // a ship-mode cut reads the real cell. `reset=` is esp_reset_reason()
        // as a number (esp_system.h: 1 POWERON, 8 DEEPSLEEP), which is how a
        // walk tells the two cuts apart after the fact.
        //
        // Devel-only (platformio.ini, ENABLE_LOWVOLT_CMD). The read half leaks a
        // battery voltage; SIM lets whoever holds the cable sleep the device.
        if (cmd.startsWith("LOWVOLT SIM ")) {
          String arg = cmd.substring(12);
          arg.trim();
          const long v = arg.toInt();
          // toInt() answers 0 for "abc", and 0 means "clear": a typo must not
          // silently drop a simulation that is in force.
          if ((v == 0 && arg != "0") || (v != 0 && (v < lowvolt::kPlausibleMinMv || v > lowvolt::kPlausibleMaxMv))) {
            logSerial.printf("LOWVOLT_ERR:sim out of range %u..%u, or 0 to clear\n",
                             static_cast<unsigned>(lowvolt::kPlausibleMinMv),
                             static_cast<unsigned>(lowvolt::kPlausibleMaxMv));
          } else {
            gLowVoltSimMv = static_cast<uint16_t>(v);
            logSerial.printf("LOWVOLT_OK:sim=%u\n", static_cast<unsigned>(gLowVoltSimMv));
          }
        } else if (cmd == "LOWVOLT") {
          logSerial.printf(
              "LOWVOLT:rung=%u mv=%u ext=%d sim=%u below=%u,%u,%u shed=%d warn=%u shed_mv=%u cut=%u boot=%u "
              "reset=%d\n",
              static_cast<unsigned>(gLowVoltLadder.rung()), static_cast<unsigned>(gLowVoltLastMv),
              static_cast<int>(gLowVoltLastExt), static_cast<unsigned>(gLowVoltSimMv),
              static_cast<unsigned>(gLowVoltLadder.below(lowvolt::Rung::Warn)),
              static_cast<unsigned>(gLowVoltLadder.below(lowvolt::Rung::Shed)),
              static_cast<unsigned>(gLowVoltLadder.below(lowvolt::Rung::Cut)), static_cast<int>(gLowVoltShed),
              static_cast<unsigned>(lowvolt::kWarnMv), static_cast<unsigned>(lowvolt::kShedMv),
              static_cast<unsigned>(lowvolt::kCutMv), static_cast<unsigned>(lowvolt::kBootClearMv),
              static_cast<int>(esp_reset_reason()));
        } else {
          logSerial.printf("LOWVOLT_ERR:usage CMD:LOWVOLT | CMD:LOWVOLT SIM <mv>\n");
        }
#endif
#ifdef ENABLE_BATT_CMD
      } else if (cmd == "BATT" || cmd.startsWith("BATT ")) {
        // The gauge's own numbers, on demand, for a power run whose other half
        // is a meter on VBUS.
        //
        // **Why this exists at all.** A USB meter reads the board *plus* the
        // charger, so a VBUS number is not board draw while a cell is charging
        // behind it (parent docs/usb-power-meter.md). Subtracting the gauge's
        // average current is one of the three ways round that, and it needs the
        // number at the same instant as the meter reading -- which means on
        // demand from the host, not once a minute in a log.
        //
        // **Why it re-reads the registers instead of asking BatteryMonitor.**
        // The SDK already reads all three (freeink-sdk BatteryMonitor.cpp:211
        // reads 0x0C) and throws the current away: its public Status carries
        // percentage, millivolts and a charging bool, no current. Adding a field
        // there means a change to freeink-sdk, which is a mirror of upstream
        // carrying almost nothing of ours and whose pointer moves in a pass of
        // its own (docs/freeink-sdk-fork.md) -- a bench command should not wait
        // on that, so this reads the same registers from our side. (Until
        // 2026-09-03 this comment said the SDK was upstream's repo outright,
        // which stopped being true when it was forked; the approach did not
        // change, only the reason given for it.)
        //
        //   CMD:BATT  ->  BATT:mv=4102 pct=100 curr_ma=-38 chg=1 gauge=0x55 charger=0x6b temp_c=24.3 int_temp_c=24.3
        //
        // A field that could not be read prints `?`. curr_ma is signed: TI's
        // sign convention is positive into the cell (charging), negative out of
        // it, which is why a charging board reports the opposite sign to what
        // "draw" suggests.
        //
        // Devel-only like the rest, and today only in env:t5s3pro -- the board
        // with the gauge that the power campaign is measuring. X3 carries a
        // BQ27220 too and would answer this on the C3 binary, so the flag is
        // worth widening when that measurement comes up; until then a C3 build
        // does not pay for it. It leaks nothing about the rider --
        // no position, no route, no identity -- so the reason is not secrecy: a
        // command with no UI behind it and one measurement session's worth of
        // use does not belong in a build a stranger flashes.
        //
        // **CMD:BATT DM <hex>** reads one 32-byte data-memory block instead
        // (T-251's third question). Two of the gauge's defaults decide whether
        // a small current means anything at all: `Deadband` (0x91DE, default
        // 5 mA) makes Current() report a hard 0 below it, and Operation Config A
        // (0x9206, default 0x0484, bit 2) lets the gauge drop to a 20 s sample
        // period below the Sleep Current threshold. Whether LilyGo left either
        // at TI's default was unreadable until this existed, so every "the board
        // draws almost nothing" reading was unfalsifiable.
        //
        //   CMD:BATT DM 0x91DE  ->  BATT_DM:addr=0x91DE len=36 sum=ok u8=5 u16=0x2905 data=05 29 ...
        //
        // `sum=ok` is the point of the reply. A sealed or unresponsive gauge
        // answers a data-memory read with zeros that look exactly like a real
        // "Deadband is 0", so the block is only believable when the address
        // echoes back and MACDataSum() matches what the data adds up to. Read
        // path per SLUUBD4A 2.29-2.31 and 3.1; no CFGUPDATE, because nothing
        // here writes.
        const auto& g = BoardConfig::ACTIVE.batteryGauge;
        String battArg = cmd.length() > 4 ? cmd.substring(5) : String("");
        battArg.trim();
        battArg.toUpperCase();  // the subcommand; a hex address parses either case
        if (g.gaugeAddr == 0) {
          logSerial.printf("BATT_ERR:no gauge on this board\n");
        } else if (battArg.length() > 0 && !battArg.startsWith("DM") && battArg != "SCAN" &&
                   !battArg.startsWith("PROBE") &&
                   !(kGaugeCmdEnabled && (battArg == "GAUGE" || battArg.startsWith("PROVISION")))) {
          logSerial.printf("BATT_ERR:unknown:DM,SCAN,PROBE%s\n", kGaugeCmdEnabled ? ",GAUGE,PROVISION" : "");
#ifdef ENABLE_GAUGE_CMD
        } else if (battArg.startsWith("PROVISION")) {
          // **The bench half of the capacity fix.** The mechanism, the limits
          // and the TRM references live in `gaugeprov` above, because since
          // 2026-11-26 the device runs the same code itself at boot
          // (`gaugeload::tick()`) -- this command is one more caller, kept for
          // inspecting a board and for forcing a write without waiting for a
          // reboot.
          //
          //   CMD:BATT PROVISION        ->  BATT_PROV:dry sec=2 dc=3000->1500 fcc=3000->1500 writes=2
          //   CMD:BATT PROVISION WRITE  ->  BATT_PROV:wrote=2 dc=1500 fcc=1500 verify=ok sec=2
          //
          // A sealed gauge is unsealed to read and sealed again afterwards, so
          // the dry run is not quite read-only on one -- `unsealed=1` says so in
          // the reply. Before that it simply refused, which is how the SDK
          // loader, whose last act is to seal, locked this command out.
          String provArg = battArg.substring(9);
          provArg.trim();
          const bool doWrite = provArg == "WRITE";
          const uint16_t cellMah = gaugeprov::cellMah();
          if (provArg.length() > 0 && !doWrite) {
            logSerial.printf("BATT_ERR:provision:WRITE or nothing\n");
          } else if (cellMah == 0) {
            logSerial.printf("BATT_PROV_ERR:no cell capacity known for this board\n");
          } else {
            const gaugeprov::Result r = gaugeprov::run(cellMah, doWrite);
            if (!r.blockOk) {
              logSerial.printf("BATT_PROV_ERR:block echo=%s sum=%s sec=%u\n", r.echoOk ? "ok" : "bad",
                               r.sumOk ? "ok" : "bad", static_cast<unsigned>(r.sec));
            } else if (r.writes == 0) {
              logSerial.printf("BATT_PROV:match dc=%u fcc=%u sec=%u writes=0 unsealed=%u\n",
                               static_cast<unsigned>(r.dcNow), static_cast<unsigned>(r.fccNow),
                               static_cast<unsigned>(r.sec), r.unsealedToRead ? 1u : 0u);
            } else if (!doWrite) {
              logSerial.printf("BATT_PROV:dry sec=%u dc=%u->%u fcc=%u->%u writes=%u unsealed=%u\n",
                               static_cast<unsigned>(r.sec), static_cast<unsigned>(r.dcNow),
                               static_cast<unsigned>(cellMah), static_cast<unsigned>(r.fccNow),
                               static_cast<unsigned>(cellMah), r.writes, r.unsealedToRead ? 1u : 0u);
            } else if (!r.ok) {
              logSerial.printf("BATT_PROV_ERR:%s sec=%u\n", r.stage, static_cast<unsigned>(r.secAfter));
            } else if (!r.afterReadable) {
              // The write went through; the read-back did not. Saying so beats
              // printing the numbers the failed read left behind.
              logSerial.printf("BATT_PROV:wrote=%u dc=? fcc=? verify=unreadable sec=%u\n", r.writes,
                               static_cast<unsigned>(r.secAfter));
            } else {
              logSerial.printf("BATT_PROV:wrote=%u dc=%u fcc=%u verify=%s sec=%u\n", r.writes,
                               static_cast<unsigned>(r.dcAfter), static_cast<unsigned>(r.fccAfter),
                               r.verified ? "ok" : "bad", static_cast<unsigned>(r.secAfter));
            }
          }
        } else if (battArg == "GAUGE") {
          // **The capacity half of the gauge, which `CMD:BATT` cannot reach.**
          // `pct` alone cannot say why it is wrong: StateOfCharge() is
          // RemainingCapacity() / FullChargeCapacity() (SLUUBD4A 2.21), so a
          // believable-looking percentage can come from a right RM over a wrong
          // FCC just as easily as the reverse. Both live above 0x0F, which is
          // past where `CMD:BATT PROBE` stops.
          //
          //   CMD:BATT GAUGE  ->  BATT_GAUGE:volt_mv=4145 curr_ma=1030 avg_ma=1160
          //                       rm_mah=1016 fcc_mah=3000 dc_mah=3000 soc_pct=34
          //                       soh_pct=100 chgv_mv=4200 chgi_ma=200 temp_dk=3117
          //                       battstat=0x4028 fc=0 tca=0 dsg=0 opstat=0x00A4 sec=2
          //
          // `fc` is the one field a full-cell question turns on. The gauge only
          // pins RM to FCC at a *qualified* charge termination of its own, and
          // the charger's own "done" is not that event, so a board can sit at a
          // terminated charge with fc=0 forever. T-2076.
          //
          // Read-only, every register in TI's SEALED-readable set, so nothing
          // here depends on the gauge being unsealed and nothing here can
          // change what the gauge reports next.
          powerbus::begin();
          struct GaugeReg {
            const char* name;
            uint8_t reg;
            bool isSigned;
          };
          // Order is the reply's order, not the register map's: the three
          // capacities sit together because they are read together.
          static constexpr GaugeReg kRegs[] = {
              {"volt_mv", 0x08, false}, {"curr_ma", 0x0C, true},  {"avg_ma", 0x14, true},   {"rm_mah", 0x10, false},
              {"fcc_mah", 0x12, false}, {"dc_mah", 0x3C, false},  {"soc_pct", 0x2C, false}, {"soh_pct", 0x2E, false},
              {"chgv_mv", 0x30, false}, {"chgi_ma", 0x32, false}, {"temp_dk", 0x06, false},
          };
          char line[320];
          size_t pos = 0;
          pos += static_cast<size_t>(snprintf(line + pos, sizeof(line) - pos, "BATT_GAUGE:"));
          for (const GaugeReg& r : kRegs) {
            uint16_t raw = 0;
            if (!powerbus::read16(g.gaugeAddr, r.reg, raw)) {
              pos += static_cast<size_t>(snprintf(line + pos, sizeof(line) - pos, "%s=? ", r.name));
            } else if (r.isSigned) {
              pos += static_cast<size_t>(snprintf(line + pos, sizeof(line) - pos, "%s=%d ", r.name,
                                                  static_cast<int>(static_cast<int16_t>(raw))));
            } else {
              pos += static_cast<size_t>(
                  snprintf(line + pos, sizeof(line) - pos, "%s=%u ", r.name, static_cast<unsigned>(raw)));
            }
          }
          uint16_t battStat = 0, opStat = 0;
          const bool statOk = powerbus::read16(g.gaugeAddr, 0x0A, battStat);
          const bool opOk = powerbus::read16(g.gaugeAddr, 0x3A, opStat);
          // Spelled out rather than left to the reader of a hex word, because
          // these three are what a reading is judged on and SLUUBD4A 2.7 splits
          // them across both bytes: FC is high-byte bit 1, TCA low-byte bit 6,
          // DSG low-byte bit 0.
          if (statOk) {
            pos += static_cast<size_t>(
                snprintf(line + pos, sizeof(line) - pos, "battstat=0x%04X fc=%u tca=%u dsg=%u ",
                         static_cast<unsigned>(battStat), static_cast<unsigned>((battStat >> 9) & 1),
                         static_cast<unsigned>((battStat >> 6) & 1), static_cast<unsigned>(battStat & 1)));
          } else {
            pos += static_cast<size_t>(snprintf(line + pos, sizeof(line) - pos, "battstat=? "));
          }
          if (opOk) {
            snprintf(line + pos, sizeof(line) - pos, "opstat=0x%04X sec=%u", static_cast<unsigned>(opStat),
                     static_cast<unsigned>((opStat >> 1) & 0x03));
          } else {
            snprintf(line + pos, sizeof(line) - pos, "opstat=?");
          }
          logSerial.printf("%s\n", line);
#endif  // ENABLE_GAUGE_CMD
        } else if (battArg == "SCAN") {
          // Whether a charger IC sits on the gauge bus at all is unknown for X3
          // (BoardConfig.h: chargerAddr=0, unlike the T5 S3 Pro's BQ25896 or the
          // X4 Pro's none). A full sweep answers it without opening the device --
          // the same bus the gauge already uses, just every address instead of one.
          powerbus::begin();
          TwoWire& w = powerbus::wire();
          char found[3 * 128 + 1];
          size_t pos = 0;
          found[0] = '\0';
          for (uint8_t addr = 1; addr < 127; ++addr) {
            w.beginTransmission(addr);
            if (w.endTransmission(true) == 0) {
              pos += static_cast<size_t>(snprintf(found + pos, sizeof(found) - pos, "%02X ", addr));
            }
          }
          logSerial.printf("BATT_SCAN:%s\n", found);
        } else if (battArg.startsWith("PROBE")) {
          // BATT_SCAN's ACK-only sweep cannot tell a real chip from a
          // reserved-address bus quirk (0x78-0x7F, UM10204 s3.1.11): a real
          // register set answers a readable, non-uniform pattern; a bus
          // artifact answers all-NACK or a flat repeat. Sixteen registers,
          // read-only -- no write reaches an unidentified chip.
          String addrArg = battArg.substring(5);
          addrArg.trim();
          const long addr = strtol(addrArg.c_str(), nullptr, 0);
          if (addrArg.length() == 0 || addr <= 0 || addr > 0x7F) {
            logSerial.printf("BATT_ERR:probe addr\n");
          } else {
            powerbus::begin();
            char hex[16 * 3 + 1];
            size_t pos = 0;
            hex[0] = '\0';
            uint8_t okCount = 0;
            for (uint8_t reg = 0; reg < 16; ++reg) {
              uint8_t val = 0;
              if (powerbus::read8(static_cast<uint8_t>(addr), reg, val)) {
                ++okCount;
                pos += static_cast<size_t>(snprintf(hex + pos, sizeof(hex) - pos, "%02X ", static_cast<unsigned>(val)));
              } else {
                pos += static_cast<size_t>(snprintf(hex + pos, sizeof(hex) - pos, "?? "));
              }
            }
            logSerial.printf("BATT_PROBE:addr=0x%02lX ok=%u/16 regs=%s\n", addr, static_cast<unsigned>(okCount), hex);
          }
        } else if (battArg.startsWith("DM")) {
          String addrArg = battArg.substring(2);
          addrArg.trim();
          const long addr = strtol(addrArg.c_str(), nullptr, 0);
          if (addrArg.length() == 0 || addr <= 0 || addr > 0xFFFF) {
            logSerial.printf("BATT_ERR:dm addr\n");
          } else {
            powerbus::begin();
            TwoWire& w = powerbus::wire();
            // ManufacturerAccessControl is 0x3E/0x3F and takes the data-memory
            // address little-endian: for 0x929F the TRM's own worked example
            // writes 0x9F to 0x3E and 0x92 to 0x3F (SLUUBD4A, "Accessing the
            // Data Memory", step 5-6). One transaction, because the pair is
            // what arms the block transfer.
            w.beginTransmission(g.gaugeAddr);
            w.write(0x3E);
            w.write(static_cast<uint8_t>(addr & 0xFF));
            w.write(static_cast<uint8_t>((addr >> 8) & 0xFF));
            const bool armed = w.endTransmission(true) == 0;
            delay(15);  // the block transfer is not instant; the TRM polls, this waits past it

            // **One incremental read from 0x3E, not 36 single-register reads.**
            // The first version here read each address on its own and got the
            // same 20 bytes back for three different data-memory addresses,
            // echo and checksum both wrong: a block transfer that is re-armed
            // by every fresh addressed read never delivers the block. The TRM
            // says to read it in one go -- "read the response using an
            // incremental read. To the device address 0xAB, starting at command
            // 0x3E" (SLUUBD4A 2.2). 0x3E..0x61 is contiguous: two address
            // bytes, 32 data bytes, then MACDataSum() and MACDataLen().
            uint8_t echo[2] = {0, 0};
            uint8_t block[32] = {0};
            uint8_t sum = 0, len = 0;
            uint8_t mac[36] = {0};
            bool ok = armed;
            if (ok) {
              w.beginTransmission(g.gaugeAddr);
              w.write(0x3E);
              ok = w.endTransmission(false) == 0;
            }
            if (ok) {
              ok = w.requestFrom(g.gaugeAddr, static_cast<uint8_t>(sizeof(mac)), static_cast<uint8_t>(true)) ==
                   static_cast<int>(sizeof(mac));
            }
            if (ok) {
              for (size_t i = 0; i < sizeof(mac); ++i) mac[i] = w.read();
              echo[0] = mac[0];
              echo[1] = mac[1];
              memcpy(block, mac + 2, sizeof(block));
              sum = mac[34];
              len = mac[35];
            }
            // The gauge's security state, in the same reply. A SEALED gauge
            // answers a data-memory read with something rather than an error,
            // so without this a refused read and a real value are the same
            // bytes. SEC[1:0] is OperationStatus() bits 2:1 (SLUUBD4A 2.27):
            // 11 sealed, 10 unsealed, 01 full access.
            uint16_t opStatus = 0;
            const bool opOk = powerbus::read16(g.gaugeAddr, 0x3A, opStatus);
            if (!ok) {
              logSerial.printf("BATT_ERR:dm i2c\n");
            } else {
              // MACDataLen counts the two address bytes, the data, and the
              // length and checksum bytes themselves -- the TRM's 32-byte
              // example writes 0x24 (36). So the data is len - 4 bytes, and the
              // checksum is 255 minus the 8-bit sum of address plus that data.
              const int dataLen = static_cast<int>(len) - 4;
              const bool lenSane = dataLen > 0 && dataLen <= static_cast<int>(sizeof(block));
              uint8_t calc = static_cast<uint8_t>(echo[0] + echo[1]);
              for (int i = 0; lenSane && i < dataLen; ++i) calc = static_cast<uint8_t>(calc + block[i]);
              calc = static_cast<uint8_t>(255 - calc);
              const bool echoOk =
                  echo[0] == static_cast<uint8_t>(addr & 0xFF) && echo[1] == static_cast<uint8_t>((addr >> 8) & 0xFF);
              const bool sumOk = lenSane && calc == sum && echoOk;

              char hex[sizeof(block) * 3 + 1];
              size_t pos = 0;
              const int printLen = lenSane ? dataLen : static_cast<int>(sizeof(block));
              for (int i = 0; i < printLen; ++i) {
                pos += static_cast<size_t>(
                    snprintf(hex + pos, sizeof(hex) - pos, "%02X ", static_cast<unsigned>(block[i])));
              }
              // Both readings of the first bytes, because the data type is the
              // parameter's, not the block's: Deadband is U1 and Operation
              // Config A is H2, and a reply that picked one would be wrong for
              // the other. Big-endian for the 16-bit form: the TRM's own
              // Design Capacity example reads the MSB at 0x40.
              char secText[8] = "?";
              if (opOk) snprintf(secText, sizeof(secText), "%u", static_cast<unsigned>((opStatus >> 1) & 0x03));
              logSerial.printf(
                  "BATT_DM:addr=0x%04lX len=%u sum=%s echo=%s sec=%s opstat=0x%04X u8=%u u16=0x%04X data=%s\n", addr,
                  static_cast<unsigned>(len), sumOk ? "ok" : "bad", echoOk ? "ok" : "bad", secText,
                  static_cast<unsigned>(opStatus), static_cast<unsigned>(block[0]),
                  static_cast<unsigned>((block[0] << 8) | block[1]), hex);
            }
          }
        } else {
          powerbus::begin();

          uint16_t mv = 0, pct = 0, rawCurrent = 0;
          uint8_t chargerStatus = 0;
          const bool mvOk = powerbus::read16(g.gaugeAddr, 0x08, mv);
          const bool pctOk = powerbus::read16(g.gaugeAddr, 0x2C, pct);
          const bool currOk = powerbus::read16(g.gaugeAddr, 0x0C, rawCurrent);
          const bool chgOk = g.chargerAddr != 0 && powerbus::read8(g.chargerAddr, 0x0B, chargerStatus);

          char mvText[12] = "?";
          char pctText[12] = "?";
          char currText[12] = "?";
          char chgText[12] = "?";
          if (mvOk) snprintf(mvText, sizeof(mvText), "%u", static_cast<unsigned>(mv));
          if (pctOk) snprintf(pctText, sizeof(pctText), "%u", static_cast<unsigned>(pct));
          if (currOk) snprintf(currText, sizeof(currText), "%d", static_cast<int>(static_cast<int16_t>(rawCurrent)));
          if (chgOk) snprintf(chgText, sizeof(chgText), "%u", static_cast<unsigned>((chargerStatus >> 3) & 0x03));

          // Temperature() beside InternalTemperature(), BQ27220 only. Equal
          // means Operation Config A [TEMPS] is clear and power.csv's
          // gauge_temp_c is the gauge's own die; apart means a thermistor is
          // selected (SLUUBD4A Table 2-5). Which it is depends on what each
          // board's data memory holds -- LilyGo's factory image writes a whole
          // table -- so it is read off the board, not assumed (T-2147).
          char tempText[8] = "?";
          char intTempText[8] = "?";
          if (g.gaugeType == BoardConfig::GaugeType::Bq27220) {
            uint16_t rawTemp = 0, rawIntTemp = 0;
            // An implausible word stays "?", not the empty field power.csv
            // writes: an empty token would read as a malformed reply here.
            if (powerbus::read16(g.gaugeAddr, 0x06, rawTemp)) {
              const int16_t t = tempreading::bq27220DeciKToDeciC(rawTemp);
              if (t != tempreading::kNone) tempreading::formatDeciC(t, tempText, sizeof(tempText));
            }
            if (powerbus::read16(g.gaugeAddr, 0x28, rawIntTemp)) {
              const int16_t t = tempreading::bq27220DeciKToDeciC(rawIntTemp);
              if (t != tempreading::kNone) tempreading::formatDeciC(t, intTempText, sizeof(intTempText));
            }
          }
          logSerial.printf("BATT:mv=%s pct=%s curr_ma=%s chg=%s gauge=0x%02X charger=0x%02X temp_c=%s int_temp_c=%s\n",
                           mvText, pctText, currText, chgText, static_cast<unsigned>(g.gaugeAddr),
                           static_cast<unsigned>(g.chargerAddr), tempText, intTempText);
        }
#endif
#ifdef ENABLE_CHARGE_CMD
      } else if (cmd == "CHARGE" || cmd.startsWith("CHARGE ")) {
        // Switch the BQ25896's charging off from the host, and read back what
        // the datasheet leaves open. T-251.
        //
        // **Why a bench needs this.** A USB inline meter on VBUS reads the board
        // *plus* whatever the charger is doing, so no VBUS number is board draw
        // while a cell charges behind it. SLUSC76C p.18 says charging off opens
        // the BATFET on its own ("If battery charging is disabled, BATFET turns
        // off"), which takes the cell out of the path with no device opened and
        // no bare board -- the only measurement route this project's hardware
        // policy allows. Every per-refresh and per-state number T-275 and T-594
        // owe starts here.
        //
        // **The 40 s trap, and why the order below is not cosmetic.** The chip
        // is in default mode until the first write; that write puts it in host
        // mode and starts the I2C watchdog. On expiry it restores defaults --
        // and CHG_CONFIG is not on the exception list, so charging switches
        // itself back on 40 seconds into a measurement while the run says it is
        // off (SLUSC76C p.31). So OFF disables the watchdog *first* and only
        // then clears CHG_CONFIG. ON puts charging back and leaves the watchdog
        // alone -- see the ON branch for why re-arming it is not a restore.
        //
        //   CMD:CHARGE            ->  CHARGE:chg=1 wd_s=40 batfet_dis=0 vbus_stat=1 chrg_stat=2 pg=1 wd_fault=0
        //   curr_ma=214 CMD:CHARGE OFF        ->  CHARGE_OK:off wd_s=0 ... (then the status line) CMD:CHARGE ON ->
        //   CHARGE_OK:on wd_s=40 ... CMD:CHARGE WD 0|40|80|160 CMD:CHARGE BATFET <dwell_ms> CMD:CHARGE ADC        ->
        //   CHARGE_ADC:vbat_mv=3912 sys_mv=4032 vbus_mv=5000 ichg_ma=0 CMD:CHARGE REG        ->  CHARGE_REG:00=3a
        //   01=... 14=x
        //
        // **There is no register-write subcommand and there will not be one.**
        // See the bq25896 namespace above: four named bits are reachable, the
        // "never write these" ones are not reachable at all.
        //
        // Devel-only, t5s3pro only, and this one is not merely a UI-less
        // command: it can leave a rider's device not charging. Both command
        // channels are unauthenticated (parent docs/TODO.md, T-222), so in a
        // release build this would hand anyone in BLE range a way to flatten the
        // device silently.
        String rest = cmd.length() > 6 ? cmd.substring(7) : String("");
        rest.trim();
        rest.toUpperCase();

        const uint8_t chargerAddr = bq25896::address();
        if (chargerAddr == 0) {
          logSerial.printf("CHARGE_ERR:no charger on this board\n");
        } else {
          powerbus::begin();

          // One status line, read fresh every time it is printed. Everything in
          // it comes off the chip, never off what a command just wrote.
          auto printStatus = [&]() {
            uint8_t reg03 = 0, reg07 = 0, reg09 = 0, reg0b = 0, reg0c = 0;
            const bool ok03 = powerbus::read8(chargerAddr, bq25896::kRegChargeCtrl, reg03);
            const bool ok07 = powerbus::read8(chargerAddr, bq25896::kRegWatchdog, reg07);
            const bool ok09 = powerbus::read8(chargerAddr, bq25896::kRegBatfet, reg09);
            const bool ok0b = powerbus::read8(chargerAddr, bq25896::kRegStatus, reg0b);
            const bool ok0c = powerbus::read8(chargerAddr, bq25896::kRegFault, reg0c);
            if (!ok03 || !ok07 || !ok09 || !ok0b || !ok0c) {
              logSerial.printf("CHARGE_ERR:i2c\n");
              return;
            }
            // The gauge's own current, in the same line and at the same instant
            // as the charger state: with charging off it is the check that the
            // BATFET really opened (it should fall to ~0), and it is the number
            // a meter reading is compared against. Signed, positive into the
            // cell. Its own floor is a lie below 5 mA -- see CMD:BATT DM.
            uint16_t rawCurrent = 0;
            const bool currOk = BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0 &&
                                powerbus::read16(BoardConfig::ACTIVE.batteryGauge.gaugeAddr, 0x0C, rawCurrent);
            char currText[12] = "?";
            if (currOk) snprintf(currText, sizeof(currText), "%d", static_cast<int>(static_cast<int16_t>(rawCurrent)));
            logSerial.printf(
                "CHARGE:chg=%u wd_s=%u batfet_dis=%u vbus_stat=%u chrg_stat=%u pg=%u wd_fault=%u curr_ma=%s\n",
                static_cast<unsigned>((reg03 >> 4) & 0x01), static_cast<unsigned>(bq25896::watchdogSeconds(reg07)),
                static_cast<unsigned>((reg09 >> 5) & 0x01), static_cast<unsigned>((reg0b >> 5) & 0x07),
                static_cast<unsigned>((reg0b >> 3) & 0x03), static_cast<unsigned>((reg0b >> 2) & 0x01),
                static_cast<unsigned>((reg0c >> 7) & 0x01), currText);
          };

          if (rest.isEmpty()) {
            printStatus();
          } else if (rest == "OFF") {
            // Watchdog first. The other order works for 40 seconds and then
            // silently stops being true.
            if (!bq25896::updateBits(bq25896::kRegWatchdog, 0x30, 0x00)) {
              logSerial.printf("CHARGE_ERR:watchdog write\n");
            } else if (!bq25896::updateBits(bq25896::kRegChargeCtrl, 0x10, 0x00)) {
              logSerial.printf("CHARGE_ERR:chg_config write\n");
            } else {
              logSerial.printf("CHARGE_OK:off\n");
              printStatus();
            }
          } else if (rest == "ON") {
            // Charging back on, and **the watchdog is deliberately left where
            // it is.** The first version put it back to the chip's 40 s reset
            // default, on the theory that the board should leave the bench in
            // stock behaviour. On this board that is backwards: the watchdog was
            // already disabled when the first bench run read it (2026-09-12,
            // REG07 = 0x8D), because LilyGo's factory firmware disables it and
            // the charger keeps its registers across an ESP32 reflash. So the
            // chip's default is not this board's as-found state, and "restoring"
            // it would arm a timer whose expiry resets every non-excepted
            // register -- SYS_MIN among them, which the vendor set to 3.3 V and
            // the default would put back to 3.5 V. CMD:CHARGE WD 40 is there for
            // whoever actually wants the timer.
            if (!bq25896::updateBits(bq25896::kRegChargeCtrl, 0x10, 0x10)) {
              logSerial.printf("CHARGE_ERR:chg_config write\n");
            } else {
              logSerial.printf("CHARGE_OK:on\n");
              printStatus();
            }
          } else if (rest.startsWith("WD")) {
            String arg = rest.substring(2);
            arg.trim();
            uint8_t bits = 0;
            if (!bq25896::watchdogBitsFromSeconds(arg.toInt(), bits)) {
              logSerial.printf("CHARGE_ERR:wd:0,40,80,160\n");
            } else if (!bq25896::updateBits(bq25896::kRegWatchdog, 0x30, static_cast<uint8_t>(bits << 4))) {
              logSerial.printf("CHARGE_ERR:watchdog write\n");
            } else {
              logSerial.printf("CHARGE_OK:wd\n");
              printStatus();
            }
          } else if (rest.startsWith("BATFET")) {
            // The open question this task exists to answer: **is BATFET_DIS
            // honoured at all while VBUS is present?** The datasheet never says.
            // It specs VSYS for the BATFET-disabled case (p.8), which only means
            // anything with the converter running from VBUS -- but "plug in
            // adapter" is listed as an *exit* event from ship mode, and whether
            // an already-present adapter counts is unstated. The two TI E2E
            // threads on exactly this are behind a bot wall.
            //
            // **A pulse, never a latch.** The bit is set, read back, held for a
            // dwell, then cleared in the same command. Two reasons it cannot be
            // left set: BATFET_DIS survives a watchdog expiry (it is on p.31's
            // exception list, unlike CHG_CONFIG), and if the USB cable comes out
            // while it is set the board is in ship mode -- SYS at zero, I2C
            // dead, and only the S4 button or an adapter returns it. A bench
            // command that can park the board there is a command that will.
            //
            //   CMD:CHARGE BATFET 2000
            //     -> CHARGE_BATFET:set=1 alive=1 curr_before=214 curr_during=0 curr_after=213 cleared=1 dwell_ms=2000
            //
            // `set` is the bit read back after the write: 0 means the chip
            // refused it with VBUS present, which is itself the answer. `alive`
            // is trivially 1 in any reply that arrives -- a board that stopped
            // cannot print -- and it is in the line so a run's log carries the
            // evidence rather than its absence.
            String arg = rest.substring(6);
            arg.trim();
            const long dwellMs = arg.length() == 0 ? 2000 : arg.toInt();
            uint8_t reg0b = 0;
            if (dwellMs < 0 || dwellMs > 10000) {
              logSerial.printf("CHARGE_ERR:dwell:0-10000\n");
            } else if (!powerbus::read8(chargerAddr, bq25896::kRegStatus, reg0b)) {
              logSerial.printf("CHARGE_ERR:i2c\n");
            } else if (!bq25896::vbusPresent(reg0b)) {
              // Refused, not warned. With no input source this write is ship
              // mode and the board does not come back without a thumb.
              logSerial.printf("CHARGE_ERR:no vbus, batfet refused\n");
            } else {
              const uint8_t gaugeAddr = BoardConfig::ACTIVE.batteryGauge.gaugeAddr;
              auto gaugeCurrent = [&](char* out, size_t outSize) {
                uint16_t raw = 0;
                if (gaugeAddr != 0 && powerbus::read16(gaugeAddr, 0x0C, raw)) {
                  snprintf(out, outSize, "%d", static_cast<int>(static_cast<int16_t>(raw)));
                } else {
                  snprintf(out, outSize, "?");
                }
              };
              char before[12], during[12], after[12];
              gaugeCurrent(before, sizeof(before));

              const bool wrote = bq25896::updateBits(bq25896::kRegBatfet, 0x20, 0x20);
              uint8_t reg09 = 0;
              const bool readBack = powerbus::read8(chargerAddr, bq25896::kRegBatfet, reg09);
              const unsigned setBit = (readBack && ((reg09 >> 5) & 0x01)) ? 1u : 0u;

              // The gauge updates Current() once a second, so a dwell under
              // ~1.5 s reads a value from before the bit landed. Sampled at the
              // end of the dwell for that reason, not at the start.
              delay(static_cast<uint32_t>(dwellMs));
              gaugeCurrent(during, sizeof(during));

              const bool cleared = bq25896::updateBits(bq25896::kRegBatfet, 0x20, 0x00);
              delay(50);
              gaugeCurrent(after, sizeof(after));
              if (!cleared) {
                // Loud, because this is the one failure that leaves the board in
                // a state a cable pull turns into ship mode.
                LOG_ERR("CHARGE", "BATFET_DIS could not be cleared -- do not unplug USB");
              }
              logSerial.printf(
                  "CHARGE_BATFET:set=%u alive=1 curr_before=%s curr_during=%s curr_after=%s cleared=%u dwell_ms=%ld\n",
                  setBit, before, during, after, cleared ? 1u : 0u, dwellMs);
              if (!wrote && setBit == 0) {
                // updateBits() verifies its own readback, so a failed write and
                // a refused bit look the same from here. Say so rather than
                // letting a run record "refused" for an I2C error.
                logSerial.printf("CHARGE_NOTE:write not verified, i2c error and a refusal are indistinguishable\n");
              }
              printStatus();
            }
          } else if (rest == "ADC") {
            // The voltage side of the power balance, off the charger's own ADC:
            // SYSV to 20 mV and VBUSV to 100 mV mean V_sys never has to be
            // assumed when converting a VBUS reading to board draw.
            //
            // One-shot, not the 1 s continuous mode, and switched off again by
            // the chip itself: "When battery monitor is active, the REGN power
            // is enabled and can increase device quiescent current" (SLUSC76C
            // p.24). Leaving it running changes the thing being measured.
            //
            // REG12 (ICHGR) is charge current into the cell, 50 mA per step, and
            // it reads 0 in DISABLE CHARGE mode (Table 4, p.25) -- so it is *not*
            // a board-current register and nothing here should be read as one.
            // There is no VBUS-current and no SYS-current register on this chip.
            //
            // **This board is already converting when the command arrives.**
            // REG02 read 0x51 on the first bench run, 2026-09-12: CONV_RATE
            // (bit 6) is 1, so the chip is in 1 s continuous mode and
            // CONV_START is read-only ("This bit is read-only when CONV_RATE =
            // 1", Table 8). The first version here wrote CONV_START anyway,
            // verified the readback and reported CHARGE_ERR:adc start on a chip
            // that was working perfectly. Nobody set that bit from our firmware
            // -- the charger keeps its registers across an ESP32 reflash, and
            // LilyGo's factory build configures it (SYS_MIN and the watchdog are
            // off their reset values too). So: start a one-shot only when the
            // chip is not already running one.
            uint8_t reg02 = 0;
            bool started = powerbus::read8(chargerAddr, bq25896::kRegAdcCtrl, reg02);
            const bool continuous = started && (reg02 & 0x40) != 0;
            if (started && !continuous) started = bq25896::updateBits(bq25896::kRegAdcCtrl, 0x80, 0x80);
            if (!started) {
              logSerial.printf("CHARGE_ERR:adc start\n");
            } else {
              // CONV_START stays high for the conversion; tCONV is 8 ms min and
              // 1000 ms max (p.12), so the poll gets a little past the max. In
              // continuous mode there is nothing to wait for: a sample is at
              // most a second old already.
              const unsigned long deadline = millis() + 1200;
              bool done = continuous;
              while (!done && millis() < deadline) {
                delay(10);
                if (!powerbus::read8(chargerAddr, bq25896::kRegAdcCtrl, reg02)) break;
                if ((reg02 & 0x80) == 0) {
                  done = true;
                  break;
                }
              }
              uint8_t batv = 0, sysv = 0, vbusv = 0, ichg = 0;
              const bool ok = powerbus::read8(chargerAddr, bq25896::kRegBatV, batv) &&
                              powerbus::read8(chargerAddr, bq25896::kRegSysV, sysv) &&
                              powerbus::read8(chargerAddr, bq25896::kRegVbusV, vbusv) &&
                              powerbus::read8(chargerAddr, bq25896::kRegIchg, ichg);
              if (!ok) {
                logSerial.printf("CHARGE_ERR:adc read\n");
              } else {
                // Offsets and LSBs from tables 20-24, pp. 45-47. VBUSV reads 0
                // when no input is attached, which is a real 0 rather than a
                // failed read -- the status line's vbus_stat says which.
                logSerial.printf("CHARGE_ADC:vbat_mv=%u sys_mv=%u vbus_mv=%u ichg_ma=%u done=%u cont=%u\n",
                                 static_cast<unsigned>(2304 + (batv & 0x7F) * 20),
                                 static_cast<unsigned>(2304 + (sysv & 0x7F) * 20),
                                 static_cast<unsigned>((vbusv & 0x7F) == 0 ? 0 : 2600 + (vbusv & 0x7F) * 100),
                                 static_cast<unsigned>((ichg & 0x7F) * 50), done ? 1u : 0u, continuous ? 1u : 0u);
              }
            }
          } else if (rest == "REG") {
            // The whole map, read-only, one line. A bench run that reports a
            // number should be able to show the register state it was taken in,
            // and a hand-typed subcommand cannot be trusted to have landed.
            char line[3 * 21 + 1];
            size_t pos = 0;
            bool ok = true;
            for (uint8_t reg = 0x00; reg <= bq25896::kRegPart; ++reg) {
              uint8_t value = 0;
              if (!powerbus::read8(chargerAddr, reg, value)) {
                ok = false;
                break;
              }
              pos +=
                  static_cast<size_t>(snprintf(line + pos, sizeof(line) - pos, "%02X ", static_cast<unsigned>(value)));
            }
            if (!ok) {
              logSerial.printf("CHARGE_ERR:i2c\n");
            } else {
              logSerial.printf("CHARGE_REG:%s\n", line);
            }
          } else {
            logSerial.printf("CHARGE_ERR:unknown:OFF,ON,WD,BATFET,ADC,REG\n");
          }
        }
#endif  // ENABLE_CHARGE_CMD
#ifdef ENABLE_BLE_CMD
      } else if (cmd == "BLE" || cmd.startsWith("BLE ")) {
        // Bring the BLE peripheral up and down from the console, so its power
        // cost can be measured as a difference between two otherwise identical
        // states.
        //
        // **Why it exists.** Until this, BLE came up only as a side effect of
        // entering the map or the sync screen (MapActivity::onEnter() ->
        // BlePositionServer::begin()). So the only measurable pair was "home
        // screen" against "map with BLE", and the difference between those two
        // is tiles, a renderer and a panel refresh as much as it is a radio.
        // That is not a measurement of BLE. With CMD:CHARGE taking the charger
        // out of the reading (docs/charge-control.md), a radio that toggles on
        // its own is the last piece the bench needs.
        //
        //   CMD:BLE       ->  BLE:running=0
        //   CMD:BLE ON    ->  BLE_OK:on running=1
        //   CMD:BLE OFF   ->  BLE_OK:off running=0
        //
        // **Use it on the home screen, not on the map.** Nothing here asks who
        // owns the radio, because nothing can: `begin()` is idempotent and
        // `end()` is unconditional, so an OFF issued while the map is open
        // takes the map's own channel down without detaching its receiver
        // (`end()` logs `transfer hooks still set`). In Follow the map's loop
        // starts the radio again on the next tick and re-attaches (T-2111), so
        // the OFF does not even hold there -- except mid-transfer, where the
        // abandoned transfer lingers until the phone's next begin frame
        // (docs/transfer-receiver-threading.md). The bench measures a screen that is not
        // driving the radio anyway -- that is the whole point of toggling it by
        // hand.
        //
        // Devel-only, same reason as CMD:CHARGE rather than the weaker one: ON
        // starts an unauthenticated command channel (T-222 in the parent repo's
        // docs/TODO.md) on a device whose screen gives no sign of it.
        String rest = cmd.length() > 3 ? cmd.substring(4) : String("");
        rest.trim();
        rest.toUpperCase();
        auto& ble = freeink::BlePositionServer::getInstance();
        if (rest.isEmpty()) {
          logSerial.printf("BLE:running=%u\n", ble.isRunning() ? 1u : 0u);
        } else if (rest == "ON") {
          // powerManager.setPowerSaving(false) already ran for every CMD: above,
          // and it is load-bearing here: NimBLEDevice::init() hangs solid if it
          // is entered while the CPU is still in power-saving mode after idle
          // (docs/power-management.md). Same reason CMD:GOTO_MAP does it.
          const bool ok = ble.begin();
          if (!ok) {
            logSerial.printf("BLE_ERR:begin\n");
          } else {
            logSerial.printf("BLE_OK:on running=%u\n", ble.isRunning() ? 1u : 0u);
          }
        } else if (rest == "OFF") {
          ble.end();
          logSerial.printf("BLE_OK:off running=%u\n", ble.isRunning() ? 1u : 0u);
        } else {
          logSerial.printf("BLE_ERR:unknown:ON,OFF\n");
        }
#endif  // ENABLE_BLE_CMD
#ifdef ENABLE_SDBUS_CMD
      } else if (cmd == "SDBUS" || cmd.startsWith("SDBUS ")) {
        // Bench instrument for BUG-037: toggle the three things
        // t5s3DeselectLoraRadio() does, plus the two it deliberately no longer does,
        // a CRC after each. It exists because the fix writes all three at once
        // and the hardware runs never separated them.
        //
        //   CMD:SDBUS               ->  SDBUS:cs=1 rst=0 rail=0
        //   CMD:SDBUS CS 0|1        ->  same reply, after the write
        //   CMD:SDBUS RST 0|1
        //   CMD:SDBUS RAIL 0|1
        //   CMD:SDBUS READ <path>   ->  SDBUS_READ:<path> bytes=<n> crc32=<hex> ms=<n>
        //
        // `cs` is the radio's chip select (GPIO46): 1 means deselected, which is
        // what the fix sets. `rst` is LORA_RST (GPIO1): 0 holds the radio in
        // reset. `rail` is the expander pin that powers the GNSS receiver and
        // the radio together. All three are reported as read back from the pin,
        // not from what we last wrote.
        //
        // **Read-only on purpose.** No write, no mkdir, no settings save. With
        // the bus deliberately broken a write allocates from a misread FAT and
        // can land anywhere, and that already happened once on this card
        // (parent docs/BUGS.md, BUG-037, the two fsck fragments). The question
        // this answers -- does the card come back -- a read answers.
        //
        // **What a run cannot rule out:** SdFat caches directory and FAT blocks,
        // so a read that follows a successful one is not entirely off the card.
        // Prefer a file big enough to force data blocks, and treat a *failure*
        // as the strong signal rather than a success.
        //
        // Devel-only, and t5s3pro only, for two reasons rather than one:
        // `RAIL 1` powers a radio, and leaving `CS 0` behind breaks the card
        // until something puts it back. Neither belongs in a build a stranger
        // flashes.
        String rest = cmd.substring(5);
        rest.trim();

        auto reportState = [&]() {
          bool railHigh = false;
          const bool railOk =
              BoardT5S3::pca9535Present() && BoardT5S3::readPca9535Pin(PCA9535_IO00_LORA_GPS_EN, &railHigh);
          char railText[4] = "?";
          if (railOk) snprintf(railText, sizeof(railText), "%d", railHigh ? 1 : 0);
          logSerial.printf("SDBUS:cs=%d rst=%d rail=%s\n", digitalRead(T5S3_LORA_CS) ? 1 : 0,
                           digitalRead(T5S3_LORA_RST) ? 1 : 0, railText);
        };

        if (rest.isEmpty()) {
          reportState();
        } else if (rest.startsWith("READ ")) {
          String path = rest.substring(5);
          path.trim();
          if (path.isEmpty()) {
            logSerial.printf("SDBUS_READ_ERR:no path\n");
          } else {
            HalFile f;
            if (!Storage.openFileForRead("SDBUS", path, f)) {
              logSerial.printf("SDBUS_READ_ERR:%s open failed\n", path.c_str());
            } else {
              // 512 to match the card's own block size, so a chunk boundary
              // never straddles two blocks and the byte count is what the bus
              // actually delivered.
              uint8_t buf[512];
              uint32_t crc = 0;
              size_t total = 0;
              const unsigned long t0 = millis();
              int n = 0;
              while ((n = f.read(buf, sizeof(buf))) > 0) {
                crc = esp_rom_crc32_le(crc, buf, static_cast<uint32_t>(n));
                total += static_cast<size_t>(n);
              }
              const unsigned long ms = millis() - t0;
              f.close();
              // A negative read is a bus failure mid-file and must not look like
              // a short file: the count and the CRC are both meaningless then.
              if (n < 0) {
                logSerial.printf("SDBUS_READ_ERR:%s read failed after %u bytes\n", path.c_str(),
                                 static_cast<unsigned>(total));
              } else {
                logSerial.printf("SDBUS_READ:%s bytes=%u crc32=%08lx ms=%lu\n", path.c_str(),
                                 static_cast<unsigned>(total), static_cast<unsigned long>(crc), ms);
              }
            }
          }
        } else {
          const int sp = rest.lastIndexOf(' ');
          const String what = (sp < 0) ? rest : rest.substring(0, sp);
          const String valText = (sp < 0) ? String() : rest.substring(sp + 1);
          if (valText != "0" && valText != "1") {
            logSerial.printf("SDBUS_ERR:want 0 or 1\n");
          } else {
            const bool high = (valText == "1");

            // The radio's own pins, driven behind its back. Under the chip
            // mutex because the service task can be mid-SPI on another core
            // since 2026-09-16 -- before that both instruments shared the loop
            // task and could not interleave. It does not make the two
            // commands compatible (resetting a live radio is still resetting a
            // live radio), it makes them not collide mid-transaction.
#ifdef FREEINK_CAP_LORA
            LoraLock sdbusRadioLock;
#endif
            if (what == "CS") {
              pinMode(T5S3_LORA_CS, OUTPUT);
              digitalWrite(T5S3_LORA_CS, high ? HIGH : LOW);
              reportState();
            } else if (what == "RST") {
              pinMode(T5S3_LORA_RST, OUTPUT);
              digitalWrite(T5S3_LORA_RST, high ? HIGH : LOW);
              reportState();
            } else if (what == "RAIL") {
              if (!BoardT5S3::pca9535Present()) {
                BoardT5S3::beginI2C();
              }
              if (!BoardT5S3::pca9535Present()) {
                logSerial.printf("SDBUS_ERR:PCA9535 silent\n");
              } else {
                // Level before direction, the same order disableGpsLora()
                // and disableGpsLora() use: switching to output first would
                // drive whatever the output register happens to hold.
                const bool wroteLevel = BoardT5S3::writePca9535Pin(PCA9535_IO00_LORA_GPS_EN, high);
                const bool wroteDir = BoardT5S3::setPca9535PinMode(PCA9535_IO00_LORA_GPS_EN, OUTPUT);
                if (!wroteLevel || !wroteDir) logSerial.printf("SDBUS_ERR:rail write failed\n");
                // The rail needs a moment before the parts on it settle, and
                // this is a hand-driven bench command, so it can afford to wait.
                delay(50);
                reportState();
              }
            } else {
              logSerial.printf("SDBUS_ERR:want CS, RST, RAIL or READ\n");
            }
          }
        }
#endif
      }
    }
  }

  // Two deadlines, not one. They used to be the same variable, which meant an
  // activity could not ask to stay awake without also pinning the CPU at
  // 160 MHz -- and the map screen asks to stay awake for the whole ride. Run 2
  // measured what that costs: 160 MHz for all but 0.02 % of a 13 h day, with
  // the loop doing real work a few percent of the time (docs/power-plan.md).
  //
  // Real user input still resets both, so nothing about pressing a button
  // changed.
  static unsigned long lastActivityTime = millis();   // -> auto-sleep timeout
  static unsigned long lastFullClockTime = millis();  // -> CPU throttle
  // Touch counts as activity only while touch is allowed to do anything. With
  // it switched off the glass is dead input, so a pocket or a palm on it must
  // not hold the device awake.
  // The capacitive home key is neither a button nor a coordinate frame, so
  // neither of the two tests below sees it: wasAnyPressed/Released read the
  // button bitmask and wasTouchActivity() reads contact frames. A rider who
  // drove the device from that key alone was therefore slept on schedule and
  // spent the whole time on the throttled 50 ms loop, which also stretched the
  // key's own gesture timing.
  const bool homeKeyActivity = gpio.wasHomeKeyPressed() || gpio.wasHomeKeyTapped() || gpio.wasHomeKeyLongPressed();
  // An injected press counts as user input for both deadlines. Without it a
  // host walking the UI from a script would watch the device throttle and then
  // auto-sleep under it, which drops the very port the script is driving.
  const bool userInput = gpio.wasAnyPressed() || gpio.wasAnyReleased() || homeKeyActivity || DebugInput::active() ||
                         (TouchPolicy::touchActive() && gpio.wasTouchActivity()) || halTiltSensor.hadActivity();
  if (userInput || activityManager.preventAutoSleep()) {
    lastActivityTime = millis();
  }
  if (userInput || activityManager.preventThrottle()) {
    lastFullClockTime = millis();
    powerManager.setPowerSaving(false);  // Restore normal CPU frequency
  }

  static bool screenshotButtonsReleased = true;
  static bool screenshotComboActive = false;
  if (gpio.isPressed(HalGPIO::BTN_POWER) && gpio.isPressed(HalGPIO::BTN_DOWN)) {
    screenshotComboActive = true;
    if (screenshotButtonsReleased) {
      screenshotButtonsReleased = false;
      {
        RenderLock lock;
        ScreenshotUtil::takeScreenshot(renderer);
      }
    }
    return;
  }
  if (screenshotComboActive) {
    if (gpio.isPressed(HalGPIO::BTN_POWER)) return;
    if (gpio.wasReleased(HalGPIO::BTN_POWER)) {
      screenshotButtonsReleased = true;
      screenshotComboActive = false;
      return;
    }
    screenshotButtonsReleased = true;
    screenshotComboActive = false;
  }

  const unsigned long sleepTimeoutMs = SETTINGS.getSleepTimeoutMs();
#ifndef SIMULATOR
  // A gauge write in flight outranks the sleep timer -- see gaugeload::busy().
  const bool gaugeBusy = gaugeload::busy();
#else
  const bool gaugeBusy = false;
#endif
  if (!gaugeBusy && sleepTimeoutMs > 0 && millis() - lastActivityTime >= sleepTimeoutMs) {
    LOG_DBG("SLP", "Auto-sleep triggered after %lu ms of inactivity", sleepTimeoutMs);
    enterDeepSleep(true);
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  if (millis() >= allowSleepAt && gpio.isPressed(HalGPIO::BTN_POWER) &&
      gpio.getPowerButtonHeldTime() > powerHoldDurationMs()) {
    // If the screenshot combination is potentially being pressed, don't sleep
    if (gpio.isPressed(HalGPIO::BTN_DOWN)) {
      return;
    }
    enterDeepSleep();
    // This should never be hit as `enterDeepSleep` calls esp_deep_sleep_start
    return;
  }

  // Refresh screen when power button is short-pressed with FORCE_REFRESH setting.
  //
  // Not on a board where the short press is already Back (boardButtonHook()):
  // the setting would then fire a full refresh on every step back, and the
  // rider has no way to see that the two are the same press.
  const bool shortPowerIsBack =
#if FREEINK_DEVICE_LILYGO
      BoardConfig::ACTIVE.board == BoardConfig::Board::LilyGoT5S3;
#else
      false;
#endif
  if (!shortPowerIsBack && SETTINGS.shortPwrBtn == CrossPointSettings::SHORT_PWRBTN::FORCE_REFRESH &&
      mappedInputManager.wasReleased(MappedInputManager::Button::Power)) {
    LOG_DBG("MAIN", "Manual screen refresh triggered");
    if (!activityManager.handleForcedRefresh()) {
      RenderLock lock;
      renderer.displayBuffer(HalDisplay::HALF_REFRESH);
    }
  }

  // Refresh the battery icon when USB is plugged or unplugged.
  // Placed after sleep guards so we never queue a render that won't be processed.
  if (gpio.wasUsbStateChanged()) {
    activityManager.requestUpdate();
  }

  // One step of the gauge's design-capacity load, before the activity rather
  // than after it: the step machine paces itself off millis() and is a no-op
  // once settled, so it belongs inside the window POWER_TELEMETRY measures and
  // not hidden behind it.
#ifndef SIMULATOR
  gaugeload::tick();
#endif

  const unsigned long activityStartTime = millis();
  activityManager.loop();
  const unsigned long activityDuration = millis() - activityStartTime;

#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // The wallet's idle lock, on every screen that is not a wallet screen. Before
  // T-2113 only the wallet screens ran it, so the key stayed in RAM for as long
  // as the map was open -- and the map holds auto-sleep off. After the activity
  // loop, so a wallet screen that was just closed has released its claim and a
  // just-opened one already holds it. WalletIdleDecide.h has why this is the
  // same clock and not a second one.
  wallet::Session::instance().expireIfIdleOffWalletScreens();
#endif

  const unsigned long loopDuration = millis() - loopStartTime;
  // Duty cycle of the whole device: iterations, time spent working, worst
  // iteration. On the map screen this loop runs at ~100 Hz and mostly does
  // nothing (docs/power-management.md), and the counter is how that claim gets
  // checked on hardware rather than argued from the code.
  POWER_TELEMETRY.onLoop(static_cast<uint32_t>(loopDuration));
  // At most one CSV row per minute; a no-op on every other iteration.
#ifdef FREEINK_CAP_GNSS
  // Guarded because gnssPowerEnable() and the rail mask are: env:simulator and
  // env:default build this file without them, and an unguarded call here
  // compiles everywhere else and breaks only there (docs/build-environments.md).
  gnssRailLingerTick();
#endif
  // One cell sample every lowvolt::kSampleMs, a no-op in between. Before the
  // power row so the row carries the rung this sample put the device on.
  lowVoltTick();
  PowerLog::tick();
  if (loopDuration > maxLoopDuration) {
    maxLoopDuration = loopDuration;
    if (maxLoopDuration > 50) {
      LOG_DBG("LOOP", "New max loop duration: %lu ms (activity: %lu ms)", maxLoopDuration, activityDuration);
    }
  }

  // Add delay at the end of the loop to prevent tight spinning
  // When an activity requests skip loop delay (e.g., webserver running), use yield() for faster response
  // Otherwise, use longer delay to save power
  if (activityManager.skipLoopDelay()) {
    powerManager.setPowerSaving(false);  // Make sure we're at full performance when skipLoopDelay is requested
    // A one-tick sleep, not yield(): this task sits above the render task
    // (kLoopTaskPriority), and yield() only hands the core to equal or higher
    // priorities, so a web-server screen would never repaint.
    delay(1);
  } else {
    // Reads lastFullClockTime, not lastActivityTime: an activity that only
    // asked not to be slept (the map) must still be allowed to throttle.
    if (millis() - lastFullClockTime >= HalPowerManager::IDLE_POWER_SAVING_MS) {
      // If we've been inactive for a while, increase the delay to save power
      powerManager.setPowerSaving(true);  // Lower CPU frequency after extended inactivity
      delay(50);
    } else {
      // Short delay to prevent tight loop while still being responsive
      delay(10);
    }
  }
}

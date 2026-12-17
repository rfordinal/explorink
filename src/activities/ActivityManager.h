#pragma once

#include <freertos/FreeRTOS.h>
#include <freertos/semphr.h>
#include <freertos/task.h>

#include <atomic>
#include <cassert>
#include <memory>
#include <string>
#include <vector>

#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "util/ScreenshotInfo.h"

class Activity;    // forward declaration
class RenderLock;  // forward declaration

enum class HomeMenuItem {
  NONE,
  FILE_BROWSER,
  RECENTS,
  OPDS_BROWSER,
  FILE_TRANSFER,
  MAP,
  TILE_SYNC,
  WALLET,
  PREVIEW,
  // The LoRa node list, a bench row like PREVIEW above it and gated the same
  // way (platformio.ini, ENABLE_LORA_MESH).
  GROUP,
  SETTINGS_MENU,
  // Trips is the trip list -- its row opens RouteSelectActivity
  // (HomeActivity::onTripsOpen()). PINS has no Home row of its own: Pins lives
  // inside the map's own popup, and the value stays here for when it gets a
  // real entry point (../../docs/home-screen.md).
  //
  // WALLET is listed above with the other destinations rather than here: in a
  // build with ENABLE_WALLET its activity exists and HomeActivity enables its
  // row. Without the flag the value stays and nothing reaches it.
  TRIPS,
  PINS
};

/**
 * ActivityManager
 *
 * This mirrors the same concept of Activity in Android, where an activity represents a single screen of the UI. The
 * manager is responsible for launching activities, and ensuring that only one activity is active at a time.
 *
 * It also provides a stack mechanism to allow activities to launch sub-activities and get back the results when the
 * sub-activity is done. For example, the WebServer activity can launch a WifiSelect activity to let the user choose a
 * wifi network, and get back the selected network when the user is done.
 *
 * Main differences from Android's ActivityManager:
 * - No onPause/onResume, since we don't have a concept of background activities
 * - onActivityResult is implemented via a callback instead of a separate method, for simplicity
 */
class ActivityManager {
  friend class RenderLock;

 protected:
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;
  std::vector<std::unique_ptr<Activity>> stackActivities;
  std::unique_ptr<Activity> currentActivity;

  void exitActivity(const RenderLock& lock);

  // Pending activity to be launched on next loop iteration
  std::unique_ptr<Activity> pendingActivity;
  enum class PendingAction { None, Push, Pop, Replace };
  PendingAction pendingAction = PendingAction::None;

  // Task to render and display the activity
  TaskHandle_t renderTaskHandle = nullptr;
  static void renderTaskTrampoline(void* param);
  [[noreturn]] virtual void renderTaskLoop();

  // Set by requestUpdateAndWait(); read and cleared by the render task after render completes.
  // Note: only one waiting task is supported at a time
  TaskHandle_t waitingTaskHandle = nullptr;

  // Guards rendering against the main task. Must only be used via RenderLock.
  //
  // A binary semaphore with our own holder, NOT a FreeRTOS mutex, and that is
  // the point (T-2154). The render task holds this for a whole compose and takes
  // the card's locks inside it (HalStorage's mutex, the SPI bus lock). A
  // higher-priority task waiting on one of those -- LoraService (3) through the
  // SPI bus the SX1262 shares with the card on a T5 S3 Pro, the NimBLE host
  // through HalStorage during a BLE map transfer -- lifts the render task, and
  // FreeRTOS gives the priority back only once the holder holds no mutex at all
  // (tasks.c, xTaskPriorityDisinherit, "Only disinherit if no other mutexes are
  // held"). As a mutex this lock kept the lifted priority until the compose
  // ended and held the loop task off for 765 ms (docs/input-gestures.md, "On the
  // boards, 2026-12-14"). A semaphore is not counted in uxMutexesHeld, so the
  // card's lock going back drops what it lent.
  //
  // What a mutex gave and this does not: priority inheritance for a task that
  // waits HERE. Only the loop task and the render task take this lock, and the
  // loop (priority 3) waiting on the render task (1) is blocked, so the render
  // task has the core unless a task between them is busy on it -- none runs on
  // the loop's core today (docs/activity-manager.md, "RenderLock is a
  // semaphore").
  SemaphoreHandle_t renderingSemaphore = nullptr;
  // Who holds renderingSemaphore, for requestUpdateAndWait()'s deadlock check:
  // a semaphore has no owner of its own (xSemaphoreGetMutexHolder answers only
  // for a mutex). Written by the holder only, after its take and before its
  // give.
  std::atomic<TaskHandle_t> renderingHolder{nullptr};

  // Whether to trigger a render after the current loop()
  // This variable must only be set by the main loop, to avoid race conditions
  std::atomic<bool> requestedUpdate{false};

 public:
  // A frame has been asked for and the render task has not started it yet.
  // The other half of the question is RenderLock::peek(), which answers "a
  // frame is being composed right now"; an activity that paints part of the
  // panel from loop() has to stand aside for both, or it spends a waveform
  // pass on pixels the frame behind it is about to overwrite
  // (MapActivity::frameInFlight(), HomeActivity::updateBatteryStatus()).
  bool updatePending() const { return requestedUpdate.load(); }

  explicit ActivityManager(GfxRenderer& renderer, MappedInputManager& mappedInput)
      : renderer(renderer), mappedInput(mappedInput), renderingSemaphore(xSemaphoreCreateBinary()) {
    assert(renderingSemaphore != nullptr && "Failed to create rendering semaphore");
    // A binary semaphore is created empty; a mutex is created free. Give once
    // so the first RenderLock does not wait forever.
    xSemaphoreGive(renderingSemaphore);
    stackActivities.reserve(10);
  }
  ~ActivityManager() { assert(false); /* should never be called */ };

  void begin();
  void loop();

  // Will replace currentActivity and drop all activities on stack
  void replaceActivity(std::unique_ptr<Activity>&& newActivity);

  // goTo... functions are convenient wrapper for replaceActivity()
  void goToFileTransfer();
  void goToSettings();
  void goToFileBrowser(std::string path = {});
  void goToRecentBooks();
  void goToBrowser();
  void goToReader(std::string path, bool allowFastInitialRefresh = false);
  // `routePath` is an absolute card path to a .tir route, or nullptr for none
  // (MapActivity.h). `CMD:GOTO_MAP` and every internal fallback pass nothing, so
  // the scripted path into the map is unchanged.
  void goToMap(const char* routePath = nullptr, bool resumedFromSleep = false, bool adoptRunningGnss = false,
               bool forcePhonePosition = false);
  // The map, with the satellite wait in front of it when there is something to
  // wait for: the GNSS setting on, a build with a receiver, and no usable fix
  // yet. Anything else goes straight to the map, so this is safe to call from
  // every path a person takes into it (GnssAcquireActivity.h).
  //
  // `CMD:GOTO_MAP` and the wake-into-map path deliberately keep calling
  // goToMap() instead -- one is host tooling that must land on the map itself,
  // and the other is a resume, not a departure.
  void goToGnssAcquire(const char* routePath = nullptr);
  // The trip picker -- what the home menu's Trips row opens. Goes to
  // RouteEmptyActivity instead of the list when the card carries no trips: a
  // one-row list whose only row is Skip is a screen that exists to be
  // dismissed (RouteSelectActivity.h), and going straight to the map with
  // nothing said reads as broken rather than empty (RouteEmptyActivity.h).
  void goToRouteSelect();
  // Asks the phone for the tiles the map had to hatch. Its own screen rather
  // than a map-menu item: it is preparation done at home, not something a rider
  // stops mid-trail for, and it starts its own BLE (TileSyncActivity.h).
  void goToTileSync();
  // Straight into AP mode with the mode picker skipped -- host-driven entry, see
  // CrossPointWebServerActivity's constructor for why hotspot only.
  void goToWebServerHotspot();
  void goToWebServerStation();
  // The offline document wallet: browse first, then one screen per page
  // (WalletActivity.h). Read-only -- nothing on the device can change the card.
  //
  // `itemIndex` and `codeIndex` are what `CMD:GOTO_WALLET` passes so a host script
  // can land straight on a document, or on one of its machine-readable codes,
  // without a person pressing three buttons first. -1 for either means "stop
  // here": the home menu and every internal caller pass nothing and get the browse
  // list, unchanged. An index the wallet does not have is refused on screen by
  // WalletActivity, never clamped (docs/wallet-viewer.md, "CMD:GOTO_WALLET").
  void goToWallet(int itemIndex = -1, int codeIndex = -1);
  void goToPreview();
  void goToGroup();
  void goToSleep(bool fromTimeout = false);
  void goToBoot();
  void goToFullScreenMessage(std::string message, EpdFontFamily::Style style = EpdFontFamily::REGULAR,
                             HalDisplay::RefreshMode refreshMode = HalDisplay::FAST_REFRESH);
  void goToCrashReport();
  void goHome(HomeMenuItem initialMenuItem = HomeMenuItem::NONE);

  // This will move current activity to stack instead of deleting it
  void pushActivity(std::unique_ptr<Activity>&& activity);

  // Remove the currentActivity, returning the last one on stack
  // Note: if popActivity() on last activity on the stack, we will goHome()
  void popActivity();

  bool preventAutoSleep() const;
  // See Activity::preventThrottle(). Defaults through to preventAutoSleep()
  // for any activity that has not overridden it.
  bool preventThrottle() const;
  bool isReaderActivity() const;
  bool isMapActivity() const;
  bool handleForcedRefresh();
  void repaintAfterOverlay();
  void onLowVoltageReleased();
  bool skipLoopDelay() const;
  ScreenshotInfo getScreenshotInfo() const;

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  void requestUpdate(bool immediate = false);

  // Trigger a render and block until it completes.
  // Must NOT be called from the render task or while holding a RenderLock.
  void requestUpdateAndWait();
};

extern ActivityManager activityManager;  // singleton, to be defined in main.cpp

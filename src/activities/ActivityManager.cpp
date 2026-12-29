#include "ActivityManager.h"

#include <FontCacheManager.h>
#include <GrayscaleFrame.h>
#include <HalPowerManager.h>

#include <algorithm>

#include "CrossPointSettings.h"
#include "DebugTouchLog.h"
#include "GnssAccess.h"
#include "OpdsServerStore.h"
#include "boot_sleep/BootActivity.h"
#include "boot_sleep/SleepActivity.h"
#include "browser/OpdsBookBrowserActivity.h"
#include "group/GroupActivity.h"
#include "home/CrashActivity.h"
#include "home/FileBrowserActivity.h"
#include "home/HomeActivity.h"
#include "home/RecentBooksActivity.h"
#include "map/GnssAcquireActivity.h"
#include "map/MapActivity.h"
#include "map/MapRouteStore.h"
#include "map/RouteEmptyActivity.h"
#include "map/RouteSelectActivity.h"
#include "map/TileSyncActivity.h"
#include "network/CrossPointWebServerActivity.h"
#include "preview/PreviewActivity.h"
#include "reader/ReaderActivity.h"
#include "settings/OpdsServerListActivity.h"
#include "settings/SettingsActivity.h"
#include "util/FullScreenMessageActivity.h"
#if defined(ENABLE_WALLET) && ENABLE_WALLET
#include "wallet/WalletActivity.h"
#include "wallet/WalletCryptoDevice.h"
#include "wallet/WalletEntryDecide.h"
#include "wallet/WalletKeyStore.h"
#include "wallet/WalletUnlockActivity.h"
#endif

static portMUX_TYPE activityManagerSpinlock = portMUX_INITIALIZER_UNLOCKED;

void ActivityManager::begin() {
#if defined(configNUM_CORES) && configNUM_CORES > 1
  constexpr BaseType_t renderTaskCore = 1;
#else
  constexpr BaseType_t renderTaskCore = 0;
#endif
  xTaskCreatePinnedToCore(&renderTaskTrampoline, "ActivityManagerRender",
                          8192,               // Stack size
                          this,               // Parameters
                          1,                  // Priority
                          &renderTaskHandle,  // Task handle
                          renderTaskCore  // Keep long renders/cover decodes off CPU 0's idle watchdog when available
  );
  assert(renderTaskHandle != nullptr && "Failed to create render task");
}

void ActivityManager::renderTaskTrampoline(void* param) {
  auto* self = static_cast<ActivityManager*>(param);
  self->renderTaskLoop();
}

void ActivityManager::renderTaskLoop() {
  while (true) {
    ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
    // Acquire the lock before reading currentActivity to avoid a TOCTOU race
    // where the main task deletes the activity between the null-check and render().
    RenderLock lock;
    if (currentActivity) {
      HalPowerManager::Lock powerLock;  // Ensure we don't go into low-power mode while rendering
      currentActivity->render(std::move(lock));
    }
    // Notify any task blocked in requestUpdateAndWait() that the render is done.
    TaskHandle_t waiter = nullptr;
    taskENTER_CRITICAL(&activityManagerSpinlock);
    waiter = waitingTaskHandle;
    waitingTaskHandle = nullptr;
    taskEXIT_CRITICAL(&activityManagerSpinlock);
    if (waiter) {
      xTaskNotify(waiter, 1, eIncrement);
    }
  }
}

void ActivityManager::loop() {
  if (currentActivity) {
    if (!currentActivity->isHomeActivity() && mappedInput.wasHomeGesture()) {
      if (currentActivity->handleHomeGesture()) {
        return;
      }
      goHome();
      return;
    }

    for (const auto& covered : stackActivities) covered->loopWhileCovered();

    // Note: do not hold a lock here, the loop() method must be responsible for acquire one if needed
    currentActivity->loop();
  }

  while (pendingAction != PendingAction::None) {
    if (pendingAction == PendingAction::Pop) {
      RenderLock lock;

      if (!currentActivity) {
        // Should never happen in practice
        LOG_ERR("ACT", "Pop set but currentActivity is null; ignoring pop request");
        pendingAction = PendingAction::None;
        continue;
      }

      ActivityResult pendingResult = std::move(currentActivity->result);

      // Destroy the current activity
      exitActivity(lock);
      pendingAction = PendingAction::None;

      if (stackActivities.empty()) {
        LOG_DBG("ACT", "No more activities on stack, going home");
        lock.unlock();  // goHome may acquire its own lock
        goHome();
        continue;  // Will launch goHome immediately

      } else {
        currentActivity = std::move(stackActivities.back());
        stackActivities.pop_back();
        LOG_DBG("ACT", "Popped from activity stack, new size = %zu", stackActivities.size());
        // Handle result if necessary
        if (currentActivity->resultHandler) {
          LOG_DBG("ACT", "Handling result for popped activity");

          // Move it here to avoid the case where handler calling another startActivityForResult()
          auto handler = std::move(currentActivity->resultHandler);
          currentActivity->resultHandler = nullptr;
          lock.unlock();  // Handler may acquire its own lock
          handler(pendingResult);
        }

        // Request an update to ensure the popped activity gets re-rendered
        if (pendingAction == PendingAction::None) {
          requestUpdate();
        }

        // Handler may request another pending action, we will handle it in the next loop iteration
        continue;
      }

    } else if (pendingActivity) {
      // Current activity has requested a new activity to be launched
      RenderLock lock;

      if (pendingAction == PendingAction::Replace) {
        // Destroy the current activity
        exitActivity(lock);
        // Clear the stack
        while (!stackActivities.empty()) {
          stackActivities.back()->onExit();
          stackActivities.pop_back();
        }
      } else if (pendingAction == PendingAction::Push) {
        // Move current activity to stack
        stackActivities.push_back(std::move(currentActivity));
        LOG_DBG("ACT", "Pushed to activity stack, new size = %zu", stackActivities.size());
      }
      pendingAction = PendingAction::None;
      currentActivity = std::move(pendingActivity);

      lock.unlock();  // onEnter may acquire its own lock
      currentActivity->onEnter();

      // onEnter may request another pending action, we will handle it in the next loop iteration
      continue;
    }
  }

  if (requestedUpdate.exchange(false)) {
    // Using direct notification to signal the render task to update
    // Increment counter so multiple rapid calls won't be lost
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  }
}

void ActivityManager::exitActivity(const RenderLock& lock) {
  // Note: lock must be held by the caller
  if (currentActivity) {
    currentActivity->onExit();
    // The remembered grayscale draw callback points at the activity being
    // deleted. Anything replaying it afterwards (CMD:SCREENSHOT_GRAY) would be
    // a use-after-free, so it dies with the activity.
    GrayscaleFrame::clearSource();
    currentActivity.reset();
  }
}

void ActivityManager::replaceActivity(std::unique_ptr<Activity>&& newActivity) {
  // Note: no lock here, this is usually called by loop() and we may run into deadlock
  if (currentActivity) {
    // Defer launch if we're currently in an activity, to avoid deleting the current activity
    // leading to the "delete this" problem
    pendingActivity = std::move(newActivity);
    pendingAction = PendingAction::Replace;
  } else {
    // No current activity, safe to launch immediately
    currentActivity = std::move(newActivity);
    currentActivity->onEnter();
  }
}

void ActivityManager::goToFileTransfer() {
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput));
}

void ActivityManager::goToSettings() { replaceActivity(std::make_unique<SettingsActivity>(renderer, mappedInput)); }

void ActivityManager::goToFileBrowser(std::string path) {
  replaceActivity(std::make_unique<FileBrowserActivity>(renderer, mappedInput, std::move(path)));
}

void ActivityManager::goToMap(const char* routePath, bool resumedFromSleep, bool adoptRunningGnss,
                              bool forcePhonePosition) {
  replaceActivity(std::make_unique<MapActivity>(renderer, mappedInput, routePath, resumedFromSleep, adoptRunningGnss,
                                                forcePhonePosition));
}

void ActivityManager::goToGnssAcquire(const char* routePath) {
#ifdef FREEINK_CAP_GNSS
  // Nothing to wait for unless the rider asked for the receiver.
  if (SETTINGS.mapGnssPosition == 0) {
    goToMap(routePath);
    return;
  }
  // Already tracking -- a second entry into the map inside one session, or a
  // host `CMD:GNSS ON` that has been running. Showing a wait screen over a
  // receiver that has the answer is a screen that exists to be dismissed.
  //
  // Same acceptance test as the map's: `valid` latches on the first solution,
  // `quality` is what says the receiver still has satellites (Gnss.h).
  const GnssFix& fix = gnss.fix();
  if (gnss.running() && fix.valid && fix.quality != 0 && fix.quality != 6) {
    goToMap(routePath, false, false, false);
    return;
  }
  replaceActivity(std::make_unique<GnssAcquireActivity>(renderer, mappedInput, routePath));
#else
  goToMap(routePath);
#endif
}

void ActivityManager::goToRouteSelect() {
  if (!MapRouteStore::anyRoutes()) {
    replaceActivity(std::make_unique<RouteEmptyActivity>(renderer, mappedInput));
    return;
  }
  replaceActivity(std::make_unique<RouteSelectActivity>(renderer, mappedInput));
}

void ActivityManager::goToTileSync() { replaceActivity(std::make_unique<TileSyncActivity>(renderer, mappedInput)); }

void ActivityManager::goToWebServerHotspot() {
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput, NetworkMode::CREATE_HOTSPOT));
}

void ActivityManager::goToWebServerStation() {
  replaceActivity(std::make_unique<CrossPointWebServerActivity>(renderer, mappedInput, NetworkMode::JOIN_NETWORK));
}

void ActivityManager::goToWallet(const int itemIndex, const int codeIndex) {
#if defined(ENABLE_WALLET) && ENABLE_WALLET
  // The decision is walletEntryDecide() (WalletEntryDecide.h), which carries the
  // why and is host tested. The short of it: a wrap in NVS means the gate,
  // whatever the card holds -- the card used to decide, and a provisioned board
  // with an empty card never showed the gate (T-2109).
  //
  // Setup, Refuse and Gate are one screen: WalletUnlockActivity re-reads the same
  // facts in onEnter() and draws the right one, so this only picks the class.
  //
  // This is called twice per unlock and that is the design: the gate host replaces
  // itself by calling back in here once the session has K, so the decision picks
  // Browse the second time round (WalletUnlockActivity.h). After that unlock an
  // empty card draws "No wallet on the card", which is then the truth.
  // The last fact was "a cleartext tree": a card holds only the sealed form since
  // manifest v3 (T-2124), so it is now "an old-format wallet", which browses with
  // no key only to say "send it again from the phone" instead of offering setup
  // over a card that holds documents.
  const WalletEntry entry = walletEntryDecide(wallet::KeyStore::isProvisioned(), wallet::Session::instance().hasKey(),
                                              wallet::treeIsEncrypted(), wallet::cardHoldsOldWallet());
  LOG_DBG("WALLET", "entry: %s",
          entry == WalletEntry::Browse  ? "browse"
          : entry == WalletEntry::Gate  ? "gate"
          : entry == WalletEntry::Setup ? "setup"
                                        : "refuse");
  if (entry != WalletEntry::Browse) {
    replaceActivity(std::make_unique<WalletUnlockActivity>(renderer, mappedInput, itemIndex, codeIndex));
    return;
  }
  replaceActivity(std::make_unique<WalletActivity>(renderer, mappedInput, itemIndex, codeIndex));
#else
  // No wallet in this build -- every release env and env:simulator leave
  // ENABLE_WALLET unset (platformio.ini [base]). Home has no row for it either, so this is only reachable through a
  // stale HomeMenuItem::WALLET, exactly like goToPreview() below.
  (void)itemIndex;
  (void)codeIndex;
  goHome();
#endif
}

void ActivityManager::goToPreview() {
#if defined(ENABLE_PREVIEW_BENCH) && ENABLE_PREVIEW_BENCH
  replaceActivity(std::make_unique<PreviewActivity>(renderer, mappedInput));
#else
  // No bench in this build; the menu has no row for it either, so this is only
  // reachable through a stale HomeMenuItem::PREVIEW (e.g. a saved return target).
  goHome();
#endif
}

void ActivityManager::goToGroup() {
#if defined(ENABLE_LORA_MESH) && ENABLE_LORA_MESH
  replaceActivity(std::make_unique<GroupActivity>(renderer, mappedInput));
#else
  // No radio in this build, and no menu row either -- same shape as
  // goToPreview() above, and reachable only through a stale saved target.
  goHome();
#endif
}

void ActivityManager::goToRecentBooks() {
  replaceActivity(std::make_unique<RecentBooksActivity>(renderer, mappedInput));
}

void ActivityManager::goToBrowser() {
  const auto& servers = OPDS_STORE.getServers();
  // Skip the server picker when there's only one server configured
  if (servers.size() == 1) {
    replaceActivity(std::make_unique<OpdsBookBrowserActivity>(renderer, mappedInput, servers[0]));
  } else {
    replaceActivity(std::make_unique<OpdsServerListActivity>(renderer, mappedInput, true));
  }
}

void ActivityManager::goToReader(std::string path, const bool allowFastInitialRefresh) {
  replaceActivity(std::make_unique<ReaderActivity>(renderer, mappedInput, std::move(path), allowFastInitialRefresh));
}

void ActivityManager::goToSleep(bool fromTimeout) {
  replaceActivity(std::make_unique<SleepActivity>(renderer, mappedInput, fromTimeout));
  loop();  // Important: sleep screen must be rendered immediately, the caller will go to sleep right after this returns
}

void ActivityManager::goToBoot() { replaceActivity(std::make_unique<BootActivity>(renderer, mappedInput)); }

void ActivityManager::goToFullScreenMessage(std::string message, EpdFontFamily::Style style,
                                            HalDisplay::RefreshMode refreshMode) {
  replaceActivity(
      std::make_unique<FullScreenMessageActivity>(renderer, mappedInput, std::move(message), style, refreshMode));
}

void ActivityManager::goHome(HomeMenuItem initialMenuItem) {
  if (initialMenuItem == HomeMenuItem::NONE && currentActivity) {
    const auto& activityName = currentActivity->name;
    if (activityName == "FileBrowser") {
      initialMenuItem = HomeMenuItem::FILE_BROWSER;
    } else if (activityName == "RecentBooks") {
      initialMenuItem = HomeMenuItem::RECENTS;
    } else if (activityName == "OpdsBookBrowser") {
      initialMenuItem = HomeMenuItem::OPDS_BROWSER;
    } else if (activityName == "CrossPointWebServer") {
      initialMenuItem = HomeMenuItem::FILE_TRANSFER;
    } else if (activityName == "Settings") {
      initialMenuItem = HomeMenuItem::SETTINGS_MENU;
    }
  }
  replaceActivity(std::make_unique<HomeActivity>(renderer, mappedInput, initialMenuItem));
}
void ActivityManager::goToCrashReport() { replaceActivity(std::make_unique<CrashActivity>(renderer, mappedInput)); }

void ActivityManager::pushActivity(std::unique_ptr<Activity>&& activity) {
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while pushActivity is not expected");
    pendingActivity.reset();
  }
  pendingActivity = std::move(activity);
  pendingAction = PendingAction::Push;
}

void ActivityManager::popActivity() {
  if (pendingActivity) {
    // Should never happen in practice
    LOG_ERR("ACT", "pendingActivity while popActivity is not expected");
    pendingActivity.reset();
  }
  pendingAction = PendingAction::Pop;
}

// A covered map too: with a live radio under a keyboard it is still a ride, and deep
// sleep would end it. Only a map, because other screens say yes while they wait for
// nothing: the OPDS catalogue does always, and would hold a Wi-Fi list awake.
bool ActivityManager::preventAutoSleep() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isMapActivity() && activity->preventAutoSleep(); }) ||
         (currentActivity && currentActivity->preventAutoSleep());
}

bool ActivityManager::preventThrottle() const { return currentActivity && currentActivity->preventThrottle(); }

bool ActivityManager::isReaderActivity() const {
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isReaderActivity(); }) ||
         (currentActivity && currentActivity->isReaderActivity());
}

bool ActivityManager::isMapActivity() const {
  // Stack as well as current, matching isReaderActivity above: the map can have a
  // pushed activity above it, and sleeping from there is still sleeping from the
  // map as far as the wake is concerned.
  return std::any_of(stackActivities.begin(), stackActivities.end(),
                     [](const auto& activity) { return activity->isMapActivity(); }) ||
         (currentActivity && currentActivity->isMapActivity());
}

bool ActivityManager::handleForcedRefresh() { return currentActivity && currentActivity->handleForcedRefresh(); }
void ActivityManager::onLowVoltageReleased() {
  if (currentActivity) currentActivity->onLowVoltageReleased();
}
void ActivityManager::repaintAfterOverlay() {
  if (currentActivity) {
    currentActivity->repaintAfterOverlay();
  } else {
    requestUpdate();
  }
}

bool ActivityManager::skipLoopDelay() const { return currentActivity && currentActivity->skipLoopDelay(); }

ScreenshotInfo ActivityManager::getScreenshotInfo() const {
  if (currentActivity) {
    return currentActivity->getScreenshotInfo();
  }
  return {};
}

void ActivityManager::requestUpdate(bool immediate) {
  if (immediate) {
    if (renderTaskHandle) {
      xTaskNotify(renderTaskHandle, 1, eIncrement);
    }
  } else {
    // Deferring the update until current loop is finished
    // This is to avoid multiple updates being requested in the same loop
    requestedUpdate = true;
  }
}
void ActivityManager::requestUpdateAndWait() {
  if (!renderTaskHandle) {
    return;
  }

  // Atomic section to perform checks
  taskENTER_CRITICAL(&activityManagerSpinlock);
  auto currTaskHandler = xTaskGetCurrentTaskHandle();
  auto mutexHolder = renderingHolder.load();
  bool isRenderTask = (currTaskHandler == renderTaskHandle);
  bool alreadyWaiting = (waitingTaskHandle != nullptr);
  bool holdingRenderLock = (mutexHolder == currTaskHandler);
  if (!alreadyWaiting && !isRenderTask && !holdingRenderLock) {
    waitingTaskHandle = currTaskHandler;
  }
  taskEXIT_CRITICAL(&activityManagerSpinlock);

  // Render task cannot call requestUpdateAndWait() or it will cause a deadlock
  assert(!isRenderTask && "Render task cannot call requestUpdateAndWait()");

  // There should never be the case where 2 tasks are waiting for a render at the same time
  assert(!alreadyWaiting && "Already waiting for a render to complete");

  // Cannot call while holding RenderLock or it will cause a deadlock
  assert(!holdingRenderLock && "Cannot call requestUpdateAndWait() while holding RenderLock");

  xTaskNotify(renderTaskHandle, 1, eIncrement);
  ulTaskNotifyTake(pdTRUE, portMAX_DELAY);
}

// RenderLock

namespace {
// Timed take for CMD:LOOPGAP (DebugTouchLog::noteRenderLockWait has the why).
// The caller's address is read in the constructors below, which name the call
// site only because they are out of line: this file is the only one that defines
// them and the build has no LTO, so no caller can inline them away.
// The semaphore and its holder are passed in because they are ActivityManager's
// private members and only RenderLock is its friend.
void takeRenderingSemaphore(SemaphoreHandle_t sem, std::atomic<TaskHandle_t>& holder,
                            [[maybe_unused]] uintptr_t callerPc) {
#ifdef ENABLE_TOUCHLOG_CMD
  const uint32_t start = micros();
  xSemaphoreTake(sem, portMAX_DELAY);
  DebugTouchLog::noteRenderLockWait(micros() - start, callerPc);
#else
  xSemaphoreTake(sem, portMAX_DELAY);
#endif
  holder.store(xTaskGetCurrentTaskHandle());
}

void giveRenderingSemaphore(SemaphoreHandle_t sem, std::atomic<TaskHandle_t>& holder) {
  // Cleared before the give: after it, another task may already hold the lock
  // and have written its own handle.
  holder.store(nullptr);
  xSemaphoreGive(sem);
}

uintptr_t callerAddress(void* raw) {
  auto pc = reinterpret_cast<uintptr_t>(raw);
#if defined(__XTENSA__)
  // Windowed ABI: the top two bits of a return address hold the call size, not
  // address. Restore the instruction-bus prefix so addr2line takes it as is.
  pc = (pc & 0x3fffffff) | 0x40000000;
#endif
  return pc;
}
}  // namespace

RenderLock::RenderLock() {
  takeRenderingSemaphore(activityManager.renderingSemaphore, activityManager.renderingHolder,
                         callerAddress(__builtin_return_address(0)));
  isLocked = true;
}

RenderLock::RenderLock([[maybe_unused]] Activity&) {
  takeRenderingSemaphore(activityManager.renderingSemaphore, activityManager.renderingHolder,
                         callerAddress(__builtin_return_address(0)));
  isLocked = true;
}

RenderLock::~RenderLock() {
  if (isLocked) {
    giveRenderingSemaphore(activityManager.renderingSemaphore, activityManager.renderingHolder);
    isLocked = false;
  }
}

void RenderLock::unlock() {
  if (isLocked) {
    giveRenderingSemaphore(activityManager.renderingSemaphore, activityManager.renderingHolder);
    isLocked = false;
  }
}

/**
 *
 * Checks if the render lock is held.
 *
 * @return true if it is held, otherwise false.
 *
 */
// xQueuePeek answers the same on a binary semaphore as on a mutex: pdTRUE when
// the token is there to take.
bool RenderLock::peek() { return xQueuePeek(activityManager.renderingSemaphore, NULL, 0) != pdTRUE; };

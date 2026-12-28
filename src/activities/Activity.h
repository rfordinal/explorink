#pragma once
#include <Logging.h>

#include <cassert>
#include <memory>
#include <string>
#include <utility>

#include "ActivityManager.h"  // for using the ActivityManager singleton
#include "ActivityResult.h"
#include "GfxRenderer.h"
#include "MappedInputManager.h"
#include "RenderLock.h"
#include "util/ScreenshotInfo.h"

class Activity {
  friend class ActivityManager;

 protected:
  std::string name;
  GfxRenderer& renderer;
  MappedInputManager& mappedInput;

  ActivityResultHandler resultHandler;
  ActivityResult result;

 public:
  explicit Activity(std::string name, GfxRenderer& renderer, MappedInputManager& mappedInput)
      : name(std::move(name)), renderer(renderer), mappedInput(mappedInput) {}
  virtual ~Activity() = default;
  virtual void onEnter();
  virtual void onExit();
  virtual void loop() {}
  // Runs every loop() tick while another activity is on top of this one, on the
  // same task, before that activity's own loop(). For what cannot wait until the
  // screen is back -- the map's Bluetooth link does not pause because a keyboard
  // is up. Not for input and not for drawing: the panel is somebody else's.
  virtual void loopWhileCovered() {}

  virtual void render(RenderLock&&) {}

  // If immediate is true, the update will be triggered immediately.
  // Otherwise, it will be deferred until the end of the current loop iteration.
  virtual void requestUpdate(bool immediate = false);

  // Request an immediate render and block until it completes.
  virtual void requestUpdateAndWait();

  virtual bool skipLoopDelay() { return false; }
  virtual bool preventAutoSleep() { return false; }

  // Hold the CPU at its full clock. Separate from preventAutoSleep() because
  // they are two different questions that one flag used to answer together:
  // "do not power the device down behind my back" and "do not slow the CPU
  // down behind my back". The map screen wants the first and not the second --
  // it is up for hours, and run 2 measured it at 160 MHz for all but 0.02 % of
  // a 13 h day (docs/power-plan.md).
  //
  // Safety does not live here. HalPowerManager refuses to go below
  // BLE_SAFE_FREQ while the BT controller is enabled, so an activity declining
  // the clock pin cannot put the radio in an unsupported state no matter what
  // it returns.
  //
  // Defaults to preventAutoSleep() so every activity that has not thought
  // about it behaves exactly as it did before the split.
  virtual bool preventThrottle() { return preventAutoSleep(); }
  virtual bool isReaderActivity() const { return false; }
  // Answers the wake-side "resume into the map?" question. Its own virtual rather
  // than a name comparison: the string "Map" is a log label, and routing a boot on
  // a log label is the kind of coupling that breaks silently when the label moves.
  virtual bool isMapActivity() const { return false; }
  // Returns true when the activity schedules its own forced refresh.
  virtual bool handleForcedRefresh() { return false; }
  // Something outside the activity drew over the framebuffer (the low-voltage
  // ladder's popup, main.cpp lowVoltTick()) and the whole frame has to come back.
  // requestUpdate() is enough for a screen that redraws everything each render.
  // The map does not: its render repaints only what changed, and on a T5 S3 Pro
  // on 2026-12-08 the popup stayed on the map after requestUpdate() repainted
  // the header around it. So the map overrides this with a full render.
  virtual void repaintAfterOverlay() { requestUpdate(); }
  // External power came back after the low-voltage ladder shed the LoRa radio
  // (main.cpp lowVoltTick()). The shed cleared every hold on the radio
  // (meshStop()), and a screen only asks for it in onEnter(), so a screen that
  // runs the radio asks again here. Default: nothing, most screens never hold it.
  virtual void onLowVoltageReleased() {}
  virtual bool isHomeActivity() const { return false; }
  virtual bool handleHomeGesture() { return false; }
  virtual ScreenshotInfo getScreenshotInfo() const { return {}; }

  // Start a new activity without destroying the current one
  // Note: requestUpdate() will be invoked automatically once resultHandler finishes
  void startActivityForResult(std::unique_ptr<Activity>&& activity, ActivityResultHandler resultHandler);

  // Set the result to be passed back to the previous activity when this activity finishes
  void setResult(ActivityResult&& result);

  // Finish this activity and return to the previous one on the stack (if any)
  void finish();

  // Convenience method to facilitate API transition to ActivityManager
  // TODO: remove this in near future
  void onGoHome(HomeMenuItem item = HomeMenuItem::NONE);
  void onSelectBook(const std::string& path);

 protected:
  enum class ListTouchResult : uint8_t {
    None,      // touch did not hit the list
    Consumed,  // touchdown moved the highlight (repaint already requested)
    Activated  // tap landed on a row: selectedIndex is updated, caller activates it
  };

  // Shared touch handling for selectable list screens: touchdown highlights the
  // touched row, a tap selects and reports Activated. The caller supplies the
  // list band and runs its own activate action on Activated.
  ListTouchResult handleListTouch(int& selectedIndex, int itemCount, int listTop, int listHeight, bool hasSubtitle);
};

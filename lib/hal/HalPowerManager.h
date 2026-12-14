#pragma once

#include <Arduino.h>
#include <BatteryMonitor.h>
#include <InputManager.h>
#include <Logging.h>
#include <freertos/semphr.h>

#include <cassert>

#include "HalGPIO.h"

class HalPowerManager;
extern HalPowerManager powerManager;  // Singleton

class HalPowerManager {
  int normalFreq = 0;      // MHz
  int appliedLowFreq = 0;  // the low-power clock actually in force, 0 when not throttled
  bool isLowPower = false;

  mutable int _batteryCachedPercent = 0;         // Last read battery percentage (0-100)
  mutable unsigned long _batteryLastPollMs = 0;  // Timestamp of last battery read in milliseconds

  mutable bool _chargingCached = false;
  mutable unsigned long _chargingLastPollMs = 0;

  enum LockMode { None, NormalSpeed };
  LockMode currentLockMode = None;
  SemaphoreHandle_t modeMutex = nullptr;  // Protect access to currentLockMode
  // One clock change at a time. setPowerSaving() is called from the loop task
  // (main.cpp's idle throttle) and from the render task (Lock, on every
  // render()), and Arduino's setCpuFrequencyMhz() deadlocks when two tasks run
  // it at once: each runs the APB-change callbacks in two passes, the SPI
  // callback takes the bus mutex in the first and gives it back in the second,
  // and apb_change_lock is taken separately for each pass
  // (esp32-hal-cpu.c, triggerApbChangeCallback(); esp32-hal-spi.c,
  // _on_apb_change()). One task between its passes holds the SPI mutex and
  // waits for apb_change_lock; the other holds apb_change_lock and waits for the
  // SPI mutex. Coredump of exactly that, T5 S3 Pro board A, 2026-12-14
  // (parent docs/crashes/2026-12-14-t5s3pro-a-step2-hang/).
  SemaphoreHandle_t freqMutex = nullptr;

 public:
  // The idle floor with the radio down. 10 MHz on a C3 with no PSRAM; 80 on a
  // PSRAM board, and that 80 is a correctness bound too, not a tuning choice.
  //
  // On S3 the MSPI clock -- flash and PSRAM both -- is bound to the CPU's clock
  // source (MSPI_TIMING_LL_FLASH_CPU_CLK_SRC_BINDED, hal/esp32s3/mspi_ll.h), so
  // dropping to the crystal has to retune MSPI in the same breath. ESP-IDF does
  // that in esp_clk_utils_mspi_speed_mode_sync_before_cpu_freq_switching(), and
  // every caller of it lives in esp_pm, which needs CONFIG_PM_ENABLE -- not set
  // here. Arduino's setCpuFrequencyMhz() goes straight to
  // rtc_clk_cpu_freq_set_config_fast() and touches no MSPI timing at all. So
  // flash and PSRAM would keep running tuned for a clock that is gone.
  //
  // Exactly the same shape as BLE_SAFE_FREQ below: the defence compiles out.
  // Note the two are independent -- radio down does NOT lower this floor on a
  // PSRAM board. docs/power-management.md, "A PSRAM board's floor is 80 MHz
  // too". Came from upstream CrossPoint f42fab1c with no comment; the mechanism
  // above is our reading, unverified on hardware.
#if BOARD_HAS_PSRAM
  static constexpr int LOW_POWER_FREQ = 80;  // MHz
#else
  static constexpr int LOW_POWER_FREQ = 10;  // MHz
#endif

  // The floor while the BLE controller is enabled. Not a tuning knob -- a
  // correctness bound.
  //
  // Below 80 MHz the CPU leaves the PLL for the crystal and
  // rtc_clk_apb_freq_update() drags **APB down with it**; 80 and 160 MHz are
  // both PLL-sourced and leave APB pinned at 80. The BLE controller states its
  // requirement as an ESP_PM_APB_FREQ_MAX lock whose every call site sits
  // inside #ifdef CONFIG_PM_ENABLE -- which this firmware does not set -- so
  // the controller's only defence against a slow APB compiles out, and nothing
  // stops the clock being pulled out from under a live radio.
  //
  // Measured the hard way on 2026-08-16: two builds that throttled to 10 MHz
  // with the controller up hung the device solid, one at init and one in
  // steady state. See docs/power-management.md, "Why 10 MHz breaks BLE".
  static constexpr int BLE_SAFE_FREQ = 80;                     // MHz
  static constexpr unsigned long IDLE_POWER_SAVING_MS = 3000;  // ms

  // Which low-power clock is legal right now: BLE_SAFE_FREQ while the BT
  // controller is enabled, LOW_POWER_FREQ otherwise. Asked the controller
  // itself on every throttle and never cached -- an earlier attempt keyed on a
  // cached application-level view of the link and threw the device away when
  // that view went stale.
  static int lowPowerFloorMhz();
  static constexpr unsigned long BATTERY_POLL_MS = 1500;  // ms

  void begin();

  // Control CPU frequency for power saving
  void setPowerSaving(bool enabled);

  // Setup wake up GPIO and enter deep sleep
  // Should be called inside main loop() to handle the currentLockMode
  void startDeepSleep(HalGPIO& gpio) const;

  // Get battery percentage (range 0-100)
  uint16_t getBatteryPercentage() const;

  // True when the battery is actively charging. Cached for CHARGING_POLL_MS:
  // HalGPIO::update() calls this (via isUsbConnected()) on every main-loop
  // iteration, ~100 Hz on the map screen, and on boards with no usbDetect pin
  // (T5 S3 Pro, Sticky) the uncached read is a real I2C transaction on a bus
  // shared with the GT911 touch controller. Found in code review 2026-09-18,
  // before it shipped -- see docs/power-management.md, "The header's
  // charging bolt".
  //
  // Also guards against a transient I2C read failure: a dropped read keeps
  // the last known-good value instead of reporting "not charging", so one
  // bad transaction cannot look like an unplug/replug and cost two spurious
  // e-ink repaints.
  bool isCharging() const;
  static constexpr unsigned long CHARGING_POLL_MS = 500;  // ms

  // Raw battery voltage in millivolts, averaged over `samples` reads. 0 when
  // the board has no battery backend.
  //
  // The percentage above is the wrong instrument for measuring power draw: on
  // an ADC board it is a third-order polynomial over this number
  // (BatteryMonitor::percentageFromMillivolts), and one percent of a 650 mAh
  // cell is 6.5 mAh -- around twenty minutes of riding, so two firmware builds
  // cannot be compared by it. Millivolts can. Averaged because a single
  // analogRead() on this divider is visibly noisy.
  uint16_t getBatteryMillivolts(uint8_t samples = 8) const;

  // RAII helper class to manage power saving locks
  // Usage: create an instance of Lock in a scope to disable power saving, for example when running a task that needs
  // full performance. When the Lock instance is destroyed (goes out of scope), power saving will be re-enabled.
  class Lock {
    friend class HalPowerManager;
    bool valid = false;

   public:
    explicit Lock();
    ~Lock();

    // Non-copyable and non-movable
    Lock(const Lock&) = delete;
    Lock& operator=(const Lock&) = delete;
    Lock(Lock&&) = delete;
    Lock& operator=(Lock&&) = delete;
  };
};

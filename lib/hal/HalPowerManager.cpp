#include "HalPowerManager.h"

#include <BoardConfig.h>
#include <Logging.h>
#include <PowerManager.h>
#include <PowerTelemetry.h>
#include <WiFi.h>
#include <esp_sleep.h>
#include <soc/soc_caps.h>

#include <cassert>

#include "HalGPIO.h"

// The BT controller header ships only with builds that compile the Bluetooth
// component, so an env without it (Sticky, 2026-08-17 to 2026-09-07) failed to
// compile on the unconditional include rather than on anything it uses. Where
// the header is absent no BT controller can exist, so the floor question below
// answers itself and the guard cannot hide a wrong clock.
#if __has_include(<esp_bt.h>)
#include <esp_bt.h>
#define HAL_HAS_BT_CONTROLLER 1
#else
#define HAL_HAS_BT_CONTROLLER 0
#endif

#if CONFIG_PM_ENABLE
#include <esp_pm.h>

namespace {
// The two holds a Lock means under the power manager, created on first use so
// nothing runs before esp_pm is configured. Leaked on purpose: they live as
// long as the firmware does.
//
// A failed create is logged rather than swallowed. It leaves the handle null,
// esp_pm_lock_acquire(nullptr) answers ESP_ERR_INVALID_ARG (pinned ESP-IDF
// pm_locks.c:102-104), and the Lock around every render would then protect
// nothing -- a panel waveform could straddle a clock switch or a light sleep
// with no sign anywhere. The check-then-act is safe only because
// HalPowerManager allows one valid Lock at a time (see Lock::Lock below); if
// that ever changes, these need a mutex.
esp_pm_lock_handle_t& cpuMaxLock() {
  static esp_pm_lock_handle_t h = nullptr;
  if (!h) {
    const esp_err_t rc = esp_pm_lock_create(ESP_PM_CPU_FREQ_MAX, 0, "hal_lock_cpu", &h);
    if (rc != ESP_OK) LOG_ERR("PWR", "CPU_FREQ_MAX lock create failed: %d", static_cast<int>(rc));
  }
  return h;
}
esp_pm_lock_handle_t& noSleepLock() {
  static esp_pm_lock_handle_t h = nullptr;
  if (!h) {
    const esp_err_t rc = esp_pm_lock_create(ESP_PM_NO_LIGHT_SLEEP, 0, "hal_lock_awake", &h);
    if (rc != ESP_OK) LOG_ERR("PWR", "NO_LIGHT_SLEEP lock create failed: %d", static_cast<int>(rc));
  }
  return h;
}
}  // namespace
#endif  // CONFIG_PM_ENABLE

HalPowerManager powerManager;  // Singleton instance

int HalPowerManager::lowPowerFloorMhz() {
  // Asked of the controller, not of any application-level flag. This is the
  // one condition that matters and the one that cannot go stale: if the
  // controller is enabled, the radio may touch the BT MAC at any moment, and
  // the MAC needs APB at 80 MHz.
#if HAL_HAS_BT_CONTROLLER
  if (esp_bt_controller_get_status() == ESP_BT_CONTROLLER_STATUS_ENABLED) {
    return BLE_SAFE_FREQ;
  }
#endif
  return LOW_POWER_FREQ;
}

void HalPowerManager::begin() {
  if (BoardConfig::ACTIVE.batteryAdc >= 0) {
    pinMode(BoardConfig::ACTIVE.batteryAdc, INPUT);
  }
  normalFreq = getCpuFrequencyMhz();
  // States the starting clock so every millisecond from boot lands in a bucket.
  // Without this the first accrual would be attributed to whatever the default
  // member values happen to say.
  POWER_TELEMETRY.onCpuFrequency(static_cast<uint16_t>(normalFreq), /*throttled=*/false);
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
#if CONFIG_PM_ENABLE
  // Under the power manager this function must do nothing, and "nothing" is
  // the safe answer rather than a lazy one.
  //
  // Arduino's setCpuFrequencyMhz() writes the clock through
  // rtc_clk_cpu_freq_set_config_fast() and knows nothing about esp_pm
  // (framework-arduinoespressif32 cores/esp32/esp32-hal-cpu.c:251-273, read on
  // disk 2026-09-19). Two things then go wrong at once. The manager would
  // undo the write at its next lock transition, so the throttle is a
  // coin-flip; and on an S3 the MSPI clock for flash and PSRAM is bound to the
  // CPU's clock source, so a switch below 80 MHz has to retune MSPI in the
  // same breath -- which esp_pm does
  // (components/esp_pm/pm_impl.c:708 ->
  // esp_clk_utils_mspi_speed_mode_sync_before_cpu_freq_switching) and this
  // path does not. See the LOW_POWER_FREQ comment in the header.
  //
  // Dynamic frequency scaling replaces this throttle wholesale: it is the same
  // idea done by the component that owns the clock. What is lost is
  // POWER_TELEMETRY's CPU-frequency buckets, which assume the firmware decides
  // the clock and knows when it changed; under DFS it does not, and a bucket
  // filled from here would be fiction. T-2033.
  (void)enabled;
  return;
#else
  if (normalFreq <= 0) {
    return;  // invalid state
  }

  auto wifiMode = WiFi.getMode();
  if (wifiMode != WIFI_MODE_NULL) {
    // Wifi is active, force disabling power saving
    enabled = false;
  }

  // Note: We don't use mutex here to avoid too much overhead,
  // it's not very important if we read a slightly stale value for currentLockMode
  const LockMode mode = currentLockMode;

  const int floorFreq = lowPowerFloorMhz();

  // Re-enters when the floor moves under an existing throttle, not only when
  // throttling from full speed. The BLE controller can come up while the
  // device is already at 10 MHz -- entering the map from an idle Home screen
  // does exactly that -- and staying there would be the hang this floor
  // exists to prevent.
  if (mode == None && enabled && (!isLowPower || appliedLowFreq != floorFreq)) {
    LOG_DBG("PWR", "Going to low-power mode (%d MHz)", floorFreq);
    if (!setCpuFrequencyMhz(floorFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", floorFreq);
      return;
    }
    isLowPower = true;
    appliedLowFreq = floorFreq;
    // Only after the call succeeded: a failed setCpuFrequencyMhz() leaves the
    // CPU on the old clock, and telling the meter otherwise would put the ride
    // in the wrong bucket for as long as it lasts.
    POWER_TELEMETRY.onCpuFrequency(static_cast<uint16_t>(floorFreq), /*throttled=*/true);

  } else if ((!enabled || mode != None) && isLowPower) {
    LOG_DBG("PWR", "Restoring normal CPU frequency");
    if (!setCpuFrequencyMhz(normalFreq)) {
      LOG_DBG("PWR", "Failed to set CPU frequency = %d MHz", normalFreq);
      return;
    }
    isLowPower = false;
    appliedLowFreq = 0;
    POWER_TELEMETRY.onCpuFrequency(static_cast<uint16_t>(normalFreq), /*throttled=*/false);
  }

  // Otherwise, no change needed
#endif  // CONFIG_PM_ENABLE
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio) const {
#if CONFIG_PM_ENABLE
  // Automatic light sleep arms a timer wake source and leaves it armed.
  // esp_pm_configure(light_sleep_enable=true) calls
  // esp_sleep_enable_timer_wakeup(0) (pinned ESP-IDF pm_impl.c:522) and every
  // sleep re-sets the duration (:862); both land in the same persistent
  // s_config the deep-sleep path reads, and deep_sleep_start() clears
  // neither. So a device that deep-sleeps while light sleep is still armed
  // wakes on that stale timer instead of staying off -- immediately, since
  // the duration is 0 whenever no light sleep has actually run yet.
  //
  // esp_pm_configure(false) does disable the source on its own (:527), so the
  // hole is only ever open between an arm and its disarm -- which is exactly
  // where this board's own inactivity sleep can fire, because serial traffic
  // is not activity.
  //
  // **Disabling the source alone is not enough, and that was this fix's first
  // version.** Everything below here still runs with light sleep enabled, and
  // freeink::PowerManager::deepSleepUntilPowerButton() waits for the button to
  // be released in a `while (pressed) delay(50);` loop -- which blocks the
  // task, lets the idle task run, and re-arms the timer on the way into every
  // light sleep (pm_impl.c, esp_sleep_enable_timer_wakeup before the sleep).
  // The rider is holding the button at that moment, so that loop is the normal
  // path, not a rare one. So turn light sleep off first and then clear the
  // source: after this, nothing can arm it again before esp_deep_sleep_start().
  {
    esp_pm_config_t cfg = {};
    if (esp_pm_get_configuration(&cfg) == ESP_OK && cfg.light_sleep_enable) {
      cfg.light_sleep_enable = false;
      esp_pm_configure(&cfg);
    }
  }
  esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_TIMER);
#endif

#ifdef ENABLE_SERIAL_LOG
  // Tear down HWCDC so the host sees a clean disconnect and the peripheral
  // doesn't hold power domains that interfere with USB-powered GPIO wake.
  // logSerial is the raw HWCDC reference; Serial is the MySerialImpl proxy
  // (which doesn't expose end()).
  logSerial.end();
#endif

#if !SOC_PM_SUPPORT_EXT1_WAKEUP
  if (gpio.isXteinkDevice() && !gpio.deviceIsX3()) {
    // X4 GPIO13 is connected to the battery latch MOSFET. Keeping it low powers
    // the MCU off on battery, while the SDK wake source still handles USB power.
    constexpr gpio_num_t GPIO_SPIWP = GPIO_NUM_13;
    gpio_set_direction(GPIO_SPIWP, GPIO_MODE_OUTPUT);
    gpio_set_level(GPIO_SPIWP, 0);
    gpio_hold_en(GPIO_SPIWP);
  }
#endif

  // Cut the gated peripheral rails (touch/SD/EPD on boards like the Sticky) and
  // hold the enables off through deep sleep — otherwise the GT911 and SD card
  // stay powered all through "off" and drain the battery. No-op on boards with
  // no switched rails (X4/X3). Trade-off: no touch-to-wake; wake is the power
  // button. Must run after display.deepSleep() so the panel controller gets its
  // deep-sleep command while its rail is still up (enterDeepSleep() in main.cpp
  // guarantees that ordering).
  freeink::PowerManager::powerDownRailsForSleep();

  // Waits for the power button to be physically released (so holding it doesn't
  // immediately wake the device again), then arms the wake source and sleeps.
  freeink::PowerManager::deepSleepUntilPowerButton();
}

namespace {
// One monitor for both readers below. A function-local static so it is
// constructed on first use (after BoardConfig is resolved), not at static-init
// time.
const BatteryMonitor& batteryMonitor() {
  static const BatteryMonitor battery;
  return battery;
}
}  // namespace

uint16_t HalPowerManager::getBatteryMillivolts(uint8_t samples) const {
  if (samples == 0) samples = 1;
  const BatteryMonitor& battery = batteryMonitor();
  uint32_t total = 0;
  uint8_t taken = 0;
  for (uint8_t i = 0; i < samples; ++i) {
    const uint16_t mv = battery.readMillivolts();
    if (mv == 0) continue;  // no backend, or a failed I2C read -- do not average in a zero
    total += mv;
    ++taken;
  }
  if (taken == 0) return 0;
  return static_cast<uint16_t>(total / taken);
}

uint16_t HalPowerManager::getBatteryPercentage() const {
  const BatteryMonitor& battery = batteryMonitor();
  if (BoardConfig::ACTIVE.batteryGauge.gaugeAddr != 0) {
    const unsigned long now = millis();
    if (_batteryLastPollMs != 0 && (now - _batteryLastPollMs) < BATTERY_POLL_MS) {
      return _batteryCachedPercent;
    }

    _batteryLastPollMs = now;
    uint16_t percent = 0;
    if (!battery.readPercentageChecked(percent)) {
      return _batteryCachedPercent;
    }
    _batteryCachedPercent = percent;
    return _batteryCachedPercent;
  }

  // smooth the battery %.
  if (_batteryCachedPercent == 0) {
    _batteryCachedPercent = 10 * battery.readPercentage();
  } else {
    _batteryCachedPercent = (_batteryCachedPercent * 9 + battery.readPercentage() * 10) / 10;
  }
  return _batteryCachedPercent / 10;
}

bool HalPowerManager::isCharging() const {
  const BatteryMonitor& battery = batteryMonitor();
  const unsigned long now = millis();
  if (_chargingLastPollMs != 0 && (now - _chargingLastPollMs) < CHARGING_POLL_MS) {
    return _chargingCached;
  }
  _chargingLastPollMs = now;
  const BatteryMonitor::Status status = battery.readStatus();
  if (status.chargingKnown) {
    _chargingCached = status.charging;
  }
  // else: keep _chargingCached as it was -- see the header comment.
  return _chargingCached;
}

HalPowerManager::Lock::Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  // Current limitation: only one lock at a time
  if (powerManager.currentLockMode != None) {
    LOG_ERR("PWR", "Lock already held, ignore");
    valid = false;
  } else {
    powerManager.currentLockMode = NormalSpeed;
    valid = true;
  }
  xSemaphoreGive(powerManager.modeMutex);
  if (valid) {
#if CONFIG_PM_ENABLE
    // The same promise this Lock has always made -- full speed until it goes
    // out of scope -- said in the terms the power manager understands, plus
    // one the old code did not have to make: no light sleep either.
    //
    // Both matter at the one call site that renders (ActivityManager.cpp:62).
    // A panel waveform and its SPI bursts must not straddle a light sleep or
    // an APB clock change, and under DFS the clock can move at any lock
    // transition. This is the cheap half of T-2021: it covers the panel and
    // everything a render pulls in behind it, and leaves the SD and radio
    // paths that run outside a render still to do.
    esp_pm_lock_acquire(cpuMaxLock());
    esp_pm_lock_acquire(noSleepLock());
#else
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
#endif
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  const bool release = valid;
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
#if CONFIG_PM_ENABLE
  // Released after the mutex, and only when this instance is the one that
  // took them: a refused Lock (one already held) never acquired anything, and
  // releasing an unheld esp_pm lock is an error the manager logs.
  if (release) {
    esp_pm_lock_release(noSleepLock());
    esp_pm_lock_release(cpuMaxLock());
  }
#else
  (void)release;
#endif
}

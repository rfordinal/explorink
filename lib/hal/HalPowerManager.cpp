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
  // Before normalFreq: setPowerSaving() does nothing until normalFreq is set,
  // so the mutex exists before the first call that would need it.
  freqMutex = xSemaphoreCreateMutex();
  assert(freqMutex != nullptr);
  normalFreq = getCpuFrequencyMhz();
  // States the starting clock so every millisecond from boot lands in a bucket.
  // Without this the first accrual would be attributed to whatever the default
  // member values happen to say.
  POWER_TELEMETRY.onCpuFrequency(static_cast<uint16_t>(normalFreq), /*throttled=*/false);
  modeMutex = xSemaphoreCreateMutex();
  assert(modeMutex != nullptr);
}

void HalPowerManager::setPowerSaving(bool enabled) {
  if (normalFreq <= 0) {
    return;  // invalid state
  }
  // See freqMutex in the header: two tasks changing the clock at once is a
  // deadlock inside the Arduino core, not a stale read. Held across the whole
  // decision so isLowPower and the clock cannot disagree either.
  struct FreqGuard {
    SemaphoreHandle_t m;
    explicit FreqGuard(SemaphoreHandle_t mutex) : m(mutex) {
      if (m) xSemaphoreTake(m, portMAX_DELAY);
    }
    ~FreqGuard() {
      if (m) xSemaphoreGive(m);
    }
  } guard(freqMutex);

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
}

void HalPowerManager::startDeepSleep(HalGPIO& gpio) const {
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
    // Immediately restore normal CPU frequency if currently in low-power mode
    powerManager.setPowerSaving(false);
  }
}

HalPowerManager::Lock::~Lock() {
  xSemaphoreTake(powerManager.modeMutex, portMAX_DELAY);
  if (valid) {
    powerManager.currentLockMode = None;
  }
  xSemaphoreGive(powerManager.modeMutex);
}

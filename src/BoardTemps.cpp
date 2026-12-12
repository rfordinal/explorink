#include "BoardTemps.h"

#include "TempReading.h"

#ifndef SIMULATOR
#include <BoardConfig.h>
#include <Logging.h>
#include <driver/temperature_sensor.h>
#include <soc/soc_caps.h>

#include "PowerBus.h"
#endif

namespace boardtemps {

#ifdef SIMULATOR

int16_t gaugeDeciC() { return tempreading::kNone; }
int16_t dieDeciC() { return tempreading::kNone; }

#else

namespace {
constexpr const char* kLogTag = "TEMP";
constexpr uint8_t kBq27220Temperature = 0x06;  // Temperature(), SLUUBD4A 2.5
constexpr uint8_t kCw2017Temp = 0x06;          // TEMP, CW2017 datasheet [open]
}  // namespace

int16_t gaugeDeciC() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  if (g.gaugeAddr == 0) return tempreading::kNone;  // X4: ADC, no gauge
  // Idempotent when the bus is already up (PowerBus.h); BatteryMonitor brought
  // it up at boot.
  powerbus::begin();
  switch (g.gaugeType) {
    case BoardConfig::GaugeType::Bq27220: {
      uint16_t raw = 0;
      if (!powerbus::read16(g.gaugeAddr, kBq27220Temperature, raw)) return tempreading::kNone;
      return tempreading::bq27220DeciKToDeciC(raw);
    }
    case BoardConfig::GaugeType::Cw2017: {
      uint8_t raw = 0;
      if (!powerbus::read8(g.gaugeAddr, kCw2017Temp, raw)) return tempreading::kNone;
      return tempreading::cw2017RawToDeciC(raw);
    }
  }
  return tempreading::kNone;
}

#if SOC_TEMP_SENSOR_SUPPORTED
// Installed once, then enabled only for the length of one read. Arduino's own
// temperatureRead() (esp32-hal-misc.c) enables the sensor on first use and
// never disables it, which keeps the SAR block's power claim held for the
// rest of the boot (sar_periph_ctrl_common.c, temperature_sensor_power_acquire)
// to answer one question a minute. Nothing else in this tree uses the sensor,
// so one handle here cannot collide with a second install.
//
// The install range only picks the first reading's range: the IDF re-selects
// it on every read that falls outside (sar_periph_ctrl_common.c,
// temp_sensor_get_raw_value), so a -20 C ride is not clipped by -10..80. That
// range is the one with the smallest error, 1 C (soc/esp32*/
// temperature_sensor_periph.c), and covers a ride from cold start to a warm
// pocket.
int16_t dieDeciC() {
  static temperature_sensor_handle_t handle = nullptr;
  static bool installFailed = false;
  if (installFailed) return tempreading::kNone;
  if (handle == nullptr) {
    const temperature_sensor_config_t cfg = TEMPERATURE_SENSOR_CONFIG_DEFAULT(-10, 80);
    if (temperature_sensor_install(&cfg, &handle) != ESP_OK) {
      // Once, then stop: a sensor that will not install will not install a
      // minute later either, and the log would repeat for the whole ride.
      LOG_ERR(kLogTag, "die sensor install failed -- die_temp_c empty for this boot");
      installFailed = true;
      handle = nullptr;
      return tempreading::kNone;
    }
  }
  if (temperature_sensor_enable(handle) != ESP_OK) return tempreading::kNone;
  float celsius = 0.0f;
  const esp_err_t err = temperature_sensor_get_celsius(handle, &celsius);
  temperature_sensor_disable(handle);
  if (err != ESP_OK) return tempreading::kNone;
  return tempreading::celsiusToDeciC(celsius);
}
#else
int16_t dieDeciC() { return tempreading::kNone; }
#endif

#endif  // SIMULATOR

}  // namespace boardtemps

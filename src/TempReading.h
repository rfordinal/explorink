#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>

// Raw sensor words to tenths of a degree Celsius, and tenths to CSV text.
//
// Pure arithmetic with no hardware behind it, so the host test
// (test/temp_reading) can pin the conversions -- a wrong offset here would not
// crash anything, it would just put a plausible-looking wrong temperature on
// every power.csv row, which is the failure nobody notices.
//
// Tenths in an int16_t rather than a float: power.csv is written with
// printf and a fixed buffer (PowerLog.cpp), and a float through %f pulls in
// formatting the rest of that row never needed.
namespace tempreading {

// "No reading": no source on this board, the read failed, or the value was
// one no sensor here can report. Written as an empty CSV field, never as 0.0,
// because 0.0 C is a real winter reading.
constexpr int16_t kNone = INT16_MIN;

// Outside this window a value is a failed read, not a temperature. The two
// shapes it exists for are a BQ27220 word of 0x0000 (-273.1 C) and 0xFFFF
// (+6280.4 C), which a bus error or an absent gauge produces. Every sensor
// read here reports inside it: the ESP32 die sensor measures -40..125 C
// (pinned IDF, hal/esp32*/include/hal/temperature_sensor_ll.h,
// TEMPERATURE_SENSOR_LL_MEASURE_MIN/MAX).
constexpr int16_t kMinPlausibleDeciC = -500;
constexpr int16_t kMaxPlausibleDeciC = 1300;

constexpr int16_t plausibleOrNone(const int32_t deciC) {
  return (deciC < kMinPlausibleDeciC || deciC > kMaxPlausibleDeciC) ? kNone : static_cast<int16_t>(deciC);
}

// BQ27220 Temperature() (0x06) and InternalTemperature() (0x28): unsigned,
// units of 0.1 K (SLUUBD4A 2.5 and 2.19). 0 C is 273.15 K, i.e. 2731.5 of these
// units; subtracting 2731 leaves a +0.05 C bias, half the register's own
// resolution.
constexpr int16_t bq27220DeciKToDeciC(const uint16_t deciK) {
  return plausibleOrNone(static_cast<int32_t>(deciK) - 2731);
}

// CW2017 TEMP (0x06): one unsigned byte, -40 C at 0, 0.5 C a step, per the
// CellWise CW2017 datasheet as read by a research pass -- not yet opened by
// us, so `[open]` in docs/power-management.md, "Temperature in power.csv".
constexpr int16_t cw2017RawToDeciC(const uint8_t raw) { return plausibleOrNone(-400 + 5 * static_cast<int32_t>(raw)); }

// The die sensor's float, rounded to the nearest tenth. Half away from zero,
// so -0.05 C and +0.05 C both leave zero rather than one of them landing on a
// tenth the sensor did not report.
inline int16_t celsiusToDeciC(const float c) {
  if (!(c == c)) return kNone;  // NaN: temperatureRead()'s own failure value
  const float scaled = c * 10.0f;
  const int32_t rounded = static_cast<int32_t>(scaled < 0 ? scaled - 0.5f : scaled + 0.5f);
  return plausibleOrNone(rounded);
}

// "-5.3", "0.4", "-0.4", "21.0"; kNone becomes "". The sign is written by
// hand because -4 / 10 is 0 in C++, and "%d.%d" on that prints "0.4" for a
// reading below freezing -- exactly the range this column was added for.
inline void formatDeciC(const int16_t deciC, char* out, const size_t size) {
  if (size == 0) return;
  if (deciC == kNone) {
    out[0] = '\0';
    return;
  }
  const bool negative = deciC < 0;
  const unsigned magnitude = static_cast<unsigned>(negative ? -static_cast<int32_t>(deciC) : deciC);
  snprintf(out, size, "%s%u.%u", negative ? "-" : "", magnitude / 10u, magnitude % 10u);
}

}  // namespace tempreading

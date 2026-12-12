#include "PowerBus.h"

#ifndef SIMULATOR

#include <BoardConfig.h>

namespace powerbus {

TwoWire& wire() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
#if SOC_I2C_NUM > 1
  if (g.i2cBus == 1) return Wire1;
#endif
  (void)g;
  return Wire;
}

void begin() {
  const auto& g = BoardConfig::ACTIVE.batteryGauge;
  wire().begin(g.i2cSda, g.i2cScl, g.i2cHz);
}

bool read8(uint8_t addr, uint8_t reg, uint8_t& out) {
  TwoWire& w = wire();
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(1), static_cast<uint8_t>(true)) < 1) return false;
  out = w.read();
  return true;
}

bool read16(uint8_t addr, uint8_t reg, uint16_t& out) {
  TwoWire& w = wire();
  w.beginTransmission(addr);
  w.write(reg);
  if (w.endTransmission(false) != 0) return false;
  if (w.requestFrom(addr, static_cast<uint8_t>(2), static_cast<uint8_t>(true)) < 2) return false;
  const uint8_t lo = w.read();
  const uint8_t hi = w.read();
  out = static_cast<uint16_t>(lo) | static_cast<uint16_t>(hi << 8);
  return true;
}

bool write8(uint8_t addr, uint8_t reg, uint8_t value) {
  TwoWire& w = wire();
  w.beginTransmission(addr);
  w.write(reg);
  w.write(value);
  return w.endTransmission(true) == 0;
}

}  // namespace powerbus

#endif  // !SIMULATOR
